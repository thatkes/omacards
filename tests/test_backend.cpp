#include <QtTest>
#include <QColor>
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFont>
#include <QImage>
#include <QMouseEvent>
#include <QPoint>
#include <QWheelEvent>
#include <QProcess>
#include <QRegularExpression>
#include <QQuickItem>
#include <QQuickWindow>
#include <QRectF>
#include <QSize>
#include <QSignalSpy>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QTemporaryDir>
#include <QTime>
#include <QUrl>
#include <QVariant>
#include <memory>
#include <utility>

#include "test_backend.h"
#include "test_support.h"
#include "backend.h"
#include "domain.h"
#include "config.h"
#include "deck.h"
#include "fsrs.h"
#include "mathrender.h"
#include "store.h"
#include "theme.h"

using namespace TestSupport;

namespace {

// Backend forwards this to DeckRepository for window tests only. The watcher
// pause suppresses this process's own writes, so tests wait on visible state
// instead of a debounce margin.
constexpr int kTestWatcherDebounceMs = 10;

// One compiled Main.qml and engine for the whole test process. Each fixture
// still gets its own child context, Backend, Theme and window object tree.
// The shared objects are deliberately leaked: their lifetime is the process,
// so no static destructor can race a live QML binding at exit.
struct SharedMainWindowComponent {
    SharedMainWindowComponent()
        : component(&engine, QUrl::fromLocalFile(QStringLiteral(OMACARDS_SOURCE_DIR) + "/Main.qml")) {}

    QQmlEngine engine;
    QQmlComponent component;
};

SharedMainWindowComponent *sharedMainWindowComponent() {
    static auto *shared = new SharedMainWindowComponent;
    return shared;
}

// The single seam for loading Main.qml in a test: callers verify view.window
// before using it, and the harness owns the fixture context and window.
struct MainWindowHarness {
    explicit MainWindowHarness(Backend &backend)
        : context(new QQmlContext(sharedMainWindowComponent()->engine.rootContext())) {
        auto *shared = sharedMainWindowComponent();
        context->setContextProperty(QStringLiteral("backend"), &backend);
        context->setContextProperty(QStringLiteral("theme"), &theme);
        if (!shared->component.isReady()) {
            qWarning() << shared->component.errorString();
            return;
        }
        window = shared->component.create(context);
        if (!window)
            qWarning() << shared->component.errorString();
    }

    ~MainWindowHarness() {
        delete window;
        delete context;
    }

    QQuickItem *item(const QString &objectName) const {
        return window ? window->findChild<QQuickItem *>(objectName) : nullptr;
    }

    QString screenName() const { return window ? window->property("screen").toString() : QString(); }

    // Repeater delegates are visual children but not QObject children of the
    // window, so findChild() cannot see help-overlay rows.
    QQuickItem *visualItem(const QString &objectName) const {
        auto *qwindow = qobject_cast<QQuickWindow *>(window);
        if (!qwindow)
            return nullptr;
        QList<QQuickItem *> pending{qwindow->contentItem()};
        while (!pending.isEmpty()) {
            QQuickItem *current = pending.takeLast();
            if (current->objectName() == objectName)
                return current;
            pending.append(current->childItems());
        }
        return nullptr;
    }

    // Geometry-only facts for the loaded study panel. All rects are mapped
    // through real QML items; text measured inside the scroll content, and
    // gaps measured against the clipped viewport, so a long answer that is
    // still scrollable does not look like an overlap with the fixed controls.
    QVariantMap visualFacts() const {
        QVariantMap facts;
        auto *scroll = item(QStringLiteral("flashcardViewport"));
        auto *content = scroll ? scroll->property("contentItem").value<QQuickItem *>() : nullptr;
        auto *question = item(QStringLiteral("studyQuestionLabel"));
        auto *answer = item(QStringLiteral("studyAnswerLabel"));
        auto *hint = item(QStringLiteral("studyHint"));
        auto *again = item(QStringLiteral("studyAgainButton"));
        auto *good = item(QStringLiteral("studyGoodButton"));
        if (!scroll || !content || !question || !answer || !hint || !again || !good)
            return facts;

        const qreal tolerance = 1.5;
        const qreal contentWidth = content->property("contentWidth").toReal();
        const qreal contentHeight = content->property("contentHeight").toReal();
        const QRectF contentRect(0.0, 0.0, contentWidth, contentHeight);
        const QRectF viewportScene = scroll->mapRectToScene(scroll->boundingRect());
        QRectF textInContent;
        QRectF visibleTextScene;
        for (QQuickItem *label : {question, answer}) {
            if (!label->isVisible())
                continue;
            const QRectF labelContent = label->mapRectToItem(content, label->boundingRect());
            textInContent = textInContent.isEmpty() ? labelContent : textInContent.united(labelContent);
            const QRectF labelScene = label->mapRectToScene(label->boundingRect()).intersected(viewportScene);
            visibleTextScene = visibleTextScene.isEmpty() ? labelScene : visibleTextScene.united(labelScene);
        }
        if (textInContent.isEmpty() || visibleTextScene.isEmpty())
            return facts;

        facts.insert(QStringLiteral("textInsideContent"),
                     contentRect.adjusted(-tolerance, -tolerance, tolerance, tolerance).contains(textInContent));
        const auto gapBelowText = [&](QQuickItem *control) {
            if (!control->isVisible())
                return -1.0;
            return control->mapRectToScene(control->boundingRect()).top() - visibleTextScene.bottom();
        };
        facts.insert(QStringLiteral("gapToHint"), gapBelowText(hint));
        facts.insert(QStringLiteral("gapToRatings"), qMin(gapBelowText(again), gapBelowText(good)));
        facts.insert(QStringLiteral("scrollRange"), qMax<qreal>(0.0, contentHeight - content->height()));
        facts.insert(QStringLiteral("lastLineBottomGap"), contentHeight - textInContent.bottom());
        facts.insert(QStringLiteral("horizontalOverflow"), contentWidth - content->width());
        facts.insert(QStringLiteral("answerContentWidth"), answer->property("contentWidth").toReal());
        facts.insert(QStringLiteral("textWidth"), answer->width());
        const auto fontPixels = [](QQuickItem *label) {
            return qvariant_cast<QFont>(label->property("font")).pixelSize();
        };
        facts.insert(QStringLiteral("answerFontPixels"), fontPixels(answer));
        facts.insert(QStringLiteral("questionFontPixels"), fontPixels(question));
        return facts;
    }

    // Window geometry is only meaningful once the platform has exposed it.
    // A fixture owns one window, so do this once rather than on every Study
    // entry; tests that change size later resize that same window explicitly.
    bool exposeOnce() {
        if (!window)
            return false;
        if (exposed)
            return true;
        auto *qwindow = qobject_cast<QQuickWindow *>(window);
        if (!qwindow || !QTest::qWaitForWindowExposed(qwindow))
            return false;
        exposed = true;
        return true;
    }

    QQmlContext *context = nullptr;
    Theme theme;
    QObject *window = nullptr;
    bool exposed = false;
};

// Shared setup for the study-view tests. The window is still the real Main.qml
// loaded by MainWindowHarness; this only owns the temp dir, Backend and card
// setup that every study test used to repeat.
struct StudyViewFixture {
    enum class Sizing { Minimum, KeepWindowSize };

    explicit StudyViewFixture(Backend::CramOrder cramOrder = {})
        : backend(dir.path(), dir.filePath("state.db"), std::move(cramOrder), nullptr, kTestWatcherDebounceMs) {}

    bool initialize() { return backend.initialize(&error); }

    bool createDeck(const QString &name = QStringLiteral("Study")) { return backend.createDeck(name, &error); }

    bool createCard(const QString &question, const QString &answer, const QString &type = QStringLiteral("basic"),
                    const QString &tags = {}) {
        return backend.createCard(QStringLiteral("Study"), question, answer, type, tags, &error);
    }

    void selectDeck(const QString &name = QStringLiteral("Study")) { backend.selectDeck(name); }

    void prepareMode(const QString &mode) {
        backend.setMode(mode);
        backend.refresh();
    }

    bool loadWindow(Sizing sizing = Sizing::Minimum, const QSize &size = {}) {
        view = std::make_unique<MainWindowHarness>(backend);
        if (!view->window || !view->exposeOnce())
            return false;
        auto *qwindow = window();
        if (!qwindow)
            return false;
        if (size.isValid())
            qwindow->resize(size);
        else if (sizing == Sizing::Minimum)
            qwindow->resize(qwindow->minimumWidth(), qwindow->minimumHeight());
        return true;
    }

    QQuickWindow *window() const { return view ? qobject_cast<QQuickWindow *>(view->window) : nullptr; }

    QString screenName() const { return view ? view->screenName() : QString(); }

    QQuickItem *item(const QString &objectName) const { return view ? view->item(objectName) : nullptr; }

    QVariantMap visualFacts() const { return view ? view->visualFacts() : QVariantMap(); }

    bool revealAndResetFlashcardViewport() const {
        return view && QMetaObject::invokeMethod(view->window, "revealAndResetFlashcardViewport");
    }

    bool scaleImagesToWidth(const QString &html, double width, QString *out) const {
        QVariant result;
        const bool invoked =
            view && QMetaObject::invokeMethod(view->window, "scaleImagesToWidth", Q_RETURN_ARG(QVariant, result),
                                              Q_ARG(QVariant, html), Q_ARG(QVariant, width));
        *out = result.toString();
        return invoked;
    }

    bool enterStudy(const QString &mode) {
        if (!window())
            return false;
        return startStudy(mode);
    }

    QTemporaryDir dir;
    Backend backend;
    QString error;
    std::unique_ptr<MainWindowHarness> view;

private:
    bool startStudy(const QString &mode) {
        if (!QMetaObject::invokeMethod(view->window, "startStudy", Q_ARG(QVariant, mode)))
            return false;
        QQuickItem *keyHandler = item(QStringLiteral("keyHandler"));
        QQuickItem *viewport = item(QStringLiteral("flashcardViewport"));
        QVariantList previous;
        int stableTurns = 0;
        return QTest::qWaitFor(
            [&]() {
                if (screenName() != QStringLiteral("study") || backend.mode() != mode || !keyHandler ||
                    !keyHandler->hasActiveFocus() || (backend.hasCard() && (!viewport || viewport->height() <= 0.0)))
                    return false;
                const QVariantList current{screenName(),
                                           backend.mode(),
                                           backend.currentCardId(),
                                           backend.showingAnswer(),
                                           backend.hasCard(),
                                           viewport ? QVariant(viewport->height()) : QVariant()};
                stableTurns = current == previous ? stableTurns + 1 : 1;
                previous = current;
                return stableTurns >= 2;
            },
            1000);
    }
};

QString manyCardLines(int count) {
    QString text;
    for (int i = 0; i < count; ++i)
        text += QStringLiteral("<div>line %1 stays on one line</div>").arg(i);
    return text;
}

// Every text item under the Study empty state, so a removed waiting branch
// cannot leave its wording behind while "All caught up." stays intact.
QStringList studyEmptyTexts(const StudyViewFixture &fixture) {
    QStringList texts;
    QQuickItem *empty = fixture.item(QStringLiteral("studyEmptyMessage"));
    if (!empty)
        return texts;
    QList<QQuickItem *> pending{empty};
    while (!pending.isEmpty()) {
        QQuickItem *current = pending.takeLast();
        const QString text = current->property("text").toString();
        if (!text.isEmpty())
            texts << text;
        pending.append(current->childItems());
    }
    return texts;
}

} // namespace

void TestBackend::defaultPathsIgnoreOrganizationName() {
    // Scoped guards restore both variables even when an assertion below fails;
    // a manual restore after QVERIFY would leak state into later suites.
    ScopedEnv noDecks("OMACARDS_DECKS_DIR");
    ScopedEnv noState("OMACARDS_STATE_DB");

    const QString oldOrg = QCoreApplication::organizationName();
    auto ownedWithoutOrg = Backend::fromEnvironment();
    Backend &withoutOrg = *ownedWithoutOrg;
    const QString first = withoutOrg.decksDirectory();
    QCoreApplication::setOrganizationName("omarchy");
    auto ownedWithOrg = Backend::fromEnvironment();
    Backend &withOrg = *ownedWithOrg;
    const QString second = withOrg.decksDirectory();
    QCoreApplication::setOrganizationName(oldOrg);

    QCOMPARE(first, second);
    QVERIFY(!first.contains(QStringLiteral("omarchy")));
}

void TestBackend::backendCreatesCardAndRatesInCram() {
    QTemporaryDir dir;
    Backend backend(dir.path(), dir.filePath("state.db"));
    QString error;
    QVERIFY(backend.initialize(&error));
    QVERIFY(error.isEmpty());

    QVERIFY(backend.createDeck("Test", &error));
    QVERIFY(backend.createCard("Test", "Question?", "Answer", "basic", "tag", &error));
    QVERIFY(error.isEmpty());
    QCOMPARE(backend.totalCards(), 1);
    QCOMPARE(backend.decks(), QStringList({"Test"}));

    backend.selectDeck("Test");
    backend.setMode("cram");
    QVERIFY(backend.hasCard());
    backend.reveal();
    QVERIFY(backend.showingAnswer());
    backend.rate(3);
    QCOMPARE(backend.reviewed(), 1);
    QCOMPARE(backend.good(), 1);
    QCOMPARE(backend.reviewSummary().total, 0); // Cram keeps its Leitner-only path
}

void TestBackend::qmlCanRateCards() {
    QTemporaryDir dir;
    Backend backend(dir.path(), dir.filePath("state.db"));
    QString error;
    QVERIFY(backend.initialize(&error));
    QVERIFY(backend.createDeck("Test", &error));
    QVERIFY(backend.createCard("Test", "Question?", "Answer", "basic", {}, &error));
    backend.selectDeck("Test");
    backend.setMode("cram");
    backend.reveal();

    QQmlEngine engine;
    engine.rootContext()->setContextProperty("backend", &backend);
    QQmlComponent component(&engine);
    component.setData(R"QML(
        import QtQuick 2.15
        QtObject {
            Component.onCompleted: backend.rate(3)
        }
    )QML",
                      QUrl("qrc:/rate-test.qml"));
    QVERIFY2(component.isReady(), qPrintable(component.errorString()));
    QObject *object = component.create();
    QVERIFY2(object, qPrintable(component.errorString()));
    delete object;

    QCOMPARE(backend.reviewed(), 1);
    QCOMPARE(backend.good(), 1);
}

void TestBackend::createCardRejectsInvalidType() {
    QTemporaryDir dir;
    Backend backend(dir.path(), dir.filePath("state.db"));
    QString error;
    QVERIFY(backend.initialize(&error));
    QVERIFY(backend.createDeck("Test", &error));
    QVERIFY(!backend.createCard("Test", "Q", "A", "nonsense", {}, &error));
    QCOMPARE(error, QString("cards[0] has an invalid type: nonsense"));
    QVERIFY(backend.allDecks().first().cards.isEmpty());
}

void TestBackend::backendEditsCardsWithUndo() {
    QTemporaryDir dir;
    Backend backend(dir.path(), dir.filePath("state.db"));
    QString error;
    QVERIFY(backend.initialize(&error));
    QVERIFY(backend.createDeck("Test", &error));
    QVERIFY(backend.createCard("Test", "Question?", "Answer", "basic", "tag", &error));

    const Card original = backend.allDecks().last().cards.first();
    const QString changedId = original.id;
    QVERIFY(backend.modifyCard("Test", changedId, "Edited {{c1::blank}}?", "Better", "cloze", "a, b", &error));
    QVERIFY(error.isEmpty());
    const Card edited = backend.allDecks().last().cards.first();
    QCOMPARE(edited.question, QString("Edited {{c1::blank}}?"));
    QCOMPARE(edited.answer, QString("Better"));
    QCOMPARE(edited.type.kind, CardType::Cloze);
    QCOMPARE(edited.tags, QStringList({"a", "b"}));
    QCOMPARE(edited.id, changedId); // an edit keeps the id
    QVERIFY(backend.canUndo());

    backend.undo();
    QCOMPARE(backend.allDecks().last().cards.first().question, QString("Question?"));
    QVERIFY(backend.canRedo());

    backend.redo();
    QCOMPARE(backend.allDecks().last().cards.first().question, QString("Edited {{c1::blank}}?"));

    QVERIFY(backend.deleteCard("Test", backend.allDecks().last().cards.first().id, &error));
    QVERIFY(backend.allDecks().last().cards.isEmpty());
    backend.undo();
    QCOMPARE(backend.allDecks().last().cards.size(), 1);
}

void TestBackend::backendDeletesDeckAndUndoes() {
    QTemporaryDir dir;
    Backend backend(dir.path(), dir.filePath("state.db"));
    QString error;
    QVERIFY(backend.initialize(&error));
    QVERIFY(backend.createDeck("Temporary", &error));
    QVERIFY(backend.decks().contains("Temporary"));

    QVERIFY(backend.removeDeck("Temporary", &error));
    QVERIFY(!backend.decks().contains("Temporary"));
    QVERIFY(!QFileInfo::exists(dir.filePath("Temporary.txt")));

    backend.undo();
    QVERIFY(backend.decks().contains("Temporary"));
    QVERIFY(QFileInfo::exists(dir.filePath("Temporary.txt")));
}

void TestBackend::backendFiltersCardList() {
    QTemporaryDir dir;
    Backend backend(dir.path(), dir.filePath("state.db"));
    QString error;
    QVERIFY(backend.initialize(&error));
    QVERIFY(backend.createDeck("Filter", &error));
    QVERIFY(backend.createCard("Filter", "alpha question", "one", "basic", "red", &error));
    QVERIFY(backend.createCard("Filter", "beta question", "two", "basic", "blue", &error));
    backend.selectDeck("Filter");
    QCOMPARE(backend.cardList().size(), 2);

    backend.setCardFilter("blue");
    QCOMPARE(backend.cardList().size(), 1);
    QCOMPARE(backend.cardList().first().toMap().value("question").toString(), QString("beta question"));

    backend.setCardFilter("alpha");
    QCOMPARE(backend.cardList().size(), 1);
    QCOMPARE(backend.searchCards("alpha").size(), 1);
}

void TestBackend::backendImportsAnkiClozeAndMedia() {
    QTemporaryDir dir;
    const QString package = dir.filePath("sample.apkg");
    const QString database = dir.filePath("collection.anki2");
    {
        QSqlDatabase db = QSqlDatabase::addDatabase("QSQLITE", "apkg-fixture");
        db.setDatabaseName(database);
        QVERIFY(db.open());
        QSqlQuery query(db);
        QVERIFY(query.exec("CREATE TABLE models (id INTEGER, type INTEGER)"));
        QVERIFY(query.exec("INSERT INTO models VALUES (1, 0), (2, 1)"));
        QVERIFY(query.exec("CREATE TABLE notes (flds TEXT, mid INTEGER, tags TEXT)"));
        const QString sep(1, QChar(0x1f));
        QVERIFY(query.exec(
            QString("INSERT INTO notes VALUES ('Basic &amp; <b>bold</b>%1back with <img src=\"0\">', 1, ' tag1 tag2 ')")
                .arg(sep)));
        QVERIFY(query.exec("INSERT INTO notes VALUES ('The {{c1::cat::animal}} sleeps', 2, 'cloze')"));
        db.close();
    }
    QSqlDatabase::removeDatabase("apkg-fixture");
    QFile mediaMap(dir.filePath("media"));
    QVERIFY(mediaMap.open(QIODevice::WriteOnly));
    mediaMap.write(R"({"0":"image.png"})");
    mediaMap.close();
    QFile image(dir.filePath("0"));
    QVERIFY(image.open(QIODevice::WriteOnly));
    image.write("png-bytes");
    image.close();

    QProcess zip;
    zip.setWorkingDirectory(dir.path());
    zip.start("zip", {"-q", package, "collection.anki2", "media", "0"});
    QVERIFY(zip.waitForFinished(10000));
    QCOMPARE(zip.exitCode(), 0);

    const QString decks = dir.filePath("decks");
    Backend backend(decks, dir.filePath("state.db"));
    QString error;
    QVERIFY(backend.initialize(&error));
    QVERIFY2(backend.importApkg(package, "Anki", &error), qPrintable(error));
    QVERIFY(backend.decks().contains("Anki"));
    QVector<Card> cards;
    for (const Deck &deck : backend.allDecks())
        if (deck.name == "Anki")
            cards = deck.cards;
    QCOMPARE(cards.size(), 2);
    const Card *basic = nullptr;
    const Card *cloze = nullptr;
    for (const Card &card : cards) {
        if (card.type.kind == CardType::Cloze)
            cloze = &card;
        else
            basic = &card;
    }
    QVERIFY(basic && cloze);
    QCOMPARE(basic->question, QString("Basic & bold"));
    QVERIFY(basic->answer.contains("<img src=\"file://"));
    QCOMPARE(basic->tags, QStringList({"tag1", "tag2"}));
    QCOMPARE(cloze->question, QString("The {{c1::cat}} sleeps"));
    QVERIFY(QFile::exists(decks + "/media/Anki/image.png"));
}

void TestBackend::backendAppliesDayStartToDueCards() {
    QTemporaryDir dir;
    const QString database = dir.filePath("state.db");
    {
        Backend backend(dir.path(), database);
        QString error;
        QVERIFY(backend.initialize(&error));
        QVERIFY(backend.createDeck("Timing", &error));
        QVERIFY(backend.createCard("Timing", "Late due", "A", "basic", {}, &error));
        backend.selectDeck("Timing");

        const Card *target = nullptr;
        for (const Deck &deck : backend.allDecks())
            for (const Card &card : deck.cards)
                if (card.question == "Late due")
                    target = &card;
        QVERIFY(target);

        // Due late today: available all today under a midnight rollover.
        FsrsState state;
        state.due = QDateTime(QDate::currentDate(), QTime(22, 0)).toMSecsSinceEpoch();
        state.lastReview = QDateTime(QDate::currentDate().addDays(-1), QTime(22, 0)).toMSecsSinceEpoch();
        state.reps = 1;
        Store store(database);
        QVERIFY(store.open(&error));
        store.save(target->id, DeckIO::contentHash(*target), state);
        backend.refresh();

        const QVariantList midnightList = backend.cardList();
        QCOMPARE(midnightList.size(), 1);
        QVERIFY(Config::isDueByDay(state.due, QDateTime::currentMSecsSinceEpoch(), 0));
        QVERIFY(midnightList.first().toMap().value("isDue").toBool());
        QCOMPARE(midnightList.first().toMap().value("dueText").toString(), QString("due now"));
        QCOMPARE(backend.counts(CountScope::allDecks()).dueNow(), 1);

        backend.setDayStartHour(3);
        QCOMPARE(backend.dayStartHour(), 3);
        const bool dueAtThree = Config::isDueByDay(state.due, QDateTime::currentMSecsSinceEpoch(), 3);
        const QVariantList shiftedList = backend.cardList();
        QCOMPARE(shiftedList.size(), 1);
        QCOMPARE(shiftedList.first().toMap().value("isDue").toBool(), dueAtThree);
        QCOMPARE(backend.counts(CountScope::allDecks()).dueNow(), dueAtThree ? 1 : 0);
    }
    Backend reopened(dir.path(), database);
    QString error;
    QVERIFY(reopened.initialize(&error));
    QCOMPARE(reopened.dayStartHour(), 3);
}

void TestBackend::backendReportsNewCountAndDeckSummaries() {
    QTemporaryDir dir;
    Backend backend(dir.path(), dir.filePath("state.db"));
    QString error;
    QVERIFY(backend.initialize(&error));
    QVERIFY(backend.createDeck("Alpha", &error));
    for (int i = 0; i < 4; ++i)
        QVERIFY(backend.createCard("Alpha", QString("A%1").arg(i), "a", "basic", {}, &error));
    QVERIFY(backend.createDeck("Beta", &error));
    QVERIFY(backend.createCard("Beta", "B0", "b", "basic", {}, &error));

    QCOMPARE(backend.totalCards(), 5);
    // Each Deck starts with the configured allowance; the Current Deck is Beta.
    QCOMPARE(backend.newCount(), 1);
    backend.selectDeck("Alpha");
    QCOMPARE(backend.newCount(), 4);

    const QVariantList summaries = backend.deckSummaries();
    QCOMPARE(summaries.size(), 2);
    QCOMPARE(summaries.at(0).toMap().value("name").toString(), QString("Alpha"));
    QCOMPARE(summaries.at(0).toMap().value("cards").toInt(), 4);
    QCOMPARE(summaries.at(0).toMap().value("new").toInt(), 4);
    QCOMPARE(summaries.at(1).toMap().value("name").toString(), QString("Beta"));
    QCOMPARE(summaries.at(1).toMap().value("new").toInt(), 1);

    backend.setNewCardAllowance(3);
    QCOMPARE(backend.newCount(), 3);
    const QVariantList capped = backend.deckSummaries();
    QCOMPARE(capped.at(0).toMap().value("new").toInt(), 3);
    QCOMPARE(capped.at(1).toMap().value("new").toInt(), 1);
    backend.selectDeck("Beta");
    QCOMPARE(backend.newCount(), 1);
}

void TestBackend::qmlCanNavigateLibraryCards() {
    QTemporaryDir dir;
    Backend backend(dir.path(), dir.filePath("state.db"));
    QString error;
    QVERIFY(backend.initialize(&error));
    QVERIFY(backend.createDeck("Test", &error));
    for (int i = 0; i < 3; ++i)
        QVERIFY(backend.createCard("Test", QString("Q%1").arg(i), "A", "basic", {}, &error));
    backend.selectDeck("Test");

    MainWindowHarness view(backend);
    QVERIFY(view.window);

    QCOMPARE(view.window->property("cardIndex").toInt(), 0);
    QVERIFY(QMetaObject::invokeMethod(view.window, "moveCardSelection", Q_ARG(QVariant, 1)));
    QCOMPARE(view.window->property("cardIndex").toInt(), 1);
    QVERIFY(QMetaObject::invokeMethod(view.window, "moveCardSelection", Q_ARG(QVariant, -1)));
    QCOMPARE(view.window->property("cardIndex").toInt(), 0);
    QVERIFY(QMetaObject::invokeMethod(view.window, "moveCardSelection", Q_ARG(QVariant, -1)));
    QCOMPARE(view.window->property("cardIndex").toInt(), 2); // wraps around

    QVariant selected;
    QVERIFY(QMetaObject::invokeMethod(view.window, "selectedCard", Q_RETURN_ARG(QVariant, selected)));
    QCOMPARE(selected.toMap().value("question").toString(), QString("Q2"));

    QVERIFY(QMetaObject::invokeMethod(view.window, "removeSelectedCard"));
    QCOMPARE(backend.totalCards(), 2);
    QCOMPARE(backend.cardList().size(), 2);
}

namespace {
// Three decks with a known selector order: Alpha is Current, Beta was selected
// before it, and Gamma was added straight to disk so it has no recency record.
void prepareSelectorDecks(Backend &backend, QString *error) {
    QVERIFY(backend.createDeck("Alpha", error));
    QVERIFY(backend.createCard("Alpha", "alpha one", "A1", "basic", {}, error));
    QVERIFY(backend.createCard("Alpha", "alpha two", "A2", "basic", {}, error));
    QVERIFY(backend.createDeck("Beta", error));
    QVERIFY(backend.createCard("Beta", "beta one", "B1", "basic", {}, error));
    const QDir dir(backend.decksDirectory());
    QVERIFY(TestSupport::writeFile(dir.filePath("Gamma.txt"), "# Deck: Gamma\n"));
    backend.refresh();
    backend.selectDeck("Beta");
    backend.selectDeck("Alpha");
}
// Popup delegates can be reachable through visual children rather than QObject
// children, so selector tests accept either traversal.
QQuickItem *pickerItem(const MainWindowHarness &view, const QString &objectName) {
    if (QQuickItem *found = view.item(objectName))
        return found;
    return view.visualItem(objectName);
}

// Observable adapter for both selectors: a row is identified by its visible
// name label, and the accent-coloured row is the Candidate. Tests read these
// standard item properties instead of component-only names and tooltips.
QQuickItem *selectorNameLabel(QQuickItem *row, const QString &name) {
    if (!row)
        return nullptr;
    QList<QQuickItem *> pending = row->childItems();
    while (!pending.isEmpty()) {
        QQuickItem *current = pending.takeLast();
        if (current->property("text").toString() == name)
            return current;
        pending.append(current->childItems());
    }
    return nullptr;
}

QQuickItem *selectorRow(const MainWindowHarness &view, const QString &popupName, const QString &name) {
    for (int i = 0; i < 12; ++i) {
        QQuickItem *row = pickerItem(view, popupName + QStringLiteral("Row%1").arg(i));
        if (row && selectorNameLabel(row, name))
            return row;
    }
    return nullptr;
}

QString selectorCandidate(const MainWindowHarness &view, const QString &popupName) {
    const QColor accent(Theme().accent());
    for (int i = 0; i < 12; ++i) {
        QQuickItem *row = pickerItem(view, popupName + QStringLiteral("Row%1").arg(i));
        if (!row || qvariant_cast<QColor>(row->property("color")) != accent)
            continue;
        QList<QQuickItem *> pending = row->childItems();
        while (!pending.isEmpty()) {
            QQuickItem *current = pending.takeLast();
            if (current->property("text").isValid() &&
                qvariant_cast<QFont>(current->property("font")).pixelSize() == 14)
                return current->property("text").toString();
            pending.append(current->childItems());
        }
    }
    return QString();
}

QQuickItem *popupRowInViewport(const MainWindowHarness &view, QQuickItem *list, const QString &popupName,
                               const QString &name) {
    if (!list)
        return nullptr;
    QQuickItem *row = selectorRow(view, popupName, name);
    if (!row)
        return nullptr;
    const qreal top = list->property("contentY").toReal();
    const qreal bottom = top + list->height();
    const qreal y = row->mapToItem(list, QPointF(0, 0)).y();
    return y >= top && y + row->height() <= bottom ? row : nullptr;
}

void scrollPopupListTo(QQuickItem *list, const QString &name) {
    QVERIFY(list);
    QVERIFY(QMetaObject::invokeMethod(list, "scrollToRow", Q_ARG(QVariant, name)));
}

QObject *pickerObject(const MainWindowHarness &view, const QString &objectName) {
    return view.window ? view.window->findChild<QObject *>(objectName) : nullptr;
}

// Everything a learner can observe after cancelling: the selector and its
// popup are shut, the Candidate matches Current, and no deck was committed.
QVariantMap deckSelectorCancelState(const MainWindowHarness &view, const QString &triggerName, const QString &popupName,
                                    const Backend &backend) {
    QVariantMap state;
    QQuickItem *selector = pickerItem(view, triggerName);
    QObject *popup = pickerObject(view, popupName);
    state.insert(QStringLiteral("selectorOpen"), selector && selector->property("open").toBool());
    state.insert(QStringLiteral("popupOpened"), popup && popup->property("opened").toBool());
    state.insert(QStringLiteral("candidate"), selector ? selector->property("candidateName").toString() : QString());
    state.insert(QStringLiteral("candidateRow"), selectorCandidate(view, popupName));
    state.insert(QStringLiteral("currentDeck"), backend.currentDeck());
    QStringList order;
    for (const QVariant &entry : backend.deckSelector())
        order << entry.toMap().value(QStringLiteral("name")).toString();
    state.insert(QStringLiteral("deckOrder"), order);
    return state;
}

QPoint centerInWindow(QQuickWindow *window, QQuickItem *item) {
    return window->contentItem()->mapFromScene(item->mapToScene(item->boundingRect().center())).toPoint();
}

QString homeStatValue(const MainWindowHarness &view, const QString &label) {
    auto *window = qobject_cast<QQuickWindow *>(view.window);
    if (!window)
        return QString();
    QList<QQuickItem *> pending{window->contentItem()};
    while (!pending.isEmpty()) {
        QQuickItem *item = pending.takeLast();
        if (item->property("label").toString() == label)
            return item->property("value").toString();
        pending.append(item->childItems());
    }
    return QString();
}

QString reviewButtonLabel(const StudyViewFixture &fixture) {
    QQuickItem *button = fixture.item(QStringLiteral("studyReviewButton"));
    return button ? button->property("label").toString() : QString();
}

bool waitForScreen(const MainWindowHarness &view, const QString &screen) {
    return QTest::qWaitFor([&]() { return view.screenName() == screen; }, 1000);
}

bool waitForPopupVisible(const MainWindowHarness &view, const QString &popupName) {
    return QTest::qWaitFor(
        [&]() {
            QObject *popup = pickerObject(view, popupName);
            return popup && popup->property("visible").toBool();
        },
        1000);
}

bool waitForPickerOpen(const MainWindowHarness &view, const QString &triggerName, bool open) {
    return QTest::qWaitFor(
        [&]() {
            QQuickItem *picker = pickerItem(view, triggerName);
            return picker && picker->property("open").toBool() == open;
        },
        1000);
}

bool waitForVisible(QQuickItem *item, bool visible) {
    return QTest::qWaitFor([&]() { return item && item->isVisible() == visible; }, 1000);
}

bool waitForContentY(QQuickItem *flickable, qreal expected) {
    return QTest::qWaitFor(
        [&]() { return flickable && qAbs(flickable->property("contentY").toReal() - expected) < 1.0; }, 1000);
}

// Rich text lays out over later frames. A contentY written while the viewport
// is still measuring is clamped away when the final contentHeight arrives, so
// wait for a settled height and a real overflow before trusting an offset.
bool waitForStudyOverflow(QQuickItem *flickable, int timeoutMs = 2000) {
    qreal previous = -1;
    int stableTurns = 0;
    return QTest::qWaitFor(
        [&]() {
            const qreal contentHeight = flickable ? flickable->property("contentHeight").toReal() : 0.0;
            stableTurns = qAbs(contentHeight - previous) < 0.5 ? stableTurns + 1 : 0;
            previous = contentHeight;
            return stableTurns >= 3 && flickable && contentHeight > flickable->property("height").toReal() + 96;
        },
        timeoutMs);
}

bool waitForShowingAnswer(const StudyViewFixture &fixture, bool showing) {
    return QTest::qWaitFor([&]() { return fixture.backend.showingAnswer() == showing; }, 1000);
}

bool waitForReviewed(const StudyViewFixture &fixture, int reviewed) {
    return QTest::qWaitFor([&]() { return fixture.backend.reviewed() == reviewed; }, 1000);
}

bool waitForCardIndex(const MainWindowHarness &view, int index) {
    return QTest::qWaitFor([&]() { return view.window && view.window->property("cardIndex").toInt() == index; }, 1000);
}

bool waitForDeckPresent(const Backend &backend, const QString &name) {
    return QTest::qWaitFor([&]() { return backend.decks().contains(name); }, 1000);
}

bool waitForCardCountAtLeast(const Backend &backend, int count) {
    return QTest::qWaitFor([&]() { return backend.cardList().size() >= count; }, 1000);
}

bool waitForItemText(QQuickItem *item, const QString &text) {
    return QTest::qWaitFor([&]() { return item && item->property("text").toString() == text; }, 1000);
}

bool waitForReviewButtonLabel(const StudyViewFixture &fixture, const QString &label) {
    return QTest::qWaitFor([&]() { return reviewButtonLabel(fixture) == label; }, 1000);
}

bool waitForStudyEmptyText(const StudyViewFixture &fixture, const QString &text) {
    return QTest::qWaitFor([&]() { return studyEmptyTexts(fixture).contains(text); }, 1000);
}

bool waitForQuestionContains(const StudyViewFixture &fixture, const QString &fragment) {
    return QTest::qWaitFor([&]() { return fixture.backend.question().contains(fragment); }, 1000);
}

bool waitForHasCard(const StudyViewFixture &fixture, bool hasCard) {
    return QTest::qWaitFor([&]() { return fixture.backend.hasCard() == hasCard; }, 1000);
}

// The Library highlight is observable through the window's selected Card and
// the list position it occupies, without reaching into the return context.
int cardIndexForId(const Backend &backend, const QString &id) {
    const QVariantList cards = backend.cardList();
    for (int i = 0; i < cards.size(); ++i) {
        if (cards.at(i).toMap().value(QStringLiteral("id")).toString() == id)
            return i;
    }
    return -1;
}

QString cardFieldForId(const Backend &backend, const QString &id, const QString &field) {
    const QVariantList cards = backend.cardList();
    for (const QVariant &entry : cards) {
        const QVariantMap card = entry.toMap();
        if (card.value(QStringLiteral("id")).toString() == id)
            return card.value(field).toString();
    }
    return QString();
}

QString selectedCardId(const MainWindowHarness &view) {
    QVariant selected;
    if (!QMetaObject::invokeMethod(view.window, "selectedCard", Q_RETURN_ARG(QVariant, selected)))
        return QString();
    return selected.toMap().value(QStringLiteral("id")).toString();
}

// Several screens have a Home button; only the visible one belongs to the
// screen under test.
QQuickItem *visibleHomeButton(const MainWindowHarness &view) {
    auto *window = qobject_cast<QQuickWindow *>(view.window);
    if (!window)
        return nullptr;
    QList<QQuickItem *> pending{window->contentItem()};
    while (!pending.isEmpty()) {
        QQuickItem *item = pending.takeLast();
        if (item->isVisible() && item->property("label").toString() == QStringLiteral("Home") &&
            item->property("hint").toString() == QStringLiteral("Esc"))
            return item;
        pending.append(item->childItems());
    }
    return nullptr;
}

} // namespace

void TestBackend::qmlStudyAllDueButtonShowsStateAndPosition() {
    QTemporaryDir dir;
    Backend backend(dir.path(), dir.filePath("state.db"));
    QString error;
    QVERIFY(backend.initialize(&error));
    QVERIFY(backend.createDeck("Alpha", &error));
    QVERIFY(backend.createDeck("Beta", &error));
    backend.selectDeck("Alpha");

    MainWindowHarness view(backend);
    QVERIFY(view.window);
    auto *window = qobject_cast<QQuickWindow *>(view.window);
    QVERIFY(window);
    QVERIFY(QTest::qWaitForWindowExposed(window));

    QQuickItem *button = view.item(QStringLiteral("homeStudyAllDueButton"));
    QVERIFY(button);
    QVERIFY(button->isVisible());
    QCOMPARE(button->property("label").toString(), QStringLiteral("Study all due"));
    QVERIFY(!button->property("enabled").toBool());
    QCOMPARE(backend.dueCount(), 0);
    QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, centerInWindow(window, button));
    QCOMPARE(view.screenName(), QStringLiteral("home"));

    // Due work only in another Deck still enables the button.
    QVERIFY(backend.createCard("Beta", "Beta question", "B1", "basic", {}, &error));
    QVERIFY(QTest::qWaitFor([&]() { return backend.dueCount() > 0; }, 1000));
    QVERIFY(QTest::qWaitFor([&]() { return button->property("enabled").toBool(); }, 1000));
    QCOMPARE(backend.currentDeck(), QStringLiteral("Alpha"));

    const auto actionWithLabel = [&](const QString &label) {
        for (QQuickItem *sibling : button->parentItem()->childItems()) {
            if (sibling->property("label").toString() == label)
                return sibling;
        }
        return static_cast<QQuickItem *>(nullptr);
    };
    // The work is in another Deck, so this Deck's primary action offers
    // "Review anyway" rather than claiming scheduled work in Alpha.
    QQuickItem *startReview = actionWithLabel(QStringLiteral("Review anyway"));
    QQuickItem *cram = actionWithLabel(QStringLiteral("Cram"));
    QVERIFY(startReview && cram);
    QVERIFY(startReview->x() < button->x());
    QVERIFY(button->x() < cram->x());
}

void TestBackend::qmlStudyAllDueStartsFreshAcrossDecks() {
    QTemporaryDir dir;
    ScopedEnv delay("OMACARDS_AGAIN_DELAY_MS", "200");
    Backend backend(dir.path(), dir.filePath("state.db"));
    QString error;
    QVERIFY(backend.initialize(&error));
    QVERIFY(backend.createDeck("Alpha", &error));
    QVERIFY(backend.createCard("Alpha", "Alpha first", "A1", "basic", {}, &error));
    QVERIFY(backend.createCard("Alpha", "Alpha second", "A2", "basic", {}, &error));
    QVERIFY(backend.createDeck("Beta", &error));
    QVERIFY(backend.createCard("Beta", "Beta question", "B1", "basic", {}, &error));
    backend.selectDeck("Alpha");

    // Dirty the Current Deck Study session with a Pending repeat and a counter.
    QVERIFY(backend.question().contains(QStringLiteral("Alpha first")));
    const QString repeatedId = backend.currentCardId();
    backend.reveal();
    backend.rate(1);
    QCOMPARE(backend.reviewed(), 1);
    QVERIFY(backend.question().contains(QStringLiteral("Alpha second")));

    MainWindowHarness view(backend);
    QVERIFY(view.window);
    auto *window = qobject_cast<QQuickWindow *>(view.window);
    QVERIFY(window);
    QVERIFY(QTest::qWaitForWindowExposed(window));
    QQuickItem *button = view.item(QStringLiteral("homeStudyAllDueButton"));
    QVERIFY(button && button->isVisible() && button->property("enabled").toBool());

    QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, centerInWindow(window, button));
    QVERIFY(QTest::qWaitFor([&]() { return view.screenName() == QStringLiteral("study"); }, 1000));
    QCOMPARE(backend.mode(), QStringLiteral("review"));
    QCOMPARE(backend.currentDeck(), QStringLiteral("Alpha"));
    QCOMPARE(backend.reviewed(), 0);
    QQuickItem *summary = view.item(QStringLiteral("studyDeckLabel"));
    QVERIFY(summary);
    QVERIFY2(summary->property("text").toString().contains(QStringLiteral("Alpha")),
             qPrintable(summary->property("text").toString()));

    // The All-decks queue starts with the remaining Current Deck card.
    QVERIFY2(backend.question().contains(QStringLiteral("Alpha second")), qPrintable(backend.question()));
    QTest::keyClick(window, Qt::Key_Space);
    QVERIFY(QTest::qWaitFor([&]() { return backend.showingAnswer(); }, 1000));
    QTest::keyClick(window, Qt::Key_2);
    QVERIFY(QTest::qWaitFor([&]() { return backend.reviewed() == 1 && !backend.showingAnswer(); }, 1000));

    // It then reaches another Deck. The old Pending repeat cannot take this
    // turn: with its short delay it would have done so had it survived.
    QTest::qWait(10); // the old 5 ms repeat would have fired by now
    QVERIFY2(backend.question().contains(QStringLiteral("Beta question")),
             qPrintable(QStringLiteral("question=%1 reviewed=%2 current=%3 repeated=%4")
                            .arg(backend.question(), QString::number(backend.reviewed()), backend.currentCardId(),
                                 repeatedId)));
    QVERIFY(backend.currentCardId() != repeatedId);
    QTest::keyClick(window, Qt::Key_Space);
    QVERIFY(QTest::qWaitFor([&]() { return backend.showingAnswer(); }, 1000));
    QTest::keyClick(window, Qt::Key_2);
    QVERIFY(QTest::qWaitFor([&]() { return !backend.hasCard(); }, 1000));

    QQuickItem *empty = view.item(QStringLiteral("studyEmptyMessage"));
    QVERIFY(empty && empty->isVisible());
    QStringList texts;
    QList<QQuickItem *> pending{empty};
    while (!pending.isEmpty()) {
        QQuickItem *current = pending.takeLast();
        const QString text = current->property("text").toString();
        if (!text.isEmpty())
            texts << text;
        pending.append(current->childItems());
    }
    QVERIFY(texts.contains(QStringLiteral("All caught up.")));
    QCOMPARE(backend.currentDeck(), QStringLiteral("Alpha"));
    QCOMPARE(backend.reviewed(), 2);
}

void TestBackend::qmlAllDueEmptyStateNamesDeckForCram() {
    QTemporaryDir dir;
    Backend backend(dir.path(), dir.filePath("state.db"));
    QString error;
    QVERIFY(backend.initialize(&error));
    QVERIFY(backend.createDeck("Alpha", &error));
    QVERIFY(backend.createCard("Alpha", "Alpha first", "A1", "basic", {}, &error));
    QVERIFY(backend.createCard("Alpha", "Alpha second", "A2", "basic", {}, &error));
    QVERIFY(backend.createDeck("Beta", &error));
    QVERIFY(backend.createCard("Beta", "Beta question", "B1", "basic", {}, &error));
    backend.selectDeck("Alpha");

    MainWindowHarness view(backend);
    QVERIFY(view.window);
    auto *window = qobject_cast<QQuickWindow *>(view.window);
    QVERIFY(window);
    QVERIFY(QTest::qWaitForWindowExposed(window));
    QQuickItem *button = view.item(QStringLiteral("homeStudyAllDueButton"));
    QVERIFY(button && button->property("enabled").toBool());

    QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, centerInWindow(window, button));
    QVERIFY(QTest::qWaitFor([&]() { return view.screenName() == QStringLiteral("study"); }, 1000));
    QVERIFY(backend.allDueSession());

    // Good on every due card empties the All-decks session.
    for (int guard = 0; guard < 8 && backend.hasCard(); ++guard) {
        QTest::keyClick(window, Qt::Key_Space);
        QVERIFY(QTest::qWaitFor([&]() { return backend.showingAnswer(); }, 1000));
        QTest::keyClick(window, Qt::Key_2);
        QVERIFY(QTest::qWaitFor([&]() { return !backend.showingAnswer(); }, 1000));
    }
    QVERIFY(!backend.hasCard());
    QVERIFY(backend.allDueSession());

    QQuickItem *empty = view.item(QStringLiteral("studyEmptyMessage"));
    QVERIFY(empty);
    QVERIFY(waitForVisible(empty, true));
    const auto emptyTexts = [&]() {
        QStringList texts;
        QList<QQuickItem *> pending{empty};
        while (!pending.isEmpty()) {
            QQuickItem *current = pending.takeLast();
            const QString text = current->property("text").toString();
            if (!text.isEmpty())
                texts << text;
            pending.append(current->childItems());
        }
        return texts;
    };
    const QString allDueHint = "Nothing is due in any deck. Add a card, import a file, "
                               "or keep the material warm with cram.";
    const QString deckHint = "Nothing is waiting in this deck. Add a card, import a file, "
                             "or keep the material warm with cram.";
    const QStringList texts = emptyTexts();
    QVERIFY2(texts.contains(allDueHint), qPrintable(texts.join('|')));
    QVERIFY(texts.contains(QStringLiteral("Cram Alpha")));
    QVERIFY(!texts.contains(QStringLiteral("Cram this deck")));
    QVERIFY(!texts.contains(deckHint));

    // The renamed action still crams the Current Deck.
    QQuickItem *cram = nullptr;
    QList<QQuickItem *> pending{empty};
    while (!pending.isEmpty() && !cram) {
        QQuickItem *current = pending.takeLast();
        if (current->property("label").toString() == QStringLiteral("Cram Alpha"))
            cram = current;
        pending.append(current->childItems());
    }
    QVERIFY(cram);
    QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, centerInWindow(window, cram));
    const auto cramReady = [&]() { return backend.mode() == QStringLiteral("cram") && backend.hasCard(); };
    QVERIFY(QTest::qWaitFor(cramReady, 1000));
    QCOMPARE(backend.currentDeck(), QStringLiteral("Alpha"));
    QVERIFY(!backend.allDueSession());
    QVERIFY2(backend.question().contains(QStringLiteral("Alpha")), qPrintable(backend.question()));
}

void TestBackend::qmlDeckSelectorShowsCurrentDeckAndCounts() {
    QTemporaryDir dir;
    Backend backend(dir.path(), dir.filePath("state.db"));
    QString error;
    QVERIFY(backend.initialize(&error));
    prepareSelectorDecks(backend, &error);

    MainWindowHarness view(backend);
    QVERIFY(view.window);
    auto *window = qobject_cast<QQuickWindow *>(view.window);
    QVERIFY(window);
    QVERIFY(QTest::qWaitForWindowExposed(window));

    QQuickItem *homeSelector = view.item(QStringLiteral("homeDeckSelector"));
    QVERIFY(homeSelector);
    const QString selectorClass = QString::fromLatin1(homeSelector->metaObject()->className());
    QVERIFY2(!selectorClass.contains("ComboBox"), qPrintable(selectorClass));
    QVERIFY(!homeSelector->property("open").toBool());
    QCOMPARE(homeSelector->property("candidateName").toString(), QString("Alpha"));

    QQuickItem *homeSummary = view.item(QStringLiteral("homeDeckLabel"));
    QVERIFY(homeSummary);
    const QString homeText = homeSummary->property("text").toString();
    QVERIFY2(homeText.contains("Alpha"), qPrintable(homeText));
    QVERIFY2(homeText.contains("2 cards"), qPrintable(homeText));
    QVERIFY2(homeText.contains("0 due"), qPrintable(homeText));
    QQuickItem *chevron = view.item(QStringLiteral("homeDeckSelectorChevron"));
    QVERIFY(chevron);
    QVERIFY(!chevron->property("text").toString().isEmpty());
    QQuickItem *hint = view.item(QStringLiteral("homeDeckSelectorHint"));
    QVERIFY(hint);
    QVERIFY2(hint->property("text").toString().contains("[ / ]"), qPrintable(hint->property("text").toString()));

    QVERIFY(QMetaObject::invokeMethod(homeSelector, "openAtCurrent"));
    QVERIFY(waitForPopupVisible(view, QStringLiteral("homeDeckPopup")));
    QObject *popup = pickerObject(view, QStringLiteral("homeDeckPopup"));
    QVERIFY(popup);
    QVERIFY(popup->property("visible").toBool());
    QCOMPARE(popup->property("width").toInt(), 320);

    QQuickItem *list = pickerItem(view, QStringLiteral("homeDeckPopupList"));
    QVERIFY(list);
    QCOMPARE(list->property("height").toInt(), 264); // five rows plus four gaps
    QQuickItem *footer = pickerItem(view, QStringLiteral("homeDeckPopupFooter"));
    QVERIFY(footer);
    const QString footerText = footer->property("text").toString();
    QVERIFY2(footerText.contains("Enter switch"), qPrintable(footerText));
    QVERIFY2(footerText.contains("Esc cancel"), qPrintable(footerText));

    QQuickItem *row = pickerItem(view, QStringLiteral("homeDeckPopupRow0"));
    QVERIFY(row);
    QVERIFY(selectorNameLabel(row, QStringLiteral("Alpha")));
    QVERIFY(row->property("candidate").toBool());
    QVERIFY(row->property("current").toBool());
    Theme expectedTheme;
    QCOMPARE(qvariant_cast<QColor>(row->property("color")), QColor(expectedTheme.accent()));
    QQuickItem *counts = pickerItem(view, QStringLiteral("homeDeckPopupRowCounts0"));
    QVERIFY(counts);
    const QString countsText = counts->property("text").toString();
    QVERIFY2(countsText.contains("2 cards"), qPrintable(countsText));
    QVERIFY2(countsText.contains("0 due"), qPrintable(countsText));
    // The Current row carries a checkmark marker, not a "Current" pill.
    QQuickItem *tag = pickerItem(view, QStringLiteral("homeDeckPopupRowTag0"));
    QVERIFY(tag);
    QVERIFY(tag->isVisible());
    const QString markerText = tag->property("tagText").toString();
    QCOMPARE(markerText, QString(QChar(0x2713)));
    QVERIFY2(!markerText.contains("Current"), qPrintable(markerText));
    QQuickItem *otherTag = pickerItem(view, QStringLiteral("homeDeckPopupRowTag1"));
    QVERIFY(otherTag);
    QVERIFY(!otherTag->isVisible());

    // Study now shares this picker, with its own trigger and popup names.
    QVERIFY(QMetaObject::invokeMethod(view.window, "startStudy", Q_ARG(QVariant, QString("review"))));
    QVERIFY(waitForScreen(view, QStringLiteral("study")));
    QQuickItem *studySelector = view.item(QStringLiteral("studyDeckSelector"));
    QVERIFY(studySelector);
    QCOMPARE(QString::fromLatin1(studySelector->metaObject()->className()), selectorClass);
    QVERIFY(!studySelector->property("open").toBool());
    QCOMPARE(studySelector->property("candidateName").toString(), QString("Alpha"));
    QQuickItem *studySummary = view.item(QStringLiteral("studyDeckLabel"));
    QVERIFY(studySummary);
    const QString studyText = studySummary->property("text").toString();
    QVERIFY2(studyText.contains("Alpha"), qPrintable(studyText));
    QVERIFY2(studyText.contains("2 cards"), qPrintable(studyText));
}

void TestBackend::qmlHomeFooterUsesCurrentDeckCardCount() {
    // No decks: the footer keeps its empty-collection prompt.
    {
        QTemporaryDir emptyDir;
        Backend empty(emptyDir.path(), emptyDir.filePath("state.db"));
        QString error;
        QVERIFY(empty.initialize(&error));
        MainWindowHarness emptyView(empty);
        QVERIFY(emptyView.window);
        auto *emptyWindow = qobject_cast<QQuickWindow *>(emptyView.window);
        QVERIFY(emptyWindow);
        QVERIFY(QTest::qWaitForWindowExposed(emptyWindow));
        QQuickItem *emptyFooter = emptyView.item(QStringLiteral("homeFooterSummary"));
        QVERIFY(emptyFooter);
        QCOMPARE(emptyFooter->property("text").toString(), QString("No decks yet"));
    }

    QTemporaryDir dir;
    Backend backend(dir.path(), dir.filePath("state.db"));
    QString error;
    QVERIFY(backend.initialize(&error));
    prepareSelectorDecks(backend, &error);
    // Alpha holds 2 of the 3 cards, so the collection total would read 3.
    QCOMPARE(backend.currentDeck(), QStringLiteral("Alpha"));
    QCOMPARE(backend.totalCards(), 3);

    MainWindowHarness view(backend);
    QVERIFY(view.window);
    auto *window = qobject_cast<QQuickWindow *>(view.window);
    QVERIFY(window);
    QVERIFY(QTest::qWaitForWindowExposed(window));

    QQuickItem *footer = view.item(QStringLiteral("homeFooterSummary"));
    QVERIFY(footer);
    const QString text = footer->property("text").toString();
    QVERIFY2(text.contains("Alpha"), qPrintable(text));
    QVERIFY2(text.contains("2 cards"), qPrintable(text));
    QVERIFY2(!text.contains("3 cards"), qPrintable(text));

    // The bottom status line used to repeat the Current Deck with the
    // collection total and the unexplained words "plain text".
    QQuickItem *status = view.item(QStringLiteral("studyStatusLabel"));
    QVERIFY(status);
    const QString statusText = status->property("text").toString();
    QVERIFY2(statusText.contains("Alpha"), qPrintable(statusText));
    QVERIFY2(statusText.contains("2 cards"), qPrintable(statusText));
    QVERIFY2(!statusText.contains("3 cards"), qPrintable(statusText));
    QVERIFY2(!statusText.contains("plain text"), qPrintable(statusText));
}

void TestBackend::qmlLibraryHeaderShowsScheduledCount() {
    QTemporaryDir dir;
    Backend backend(dir.path(), dir.filePath("state.db"));
    QString error;
    QVERIFY(backend.initialize(&error));
    QVERIFY(backend.createDeck("Alpha", &error));
    for (int i = 0; i < 3; ++i)
        QVERIFY(backend.createCard("Alpha", QString("Q%1").arg(i), "A", "basic", {}, &error));
    backend.selectDeck("Alpha");
    QVERIFY(backend.hasCard());

    // Two cards enter review through the normal session path; the third stays
    // new, so it is not scheduled.
    for (int i = 0; i < 2; ++i) {
        backend.reveal();
        QVERIFY(backend.showingAnswer());
        backend.rate(3);
    }
    QCOMPARE(backend.deckScheduled(), 2);
    const QVariantList summaries = backend.deckSummaries();
    QCOMPARE(summaries.size(), 1);
    QCOMPARE(summaries.first().toMap().value("scheduled").toInt(), 2);
    QCOMPARE(summaries.first().toMap().value("cards").toInt(), 3);

    MainWindowHarness view(backend);
    QVERIFY(view.window);
    auto *window = qobject_cast<QQuickWindow *>(view.window);
    QVERIFY(window);
    QVERIFY(QTest::qWaitForWindowExposed(window));
    QVERIFY(QMetaObject::invokeMethod(view.window, "openLibrary"));
    QVERIFY(waitForScreen(view, QStringLiteral("library")));

    QQuickItem *counts = view.item(QStringLiteral("libraryDeckCounts"));
    QVERIFY(counts);
    const QString text = counts->property("text").toString();
    QVERIFY2(text.contains("2 scheduled"), qPrintable(text));

    // The search filter narrows the visible list, not the Deck count.
    backend.setCardFilter("Q0");
    QVERIFY(QTest::qWaitFor([&]() { return backend.cardList().size() == 1; }, 1000));
    const auto headerShowsScheduled = [&]() { return counts->property("text").toString().contains("2 scheduled"); };
    QVERIFY(QTest::qWaitFor(headerShowsScheduled, 1000));
    const QString filteredText = counts->property("text").toString();
    QVERIFY2(filteredText.contains("1 card"), qPrintable(filteredText));
}

void TestBackend::qmlDeckCycleKeysWrapAndAreScoped() {
    QTemporaryDir dir;
    Backend backend(dir.path(), dir.filePath("state.db"));
    QString error;
    QVERIFY(backend.initialize(&error));
    prepareSelectorDecks(backend, &error);

    MainWindowHarness view(backend);
    QVERIFY(view.window);
    auto *window = qobject_cast<QQuickWindow *>(view.window);
    QVERIFY(window);
    QVERIFY(QTest::qWaitForWindowExposed(window));
    QCOMPARE(backend.currentDeck(), QString("Alpha"));
    QQuickItem *picker = view.item(QStringLiteral("homeDeckSelector"));
    QVERIFY(picker);

    const auto press = [&](Qt::Key key, const auto &ready) {
        QTest::keyClick(window, key);
        return QTest::qWaitFor(ready, 1000);
    };
    const auto candidate = [&]() { return picker->property("candidateName").toString(); };
    const auto isOpen = [&]() { return picker->property("open").toBool(); };

    // Opening never switches. Candidates move through the same ordered list in
    // both directions and wrap at each end.
    QVERIFY(press(Qt::Key_BracketRight, [&] { return isOpen() && candidate() == QString("Alpha"); }));
    QCOMPARE(backend.currentDeck(), QString("Alpha"));
    QVERIFY(isOpen());
    QCOMPARE(candidate(), QString("Alpha"));
    QVERIFY(press(Qt::Key_BracketRight, [&] { return candidate() == QString("Beta"); }));
    QCOMPARE(candidate(), QString("Beta"));
    QCOMPARE(backend.currentDeck(), QString("Alpha"));
    QVERIFY(pickerItem(view, QStringLiteral("homeDeckPopupRow1"))->property("candidate").toBool());
    QVERIFY(press(Qt::Key_BracketRight, [&] { return candidate() == QString("Gamma"); }));
    QCOMPARE(candidate(), QString("Gamma"));
    QVERIFY(press(Qt::Key_BracketRight, [&] { return candidate() == QString("Alpha"); }));
    QCOMPARE(candidate(), QString("Alpha"));
    QVERIFY(press(Qt::Key_BracketLeft, [&] { return candidate() == QString("Gamma"); }));
    QCOMPARE(candidate(), QString("Gamma"));

    // Unrelated keys are swallowed while the popup is open.
    QVERIFY(press(Qt::Key_B, [&] { return view.screenName() == QString("home"); }));
    QCOMPARE(view.window->property("screen").toString(), QString("home"));
    QVERIFY(press(Qt::Key_S, [&] { return !view.window->property("statsVisible").toBool(); }));
    QVERIFY(!view.window->property("statsVisible").toBool());
    QVERIFY(press(Qt::Key_Question, [&] { return !view.window->property("helpVisible").toBool(); }));
    QVERIFY(!view.window->property("helpVisible").toBool());
    QCOMPARE(candidate(), QString("Gamma"));
    QVERIFY(isOpen());

    // Escape discards the Candidate deck.
    QVERIFY(press(Qt::Key_Escape, [&] { return !isOpen(); }));
    QVERIFY(!isOpen());
    QCOMPARE(backend.currentDeck(), QString("Alpha"));
    QCOMPARE(candidate(), QString("Alpha"));

    // Enter commits the Candidate deck; committing Current only closes.
    QVERIFY(press(Qt::Key_BracketLeft, [&] { return isOpen() && candidate() == QString("Alpha"); }));
    QCOMPARE(candidate(), QString("Alpha"));
    QVERIFY(press(Qt::Key_BracketLeft, [&] { return candidate() == QString("Gamma"); }));
    QCOMPARE(candidate(), QString("Gamma"));
    QVERIFY(press(Qt::Key_Enter, [&] { return !isOpen() && backend.currentDeck() == QString("Gamma"); }));
    QVERIFY(!isOpen());
    QCOMPARE(backend.currentDeck(), QString("Gamma"));
    QVERIFY(press(Qt::Key_BracketRight, [&] { return isOpen() && candidate() == QString("Gamma"); }));
    QCOMPARE(candidate(), QString("Gamma"));
    QVERIFY(press(Qt::Key_Return, [&] { return !isOpen() && backend.currentDeck() == QString("Gamma"); }));
    QVERIFY(!isOpen());
    QCOMPARE(backend.currentDeck(), QString("Gamma"));

    // Brackets stay scoped to Home and never open when a dialog owns keys.
    QVERIFY(QMetaObject::invokeMethod(view.window, "openLibrary"));
    QVERIFY(waitForScreen(view, QStringLiteral("library")));
    QVERIFY(press(Qt::Key_BracketRight, [&] { return !isOpen(); }));
    QVERIFY(!isOpen());
    QCOMPARE(backend.currentDeck(), QString("Gamma"));
    QVERIFY(QMetaObject::invokeMethod(view.window, "openSettings"));
    QVERIFY(waitForScreen(view, QStringLiteral("settings")));
    QVERIFY(press(Qt::Key_BracketLeft, [&] { return !isOpen(); }));
    QVERIFY(!isOpen());
    QCOMPARE(backend.currentDeck(), QString("Gamma"));

    QVERIFY(QMetaObject::invokeMethod(view.window, "goHome"));
    QVERIFY(waitForScreen(view, QStringLiteral("home")));
    window->setProperty("helpVisible", true);
    QVERIFY(press(Qt::Key_BracketRight, [&] { return !isOpen(); }));
    QVERIFY(!isOpen());
    window->setProperty("helpVisible", false);

    // The Library shortcut is unchanged.
    QVERIFY(QMetaObject::invokeMethod(view.window, "goHome"));
    QVERIFY(waitForScreen(view, QStringLiteral("home")));
    QVERIFY(press(Qt::Key_B, [&] { return view.screenName() == QString("library"); }));
    QCOMPARE(view.window->property("screen").toString(), QString("library"));
}

void TestBackend::qmlDeckPickerClickCommitsAndLongNamesElideViaVisibleRow() {
    QTemporaryDir dir;
    Backend backend(dir.path(), dir.filePath("state.db"));
    QString error;
    QVERIFY(backend.initialize(&error));
    prepareSelectorDecks(backend, &error);
    const QString longName = QStringLiteral("Molecular Biology — Lecture 12 (Cell Signalling and membrane transport)");
    QVERIFY(backend.createDeck(longName, &error));
    QVERIFY(backend.createCard(longName, "long one", "L1", "basic", {}, &error));
    for (const QString &name : {QStringLiteral("Delta"), QStringLiteral("Epsilon"), QStringLiteral("Zeta")})
        QVERIFY(backend.createDeck(name, &error));
    backend.selectDeck(QStringLiteral("Alpha"));

    MainWindowHarness view(backend);
    QVERIFY(view.window);
    auto *window = qobject_cast<QQuickWindow *>(view.window);
    QVERIFY(window);
    QVERIFY(QTest::qWaitForWindowExposed(window));
    // At the minimum window size the 65% cap forces long names to elide.
    window->resize(window->minimumWidth(), window->minimumHeight());
    QQuickItem *picker = view.item(QStringLiteral("homeDeckSelector"));
    QVERIFY(picker);
    QVERIFY(QMetaObject::invokeMethod(picker, "openAtCurrent"));
    QVERIFY(waitForPopupVisible(view, QStringLiteral("homeDeckPopup")));

    QQuickItem *list = pickerItem(view, QStringLiteral("homeDeckPopupList"));
    QVERIFY(list);
    QVERIFY(list->property("contentHeight").toReal() > list->property("height").toReal());

    scrollPopupListTo(list, QStringLiteral("Beta"));
    QQuickItem *betaRow = popupRowInViewport(view, list, QStringLiteral("homeDeckPopup"), QStringLiteral("Beta"));
    QVERIFY(betaRow);
    QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, centerInWindow(window, betaRow));
    QVERIFY(QTest::qWaitFor(
        [&]() { return backend.currentDeck() == QString("Beta") && !picker->property("open").toBool(); }, 1000));
    QCOMPARE(backend.currentDeck(), QString("Beta"));
    QVERIFY(!picker->property("open").toBool());

    QVERIFY(QMetaObject::invokeMethod(picker, "openAtCurrent"));
    QVERIFY(waitForPopupVisible(view, QStringLiteral("homeDeckPopup")));
    scrollPopupListTo(list, longName);
    QQuickItem *longRow = popupRowInViewport(view, list, QStringLiteral("homeDeckPopup"), longName);
    QVERIFY(longRow);
    QQuickItem *name = selectorNameLabel(longRow, longName);
    QVERIFY(name);
    QVERIFY2(name->property("truncated").toBool(), qPrintable(name->property("text").toString()));
    QCOMPARE(name->property("text").toString(), longName);

    // A click outside discards a moved Candidate and never switches decks.
    QVERIFY(QMetaObject::invokeMethod(picker, "moveCandidate", Q_ARG(QVariant, 1)));
    QVERIFY(selectorCandidate(view, QStringLiteral("homeDeckPopup")) != backend.currentDeck());
    QCOMPARE(backend.currentDeck(), QString("Beta"));
    QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, QPoint(5, 5));
    QVERIFY(waitForPickerOpen(view, QStringLiteral("homeDeckSelector"), false));
    QVERIFY(!picker->property("open").toBool());
    QVERIFY(QMetaObject::invokeMethod(picker, "openAtCurrent"));
    QVERIFY(waitForPopupVisible(view, QStringLiteral("homeDeckPopup")));
    QCOMPARE(selectorCandidate(view, QStringLiteral("homeDeckPopup")), QString("Beta"));
    QCOMPARE(backend.currentDeck(), QString("Beta"));
}

void TestBackend::qmlLeavingScreenCancelsDeckPickerLikeEscape() {
    QTemporaryDir dir;
    Backend backend(dir.path(), dir.filePath("state.db"));
    QString error;
    QVERIFY(backend.initialize(&error));
    prepareSelectorDecks(backend, &error);
    QCOMPARE(backend.currentDeck(), QStringLiteral("Alpha"));

    MainWindowHarness view(backend);
    QVERIFY(view.window);
    auto *window = qobject_cast<QQuickWindow *>(view.window);
    QVERIFY(window);
    QVERIFY(QTest::qWaitForWindowExposed(window));

    const auto toHome = [&] { return QMetaObject::invokeMethod(view.window, "goHome"); };
    const auto toStudy = [&] {
        return QMetaObject::invokeMethod(view.window, "startStudy", Q_ARG(QVariant, QStringLiteral("review")));
    };
    const auto navigate = [&](const QString &method) {
        if (method == QStringLiteral("startStudy"))
            return QMetaObject::invokeMethod(view.window, "startStudy", Q_ARG(QVariant, QStringLiteral("review")));
        return QMetaObject::invokeMethod(view.window, method.toLatin1().constData());
    };

    const auto assertCancelMatchesEscape = [&](const QString &trigger, const QString &popup, const auto &enterScreen,
                                               const QString &method) {
        QVERIFY(enterScreen());
        QVERIFY(waitForPickerOpen(view, trigger, false));
        QQuickItem *selector = pickerItem(view, trigger);
        QVERIFY(selector);
        QVERIFY(!selector->property("open").toBool());

        const auto openWithCandidate = [&] {
            QVERIFY(QMetaObject::invokeMethod(selector, "openAtCurrent"));
            QVERIFY(QMetaObject::invokeMethod(selector, "moveCandidate", Q_ARG(QVariant, 1)));
            QVERIFY(QTest::qWaitFor(
                [&]() {
                    return selector->property("open").toBool() &&
                           selector->property("candidateName").toString() == QStringLiteral("Beta");
                },
                1000));
            QVERIFY(selector->property("open").toBool());
            QCOMPARE(selector->property("candidateName").toString(), QStringLiteral("Beta"));
        };

        openWithCandidate();
        QTest::keyClick(window, Qt::Key_Escape);
        QVERIFY(waitForPickerOpen(view, trigger, false));
        const QVariantMap afterEscape = deckSelectorCancelState(view, trigger, popup, backend);

        openWithCandidate();
        QVERIFY(navigate(method));
        QVERIFY(waitForPickerOpen(view, trigger, false));
        const QVariantMap afterNavigation = deckSelectorCancelState(view, trigger, popup, backend);

        QCOMPARE(afterNavigation, afterEscape);
        QVERIFY(!selector->property("open").toBool());
        QObject *popupObject = pickerObject(view, popup);
        QVERIFY(popupObject);
        QVERIFY(!popupObject->property("opened").toBool());
        QCOMPARE(selector->property("candidateName").toString(), QStringLiteral("Alpha"));
        QCOMPARE(selectorCandidate(view, popup), QStringLiteral("Alpha"));
        QCOMPARE(backend.currentDeck(), QStringLiteral("Alpha"));
    };

    // Home and Study share the cancel path; every way off either screen must
    // reach it and leave the same state as the Escape key.
    for (const QString &method : {QStringLiteral("startStudy"), QStringLiteral("goHome"), QStringLiteral("openLibrary"),
                                  QStringLiteral("openSettings")}) {
        assertCancelMatchesEscape(QStringLiteral("homeDeckSelector"), QStringLiteral("homeDeckPopup"), toHome, method);
        assertCancelMatchesEscape(QStringLiteral("studyDeckSelector"), QStringLiteral("studyDeckPopup"), toStudy,
                                  method);
    }
}

void TestBackend::qmlHelpOverlayNamesDeckSelector() {
    QTemporaryDir dir;
    Backend backend(dir.path(), dir.filePath("state.db"));
    QString error;
    QVERIFY(backend.initialize(&error));
    QVERIFY(backend.createDeck("Alpha", &error));
    backend.selectDeck("Alpha");

    MainWindowHarness view(backend);
    QVERIFY(view.window);

    QQuickItem *row = view.visualItem(QStringLiteral("helpDeckSelectorRow"));
    QVERIFY(row);
    QVERIFY(!row->isVisible());

    view.window->setProperty("helpVisible", true);
    QVERIFY(QTest::qWaitFor([&]() { return row->isVisible(); }, 1000));
    QVERIFY(row->isVisible());

    QQuickItem *line = view.visualItem(QStringLiteral("helpDeckSelectorRowText"));
    QVERIFY(line);
    const QString text = line->property("text").toString();
    QVERIFY2(text.contains(QStringLiteral("Deck selector")), qPrintable(text));
    QVERIFY2(text.contains(QStringLiteral("Home")), qPrintable(text));
    QVERIFY2(text.contains(QStringLiteral("Study header")), qPrintable(text));

    const QStringList steps{QStringLiteral("open"),  QStringLiteral("move"),   QStringLiteral("candidate deck"),
                            QStringLiteral("enter"), QStringLiteral("commit"), QStringLiteral("esc"),
                            QStringLiteral("cancel")};
    const QString lower = text.toLower();
    for (const QString &step : steps) {
        QVERIFY2(lower.contains(step), qPrintable(QStringLiteral("missing '%1' in: %2").arg(step, text)));
    }

    QQuickItem *keysRow = view.visualItem(QStringLiteral("helpDeckSelectorKeysRow"));
    QVERIFY(keysRow);
    QVERIFY(keysRow->isVisible());
    QQuickItem *keysLine = view.visualItem(QStringLiteral("helpDeckSelectorKeysRowText"));
    QVERIFY(keysLine);
    const QString keysText = keysLine->property("text").toString();
    const QString keysLower = keysText.toLower();
    for (const QString &step : steps) {
        QVERIFY2(keysLower.contains(step), qPrintable(QStringLiteral("missing '%1' in: %2").arg(step, keysText)));
    }
}

void TestBackend::qmlStudySelectorSwitchesDeckFreshViaVisibleRow() {
    StudyViewFixture fixture;
    QVERIFY(fixture.initialize());
    // Cram shuffles, so either Alpha card can be the one presented after the
    // first Rating. Both answers are long: the scroll assertion below needs the
    // viewport to overflow whichever card comes up.
    QVERIFY(fixture.backend.createDeck("Alpha", &fixture.error));
    QVERIFY(fixture.backend.createCard("Alpha", "Alpha question", manyCardLines(40), "basic", {}, &fixture.error));
    QVERIFY(fixture.backend.createCard("Alpha", "Alpha second", manyCardLines(40), "basic", {}, &fixture.error));
    QVERIFY(fixture.backend.createDeck("Beta", &fixture.error));
    QVERIFY(fixture.backend.createCard("Beta", "Beta question", "B", "basic", {}, &fixture.error));
    QVERIFY(fixture.backend.createCard("Beta", "Beta second", "B2", "basic", {}, &fixture.error));
    fixture.selectDeck("Alpha");
    QVERIFY(waitForDeckPresent(fixture.backend, "Alpha"));
    QVERIFY(waitForDeckPresent(fixture.backend, "Beta"));

    QVERIFY(fixture.loadWindow());
    auto *window = fixture.window();
    QVERIFY(window);
    QVERIFY(fixture.enterStudy(QStringLiteral("cram")));
    auto *selector = fixture.item(QStringLiteral("studyDeckSelector"));
    QVERIFY(selector);
    const QString selectorClass = QString::fromLatin1(selector->metaObject()->className());
    QVERIFY2(!selectorClass.contains("ComboBox"), qPrintable(selectorClass));
    QVERIFY(!selector->property("open").toBool());
    QCOMPARE(fixture.backend.currentDeck(), QString("Alpha"));
    auto *summary = fixture.item(QStringLiteral("studyDeckLabel"));
    QVERIFY(summary);
    QVERIFY2(summary->property("text").toString().contains("Alpha"), qPrintable(summary->property("text").toString()));

    QTest::keyClick(window, Qt::Key_Space);
    QVERIFY(QTest::qWaitFor([&]() { return fixture.backend.showingAnswer(); }, 1000));
    QTest::keyClick(window, Qt::Key_2);
    QVERIFY(QTest::qWaitFor([&]() { return fixture.backend.reviewed() == 1; }, 1000));
    QCOMPARE(fixture.backend.reviewed(), 1);
    QCOMPARE(fixture.backend.property("boxDistribution").toList(), QVariantList({1, 1, 0, 0, 0}));

    // Reveal the long answer so a stray scroll key would move the viewport.
    QTest::keyClick(window, Qt::Key_Space);
    QVERIFY(QTest::qWaitFor([&]() { return fixture.backend.showingAnswer(); }, 1000));
    QVERIFY(fixture.backend.showingAnswer());
    auto *scroll = fixture.item(QStringLiteral("flashcardViewport"));
    QVERIFY(scroll);
    auto *flickable = scroll->property("contentItem").value<QQuickItem *>();
    QVERIFY(flickable);
    QVERIFY(waitForStudyOverflow(flickable));
    flickable->setProperty("contentY", 48.0);
    QVERIFY(QTest::qWaitFor([&]() { return qAbs(flickable->property("contentY").toReal() - 48.0) < 1.0; }, 1000));
    // The viewport may settle slightly away from 48 (content height and font
    // metrics differ across Qt builds); the invariant is that the inert keys
    // below do not move it at all.
    const qreal contentYBeforeKeys = flickable->property("contentY").toReal();

    // Brackets open the shared picker; opening never switches decks.
    QTest::keyClick(window, Qt::Key_BracketRight);
    QVERIFY(waitForPickerOpen(*fixture.view, QStringLiteral("studyDeckSelector"), true));
    QVERIFY(selector->property("open").toBool());
    QCOMPARE(selectorCandidate(*fixture.view, QStringLiteral("studyDeckPopup")), QString("Alpha"));
    QCOMPARE(fixture.backend.currentDeck(), QString("Alpha"));

    // Every other Study key is inert while the picker owns the keyboard.
    for (Qt::Key key : {Qt::Key_J, Qt::Key_K, Qt::Key_Down, Qt::Key_Up, Qt::Key_Space, Qt::Key_1, Qt::Key_2, Qt::Key_A,
                        Qt::Key_G, Qt::Key_S, Qt::Key_B, Qt::Key_R, Qt::Key_C, Qt::Key_Question}) {
        QTest::keyClick(window, key);
        QVERIFY(waitForPickerOpen(*fixture.view, QStringLiteral("studyDeckSelector"), true));
    }
    QVERIFY(selector->property("open").toBool());
    QCOMPARE(selectorCandidate(*fixture.view, QStringLiteral("studyDeckPopup")), QString("Alpha"));
    QCOMPARE(fixture.backend.currentDeck(), QString("Alpha"));
    QCOMPARE(fixture.backend.reviewed(), 1);
    QCOMPARE(fixture.backend.property("boxDistribution").toList(), QVariantList({1, 1, 0, 0, 0}));
    QVERIFY(fixture.backend.showingAnswer());
    const qreal contentYAfterKeys = flickable->property("contentY").toReal();
    QVERIFY2(qAbs(contentYAfterKeys - contentYBeforeKeys) < 0.5,
             qPrintable(QStringLiteral("contentY moved from %1 to %2").arg(contentYBeforeKeys).arg(contentYAfterKeys)));
    QCOMPARE(fixture.screenName(), QStringLiteral("study"));
    QVERIFY(!fixture.view->window->property("statsVisible").toBool());
    QVERIFY(!fixture.view->window->property("helpVisible").toBool());

    // Moving the Candidate highlights a row without changing the Study session.
    QTest::keyClick(window, Qt::Key_BracketRight);
    QVERIFY(QTest::qWaitFor(
        [&]() { return selectorCandidate(*fixture.view, QStringLiteral("studyDeckPopup")) == QString("Beta"); }, 1000));
    QCOMPARE(selectorCandidate(*fixture.view, QStringLiteral("studyDeckPopup")), QString("Beta"));
    QCOMPARE(fixture.backend.currentDeck(), QString("Alpha"));
    QCOMPARE(fixture.backend.reviewed(), 1);

    // Escape discards the Candidate and leaves the Study session untouched.
    QTest::keyClick(window, Qt::Key_Escape);
    QVERIFY(waitForPickerOpen(*fixture.view, QStringLiteral("studyDeckSelector"), false));
    QVERIFY(!selector->property("open").toBool());
    QCOMPARE(selectorCandidate(*fixture.view, QStringLiteral("studyDeckPopup")), QString("Alpha"));
    QCOMPARE(fixture.backend.currentDeck(), QString("Alpha"));
    QCOMPARE(fixture.backend.reviewed(), 1);

    // Rate Again so the Study session is dirty, then commit a different deck.
    QTest::keyClick(window, Qt::Key_1);
    QVERIFY(QTest::qWaitFor([&]() { return fixture.backend.reviewed() == 2; }, 1000));
    QCOMPARE(fixture.backend.reviewed(), 2);
    QTest::keyClick(window, Qt::Key_BracketRight);
    QVERIFY(waitForPickerOpen(*fixture.view, QStringLiteral("studyDeckSelector"), true));
    QTest::keyClick(window, Qt::Key_BracketRight);
    QVERIFY(QTest::qWaitFor(
        [&]() { return selectorCandidate(*fixture.view, QStringLiteral("studyDeckPopup")) == QString("Beta"); }, 1000));
    QCOMPARE(selectorCandidate(*fixture.view, QStringLiteral("studyDeckPopup")), QString("Beta"));
    QTest::keyClick(window, Qt::Key_Return);
    QVERIFY(QTest::qWaitFor(
        [&]() { return !selector->property("open").toBool() && fixture.backend.currentDeck() == QString("Beta"); },
        1000));
    QVERIFY(!selector->property("open").toBool());
    QCOMPARE(fixture.backend.currentDeck(), QString("Beta"));
    QCOMPARE(fixture.backend.mode(), QString("cram"));
    QVERIFY2(fixture.backend.question().contains("Beta"), qPrintable(fixture.backend.question()));
    QCOMPARE(fixture.backend.reviewed(), 0);
    QCOMPARE(fixture.backend.currentLeitnerBox(), 1);
    QCOMPARE(fixture.backend.property("boxDistribution").toList(), QVariantList({2, 0, 0, 0, 0}));

    const auto names = [](const QVariantList &entries) {
        QStringList result;
        for (const QVariant &entry : entries)
            result << entry.toMap().value(QStringLiteral("name")).toString();
        return result;
    };
    QCOMPARE(names(fixture.backend.deckSelector()).first(), QString("Beta"));

    // Enter on the Current deck closes without a recency write or a rebuild.
    QTest::keyClick(window, Qt::Key_Space);
    QVERIFY(QTest::qWaitFor([&]() { return fixture.backend.showingAnswer(); }, 1000));
    QTest::keyClick(window, Qt::Key_2);
    QVERIFY(QTest::qWaitFor([&]() { return fixture.backend.reviewed() == 1; }, 1000));
    QCOMPARE(fixture.backend.reviewed(), 1);
    const QStringList order = names(fixture.backend.deckSelector());
    QTest::keyClick(window, Qt::Key_BracketRight);
    QVERIFY(QTest::qWaitFor(
        [&]() {
            return selector->property("open").toBool() &&
                   selectorCandidate(*fixture.view, QStringLiteral("studyDeckPopup")) == QString("Beta");
        },
        1000));
    QCOMPARE(selectorCandidate(*fixture.view, QStringLiteral("studyDeckPopup")), QString("Beta"));
    QTest::keyClick(window, Qt::Key_Return);
    QVERIFY(waitForPickerOpen(*fixture.view, QStringLiteral("studyDeckSelector"), false));
    QVERIFY(!selector->property("open").toBool());
    QCOMPARE(names(fixture.backend.deckSelector()), order);
    QCOMPARE(fixture.backend.reviewed(), 1);
    QCOMPARE(fixture.backend.mode(), QString("cram"));

    // A long deck name grows the popup up to 65% of the window, then elides.
    const int reviewedBeforeLong = fixture.backend.reviewed();
    const QString longName =
        QStringLiteral("Molecular Biology — Lecture 12 (Cell Signalling and membrane transport, with extended notes)");
    QVERIFY(fixture.backend.createDeck(longName, &fixture.error));
    QVERIFY(fixture.backend.createCard(longName, "Long question", "L", "basic", {}, &fixture.error));
    QVERIFY(waitForDeckPresent(fixture.backend, longName));
    QTest::keyClick(window, Qt::Key_BracketRight);
    QVERIFY(waitForPopupVisible(*fixture.view, QStringLiteral("studyDeckPopup")));
    QObject *popup = window->findChild<QObject *>(QStringLiteral("studyDeckPopup"));
    QVERIFY(popup);
    QVERIFY(popup->property("visible").toBool());
    const qreal popupWidth = popup->property("width").toReal();
    const qreal cap = window->width() * 0.65;
    QVERIFY2(popupWidth > 260.0, qPrintable(QString::number(popupWidth)));
    QVERIFY2(popupWidth <= cap + 1.0, qPrintable(QString::number(popupWidth)));
    auto *list = pickerItem(*fixture.view, QStringLiteral("studyDeckPopupList"));
    QVERIFY(list);
    QCOMPARE(list->property("width").toReal(), popupWidth - 16.0);
    scrollPopupListTo(list, longName);
    QQuickItem *longRow = selectorRow(*fixture.view, QStringLiteral("studyDeckPopup"), longName);
    QVERIFY(longRow);
    auto *name = selectorNameLabel(longRow, longName);
    QVERIFY(name);
    QVERIFY(name->property("truncated").toBool());
    QCOMPARE(name->property("text").toString(), longName);

    // The capped popup stays inside the window and overlaps the flashcard,
    // as in the approved Study prototype.
    const QRectF popupRect(popup->property("x").toReal(), popup->property("y").toReal(), popupWidth,
                           popup->property("height").toReal());
    const QRectF scrollRect = scroll->mapRectToScene(scroll->boundingRect());
    QVERIFY(popupRect.intersects(scrollRect));
    QVERIFY(QRectF(0, 0, window->width(), window->height()).contains(popupRect));

    // Click-outside discards a moved Candidate as it does on Home.
    QTest::keyClick(window, Qt::Key_BracketRight);
    QVERIFY(QTest::qWaitFor(
        [&]() {
            return selectorCandidate(*fixture.view, QStringLiteral("studyDeckPopup")) != fixture.backend.currentDeck();
        },
        1000));
    QVERIFY(selectorCandidate(*fixture.view, QStringLiteral("studyDeckPopup")) != fixture.backend.currentDeck());
    QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, QPoint(5, 5));
    QVERIFY(waitForPickerOpen(*fixture.view, QStringLiteral("studyDeckSelector"), false));
    QVERIFY(!selector->property("open").toBool());
    QTest::keyClick(window, Qt::Key_BracketRight);
    QVERIFY(QTest::qWaitFor(
        [&]() { return selectorCandidate(*fixture.view, QStringLiteral("studyDeckPopup")) == longName; }, 1000));
    QCOMPARE(selectorCandidate(*fixture.view, QStringLiteral("studyDeckPopup")), longName);
    QCOMPARE(fixture.backend.currentDeck(), longName);
    QCOMPARE(fixture.backend.reviewed(), reviewedBeforeLong);
}

void TestBackend::qmlStudyFlashcardViewportClipsAndSizes() {
    StudyViewFixture fixture;
    QVERIFY(fixture.initialize());
    QVERIFY(fixture.createDeck());
    QVERIFY(fixture.createCard("Short question", manyCardLines(40)));
    fixture.selectDeck();
    fixture.prepareMode(QStringLiteral("cram"));

    QVERIFY(fixture.loadWindow());
    auto *window = fixture.window();
    QVERIFY(window);
    QVERIFY(fixture.enterStudy(QStringLiteral("cram")));
    QCOMPARE(fixture.screenName(), QStringLiteral("study"));

    auto *scroll = fixture.item(QStringLiteral("flashcardViewport"));
    auto *verticalBar = fixture.item(QStringLiteral("studyVerticalScrollBar"));
    auto *horizontalBar = fixture.item(QStringLiteral("studyHorizontalScrollBar"));
    auto *question = fixture.item(QStringLiteral("studyQuestionLabel"));
    auto *answer = fixture.item(QStringLiteral("studyAnswerLabel"));
    QVERIFY(scroll && verticalBar && horizontalBar && question && answer);
    QVERIFY(scroll->findChild<QQuickItem *>(QStringLiteral("studyQuestionLabel")));
    QVERIFY(scroll->findChild<QQuickItem *>(QStringLiteral("studyAnswerLabel")));
    QVERIFY(scroll->property("clip").toBool());
    QCOMPARE(horizontalBar->property("policy").toInt(), static_cast<int>(Qt::ScrollBarAlwaysOff));

    auto *flickable = scroll->property("contentItem").value<QQuickItem *>();
    QVERIFY(flickable);
    QVERIFY(flickable->property("contentHeight").toReal() <= flickable->height() + 1.0);
    QVERIFY(verticalBar->property("size").toDouble() >= 0.99);

    auto visualRect = [](QQuickItem *item) { return item->mapRectToScene(item->boundingRect()); };
    const QStringList fixedNames{"studyDeckLabel",   "studyModeLabel",  "studyShowAnswer", "studyHint",
                                 "studyAgainButton", "studyGoodButton", "reviewGoodLabel"};
    QList<QQuickItem *> fixed;
    for (const QString &name : fixedNames) {
        QQuickItem *item = fixture.item(name);
        QVERIFY2(item, qPrintable(name + QStringLiteral(" is missing")));
        QVERIFY2(!scroll->isAncestorOf(item), qPrintable(name + QStringLiteral(" is inside the viewport")));
        fixed << item;
    }
    QList<QRectF> places;
    for (QQuickItem *item : fixed)
        places << visualRect(item);

    QVERIFY(fixture.revealAndResetFlashcardViewport());
    QVERIFY(waitForShowingAnswer(fixture, true));
    QVERIFY(fixture.backend.showingAnswer());
    QVERIFY(QTest::qWaitFor(
        [&]() { return flickable->property("contentHeight").toReal() - flickable->height() > 50.0; }, 1000));

    const qreal maxContentY = qMax<qreal>(0.0, flickable->property("contentHeight").toReal() - flickable->height());
    QVERIFY2(maxContentY > 50.0, "long card content should overflow the viewport");
    QVERIFY(verticalBar->property("size").toDouble() < 0.99);
    flickable->setProperty("contentY", maxContentY / 2);
    QVERIFY(waitForContentY(flickable, maxContentY / 2));

    for (int i = 0; i < fixed.size(); ++i)
        QCOMPARE(visualRect(fixed.at(i)), places.at(i));

    const qreal shortViewportHeight = scroll->height();
    const qreal heldPosition = flickable->property("contentY").toReal();
    window->resize(1200, 900);
    QVERIFY(QTest::qWaitFor([&]() { return scroll->height() > shortViewportHeight + 100.0; }, 1000));
    QVERIFY2(scroll->height() > shortViewportHeight + 100.0, "viewport did not grow with the window");
    const qreal grownMax = qMax<qreal>(0.0, flickable->property("contentHeight").toReal() - flickable->height());
    QVERIFY(qAbs(flickable->property("contentY").toReal() - qMin(heldPosition, grownMax)) < 1.0);
}

void TestBackend::qmlStudyScrollFirstKeysAndRevealFallbacks() {
    StudyViewFixture fixture;
    QVERIFY(fixture.initialize());
    QVERIFY(fixture.createDeck());
    QVERIFY(fixture.createCard("Long card", manyCardLines(40)));
    fixture.selectDeck();
    fixture.prepareMode(QStringLiteral("cram"));

    QVERIFY(fixture.loadWindow());
    auto *window = fixture.window();
    QVERIFY(window);
    QVERIFY(fixture.enterStudy(QStringLiteral("cram")));

    auto *scroll = fixture.item(QStringLiteral("flashcardViewport"));
    QVERIFY(scroll);
    auto *flickable = scroll->property("contentItem").value<QQuickItem *>();
    QVERIFY(flickable);
    auto position = [&] { return flickable->property("contentY").toReal(); };
    auto maxPosition = [&] {
        return qMax<qreal>(0.0, flickable->property("contentHeight").toReal() - flickable->height());
    };
    auto press = [&](Qt::Key key, const auto &ready) {
        QTest::keyClick(window, key);
        return QTest::qWaitFor(ready, 1000);
    };

    QVERIFY(!fixture.backend.showingAnswer());
    // The short question cannot scroll, so Down reveals the long answer.
    QVERIFY(press(Qt::Key_Down, [&] { return fixture.backend.showingAnswer() && maxPosition() > 50.0; }));
    QVERIFY(fixture.backend.showingAnswer());
    QVERIFY2(maxPosition() > 50.0, "the long answer should scroll");

    QVERIFY(press(Qt::Key_Down, [&] { return fixture.backend.showingAnswer() && position() > 0.0; }));
    QVERIFY(fixture.backend.showingAnswer());
    QVERIFY(position() > 0.0);
    // One keyboard scroll is a short reading step, not a half-screen jump.
    QVERIFY2(position() < 40.0, qPrintable(QString::number(position())));
    const qreal afterDown = position();
    QVERIFY(press(Qt::Key_Up, [&] { return fixture.backend.showingAnswer() && position() < afterDown; }));
    QVERIFY(fixture.backend.showingAnswer());
    QVERIFY(position() < afterDown);

    QVERIFY(press(Qt::Key_J, [&] { return fixture.backend.showingAnswer() && position() > 0.0; }));
    QVERIFY(fixture.backend.showingAnswer());
    QVERIFY(position() > 0.0);
    const qreal afterJ = position();
    QVERIFY(press(Qt::Key_K, [&] { return fixture.backend.showingAnswer() && position() < afterJ; }));
    QVERIFY(fixture.backend.showingAnswer());
    QVERIFY(position() < afterJ);

    flickable->setProperty("contentY", 0.0);
    QVERIFY(waitForContentY(flickable, 0.0));
    QVERIFY(press(Qt::Key_K, [&] { return fixture.backend.showingAnswer() && position() == qreal(0); }));
    QVERIFY(fixture.backend.showingAnswer());
    QCOMPARE(position(), qreal(0));
    flickable->setProperty("contentY", maxPosition());
    QVERIFY(waitForContentY(flickable, maxPosition()));
    QVERIFY(press(Qt::Key_J, [&] { return fixture.backend.showingAnswer() && position() == maxPosition(); }));
    QVERIFY(fixture.backend.showingAnswer());
    QCOMPARE(position(), maxPosition());
    QVERIFY(press(Qt::Key_Down, [&] { return !fixture.backend.showingAnswer(); }));
    QVERIFY(!fixture.backend.showingAnswer());
    QVERIFY(press(Qt::Key_Up, [&] { return fixture.backend.showingAnswer(); }));
    QVERIFY(fixture.backend.showingAnswer());

    flickable->setProperty("contentY", 0.0);
    QVERIFY(waitForContentY(flickable, 0.0));
    QVERIFY(press(Qt::Key_Space, [&] { return !fixture.backend.showingAnswer(); }));
    QVERIFY(!fixture.backend.showingAnswer());
    QVERIFY(press(Qt::Key_Return, [&] { return fixture.backend.showingAnswer(); }));
    QVERIFY(fixture.backend.showingAnswer());
    QVERIFY(press(Qt::Key_Enter, [&] { return !fixture.backend.showingAnswer() && position() == qreal(0); }));
    QVERIFY(!fixture.backend.showingAnswer());
    QCOMPARE(position(), qreal(0));
}

void TestBackend::qmlStudyJKScrollOnlyWithoutOverflow() {
    StudyViewFixture fixture;
    QVERIFY(fixture.initialize());
    QVERIFY(fixture.createDeck());
    QVERIFY(fixture.createCard("Short question", "Short answer"));
    fixture.selectDeck();
    fixture.prepareMode(QStringLiteral("cram"));

    QVERIFY(fixture.loadWindow());
    auto *window = fixture.window();
    QVERIFY(window);
    QVERIFY(fixture.enterStudy(QStringLiteral("cram")));

    auto *scroll = fixture.item(QStringLiteral("flashcardViewport"));
    auto *verticalBar = fixture.item(QStringLiteral("studyVerticalScrollBar"));
    auto *topFade = fixture.item(QStringLiteral("studyTopFade"));
    auto *bottomFade = fixture.item(QStringLiteral("studyBottomFade"));
    auto *endHint = fixture.item(QStringLiteral("studyEndOfScrollHint"));
    QVERIFY(scroll && verticalBar && topFade && bottomFade && endHint);
    auto *flickable = scroll->property("contentItem").value<QQuickItem *>();
    QVERIFY(flickable);
    QVERIFY(flickable->property("contentHeight").toReal() <= flickable->height() + 1.0);

    auto noCues = [&] {
        QVERIFY(QTest::qWaitFor(
            [&] {
                return verticalBar->property("size").toDouble() >= 0.99 && !verticalBar->isVisible() &&
                       !topFade->property("visible").toBool() && !bottomFade->property("visible").toBool() &&
                       !endHint->property("visible").toBool();
            },
            1000));
        QVERIFY(verticalBar->property("size").toDouble() >= 0.99);
        QVERIFY(!verticalBar->isVisible());
        QVERIFY(!topFade->property("visible").toBool());
        QVERIFY(!bottomFade->property("visible").toBool());
        QVERIFY(!endHint->property("visible").toBool());
    };
    noCues();

    auto press = [&](Qt::Key key, const auto &ready) {
        QTest::keyClick(window, key);
        return QTest::qWaitFor(ready, 1000);
    };
    const auto noOverflow = [&] {
        return QTest::qWaitFor(
            [&] { return !fixture.backend.showingAnswer() && flickable->property("contentY").toReal() == qreal(0); },
            1000);
    };
    QVERIFY(press(Qt::Key_J, [&] { return !fixture.backend.showingAnswer(); }));
    QVERIFY(noOverflow());
    QVERIFY(!fixture.backend.showingAnswer());
    QVERIFY(press(Qt::Key_K, [&] { return !fixture.backend.showingAnswer(); }));
    QVERIFY(noOverflow());
    QVERIFY(!fixture.backend.showingAnswer());
    QCOMPARE(flickable->property("contentY").toReal(), qreal(0));

    QVERIFY(press(Qt::Key_Space, [&] { return fixture.backend.showingAnswer(); }));
    QVERIFY(fixture.backend.showingAnswer());
    noCues();

    const auto stillAtTop = [&] {
        return QTest::qWaitFor(
            [&] { return fixture.backend.showingAnswer() && flickable->property("contentY").toReal() == qreal(0); },
            1000);
    };
    QVERIFY(press(Qt::Key_J, [&] { return fixture.backend.showingAnswer(); }));
    QVERIFY(stillAtTop());
    QVERIFY(press(Qt::Key_K, [&] { return fixture.backend.showingAnswer(); }));
    QVERIFY(stillAtTop());
    QVERIFY(fixture.backend.showingAnswer());
    QCOMPARE(flickable->property("contentY").toReal(), qreal(0));
}

void TestBackend::qmlStudyScrollCuesFollowPosition() {
    StudyViewFixture fixture;
    QVERIFY(fixture.initialize());
    QVERIFY(fixture.createDeck());
    QVERIFY(fixture.createCard(manyCardLines(30), manyCardLines(40)));
    fixture.selectDeck();
    fixture.prepareMode(QStringLiteral("cram"));

    QVERIFY(fixture.loadWindow());
    auto *window = fixture.window();
    QVERIFY(window);
    QVERIFY(fixture.enterStudy(QStringLiteral("cram")));

    auto *scroll = fixture.item(QStringLiteral("flashcardViewport"));
    auto *verticalBar = fixture.item(QStringLiteral("studyVerticalScrollBar"));
    auto *horizontalBar = fixture.item(QStringLiteral("studyHorizontalScrollBar"));
    auto *topFade = fixture.item(QStringLiteral("studyTopFade"));
    auto *bottomFade = fixture.item(QStringLiteral("studyBottomFade"));
    auto *endHint = fixture.item(QStringLiteral("studyEndOfScrollHint"));
    QVERIFY(scroll && verticalBar && horizontalBar && topFade && bottomFade && endHint);
    QCOMPARE(verticalBar->property("policy").toInt(), static_cast<int>(Qt::ScrollBarAlwaysOn));
    QCOMPARE(horizontalBar->property("policy").toInt(), static_cast<int>(Qt::ScrollBarAlwaysOff));
    QCOMPARE(endHint->property("text").toString(), QStringLiteral("At end — ↑/↓ flips card"));

    auto *flickable = scroll->property("contentItem").value<QQuickItem *>();
    QVERIFY(flickable);
    auto maxPosition = [&] {
        return qMax<qreal>(0.0, flickable->property("contentHeight").toReal() - flickable->height());
    };
    auto expectCues = [&](bool topFadeVisible, bool bottomFadeVisible, bool hintVisible, bool barHasOverflow) {
        QVERIFY(QTest::qWaitFor(
            [&] {
                return topFade->property("visible").toBool() == topFadeVisible &&
                       bottomFade->property("visible").toBool() == bottomFadeVisible &&
                       endHint->property("visible").toBool() == hintVisible &&
                       (verticalBar->property("size").toDouble() < 0.99) == barHasOverflow &&
                       verticalBar->isVisible() == barHasOverflow;
            },
            1000));
        QCOMPARE(topFade->property("visible").toBool(), topFadeVisible);
        QCOMPARE(bottomFade->property("visible").toBool(), bottomFadeVisible);
        QCOMPARE(endHint->property("visible").toBool(), hintVisible);
        QCOMPARE(verticalBar->property("size").toDouble() < 0.99, barHasOverflow);
        QCOMPARE(verticalBar->isVisible(), barHasOverflow);
    };

    expectCues(false, true, false, true); // the first question overflows at the top

    flickable->setProperty("contentY", maxPosition());
    expectCues(true, false, false, true); // no hint before Reveal, even at the bottom

    QTest::keyClick(window, Qt::Key_Space);
    expectCues(false, true, false, true); // Reveal resets scroll to the top

    flickable->setProperty("contentY", maxPosition() / 2);
    expectCues(true, true, false, true);

    flickable->setProperty("contentY", maxPosition());
    expectCues(true, false, true, true); // the hint appears only at the bottom of revealed content
    const QRectF hintRect = endHint->mapRectToScene(endHint->boundingRect());
    const QRectF viewportRect = scroll->mapRectToScene(scroll->boundingRect());
    QVERIFY2(hintRect.top() >= viewportRect.bottom() - 1.0,
             qPrintable(QStringLiteral("hint overlaps the viewport: hint top %1, viewport bottom %2")
                            .arg(hintRect.top())
                            .arg(viewportRect.bottom())));

    QTest::keyClick(window, Qt::Key_Space);
    expectCues(false, true, false, true); // reveal resets scroll to the top of the question
}

void TestBackend::qmlStudyRatingKeysKeepTheirMeaning() {
    ScopedEnv delay("OMACARDS_AGAIN_DELAY_MS", "5000");
    const QList<QPair<Qt::Key, int>> cases{{Qt::Key_Left, 0}, {Qt::Key_Right, 1}, {Qt::Key_A, 1}, {Qt::Key_G, 2}};
    StudyViewFixture fixture;
    QVERIFY(fixture.initialize());
    QVERIFY(fixture.createDeck());
    for (int i = 1; i <= cases.size(); ++i)
        QVERIFY(fixture.createCard(QString("Question %1?").arg(i), "Answer"));
    fixture.selectDeck();

    QVERIFY(fixture.loadWindow());
    auto *window = fixture.window();
    QVERIFY(window);
    QVERIFY(fixture.enterStudy(QStringLiteral("review")));

    for (int i = 0; i < cases.size(); ++i) {
        QVERIFY(fixture.backend.hasCard());
        QTest::keyClick(window, Qt::Key_Space);
        QVERIFY(waitForShowingAnswer(fixture, true));
        QTest::keyClick(window, cases.at(i).first);
        QVERIFY(waitForReviewed(fixture, i + 1));
        QCOMPARE(fixture.backend.good(), cases.at(i).second);
    }
}

void TestBackend::qmlStudyResetsScrollOnRevealAndNewCard() {
    StudyViewFixture fixture;
    QVERIFY(fixture.initialize());
    QVERIFY(fixture.createDeck());
    QVERIFY(fixture.createCard(manyCardLines(30), manyCardLines(30)));
    QVERIFY(fixture.createCard(manyCardLines(30), "short"));
    fixture.selectDeck();
    fixture.prepareMode(QStringLiteral("review"));

    QVERIFY(fixture.loadWindow());
    auto *window = fixture.window();
    QVERIFY(window);
    QVERIFY(fixture.enterStudy(QStringLiteral("review")));

    auto *scroll = fixture.item(QStringLiteral("flashcardViewport"));
    QVERIFY(scroll);
    auto *flickable = scroll->property("contentItem").value<QQuickItem *>();
    QVERIFY(flickable);
    auto position = [&] { return flickable->property("contentY").toReal(); };
    auto scrollDown = [&] {
        flickable->setProperty("contentY", 90.0);
        QVERIFY(QTest::qWaitFor([&]() { return position() > 0.0; }, 1000));
        QVERIFY(position() > 0.0);
    };

    QTest::keyClick(window, Qt::Key_Space);
    QVERIFY(waitForShowingAnswer(fixture, true));
    QVERIFY(fixture.backend.showingAnswer());
    scrollDown();
    QTest::keyClick(window, Qt::Key_Space);
    QVERIFY(QTest::qWaitFor([&]() { return !fixture.backend.showingAnswer() && position() == qreal(0); }, 1000));
    QVERIFY(!fixture.backend.showingAnswer());
    QCOMPARE(position(), qreal(0));

    scrollDown();
    QTest::keyClick(window, Qt::Key_Space);
    QVERIFY(waitForShowingAnswer(fixture, true));
    QVERIFY(fixture.backend.showingAnswer());
    const QString firstCard = fixture.backend.currentCardId();
    QTest::keyClick(window, Qt::Key_Right);
    QVERIFY(QTest::qWaitFor([&]() { return fixture.backend.currentCardId() != firstCard && position() == qreal(0); },
                            1000));
    QVERIFY(fixture.backend.currentCardId() != firstCard);
    QCOMPARE(position(), qreal(0));
}

void TestBackend::qmlStudyPointerScrollAndClickReveal() {
    StudyViewFixture fixture;
    QVERIFY(fixture.initialize());
    QVERIFY(fixture.createDeck());
    QVERIFY(fixture.createCard("Question?", manyCardLines(40)));
    fixture.selectDeck();
    fixture.prepareMode(QStringLiteral("cram"));

    QVERIFY(fixture.loadWindow());
    auto *window = fixture.window();
    QVERIFY(window);
    QVERIFY(fixture.enterStudy(QStringLiteral("cram")));
    QTest::keyClick(window, Qt::Key_Space);
    QVERIFY(waitForShowingAnswer(fixture, true));
    QVERIFY(fixture.backend.showingAnswer());

    auto *scroll = fixture.item(QStringLiteral("flashcardViewport"));
    QVERIFY(scroll);
    auto *flickable = scroll->property("contentItem").value<QQuickItem *>();
    QVERIFY(flickable);
    const QRectF viewportRect = scroll->mapRectToScene(scroll->boundingRect());
    const QPoint center = viewportRect.center().toPoint();
    auto *clickArea = fixture.item(QStringLiteral("studyClickArea"));
    QVERIFY(clickArea);
    const QPoint panelCorner = clickArea->mapRectToScene(clickArea->boundingRect()).topLeft().toPoint() + QPoint(8, 8);
    QVERIFY(window->geometry().contains(center));

    int cardChanges = 0;
    QObject::connect(&fixture.backend, &Backend::cardChanged, &fixture.backend, [&] { ++cardChanges; });
    const QPointF local = flickable->mapFromScene(QPointF(center));
    QMouseEvent press(QEvent::MouseButtonPress, local, QPointF(center), QPointF(center), Qt::LeftButton, Qt::LeftButton,
                      Qt::NoModifier);
    QCoreApplication::sendEvent(flickable, &press);
    for (int step = 1; step <= 8; ++step) {
        const QPointF at = local + QPointF(0, -step * 16);
        QMouseEvent move(QEvent::MouseMove, at, at, at, Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
        QCoreApplication::sendEvent(flickable, &move);
        // Synthetic moves need one event-loop turn for Flickable's drag
        // handler to see the new position; the state check follows below.
        QTest::qWait(1);
    }
    QMouseEvent release(QEvent::MouseButtonRelease, local + QPointF(0, -128), local + QPointF(0, -128),
                        local + QPointF(0, -128), Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
    QCoreApplication::sendEvent(flickable, &release);
    QVERIFY(QTest::qWaitFor([&]() { return flickable->property("contentY").toReal() > 10.0; }, 1000));
    QVERIFY2(flickable->property("contentY").toReal() > 10.0, "drag should pan the answer");
    QVERIFY(fixture.backend.showingAnswer());
    QCOMPARE(cardChanges, 0);

    flickable->setProperty("contentY", 0.0);
    QVERIFY(waitForContentY(flickable, 0.0));

    QWheelEvent wheel(center, center, QPoint(), QPoint(0, -240), Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase,
                      false);
    QCoreApplication::sendEvent(window, &wheel);
    QVERIFY(QTest::qWaitFor([&]() { return flickable->property("contentY").toReal() > 10.0; }, 1000));
    QVERIFY2(flickable->property("contentY").toReal() > 10.0, "wheel should pan the answer");
    QVERIFY(fixture.backend.showingAnswer());
    QCOMPARE(cardChanges, 0);

    QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, panelCorner);
    QVERIFY(waitForShowingAnswer(fixture, false));
    QVERIFY(!fixture.backend.showingAnswer());
}

void TestBackend::qmlStudyScalesPicturesToWidth() {
    StudyViewFixture fixture;
    QVERIFY(fixture.initialize());
    QVERIFY(fixture.loadWindow());

    auto scale = [&](const QString &html, double width, QString *out) {
        return fixture.scaleImagesToWidth(html, width, out);
    };
    auto dimensions = [](const QString &tag) {
        static const QRegularExpression widthPattern(QStringLiteral("\\bwidth\\s*=\\s*[\"']?([0-9.]+)[\"']?"));
        static const QRegularExpression heightPattern(QStringLiteral("\\bheight\\s*=\\s*[\"']?([0-9.]+)[\"']?"));
        const QRegularExpressionMatch width = widthPattern.match(tag);
        const QRegularExpressionMatch height = heightPattern.match(tag);
        if (!width.hasMatch() || !height.hasMatch())
            return QPair<qreal, qreal>(-1, -1);
        return QPair<qreal, qreal>(width.captured(1).toDouble(), height.captured(1).toDouble());
    };

    const QString svgUrl = QUrl::fromLocalFile(fixture.dir.filePath("math.svg")).toString();
    const QString svgTag = QStringLiteral("<img src='%1' alt='x' width='600' height='200' align='middle' "
                                          "style='vertical-align: middle;'>")
                               .arg(svgUrl);
    QString scaled;
    QVERIFY(scale(svgTag, 300.0, &scaled));
    QVERIFY(scaled.contains(QStringLiteral("width=\"300\"")));
    QVERIFY(scaled.contains(QStringLiteral("height=\"100\"")));
    QVERIFY(scaled.contains(QStringLiteral("alt='x'")));
    QVERIFY(scaled.contains(QStringLiteral("align='middle'")));
    QVERIFY(!scaled.contains(QStringLiteral("font-size")));

    const QString pngPath = fixture.dir.filePath("wide.png");
    QImage wide(600, 200, QImage::Format_ARGB32);
    wide.fill(Qt::white);
    QVERIFY(wide.save(pngPath));
    const QString html =
        QStringLiteral("<p>before</p><img src=\"%1\"><p>after</p>").arg(QUrl::fromLocalFile(pngPath).toString());
    QVERIFY(scale(html, 300.0, &scaled));
    QVERIFY(scaled.contains(QStringLiteral("<p>before</p>")));
    QVERIFY(scaled.contains(QStringLiteral("<p>after</p>")));
    const int imageStart = scaled.indexOf(QStringLiteral("<img"));
    QVERIFY(imageStart >= 0);
    const int imageEnd = scaled.indexOf('>', imageStart);
    QVERIFY(imageEnd > imageStart);
    const QPair<qreal, qreal> pngSize = dimensions(scaled.mid(imageStart, imageEnd - imageStart + 1));
    QVERIFY(pngSize.first > 0);
    QVERIFY(pngSize.second > 0);
    QCOMPARE(pngSize.first, qreal(300));
    QCOMPARE(pngSize.second, qreal(100));

    const QString narrow = QStringLiteral("<img src='%1' width='120' height='40'>").arg(svgUrl);
    QVERIFY(scale(narrow, 300.0, &scaled));
    const QPair<qreal, qreal> narrowSize = dimensions(scaled);
    QVERIFY(narrowSize.first > 0);
    QVERIFY(narrowSize.second > 0);
    QCOMPARE(narrowSize.first, qreal(120));
    QCOMPARE(narrowSize.second, qreal(40));
}

void TestBackend::qmlStudyVisualFactsPinLayoutAtMinimumSize() {
    StudyViewFixture fixture;
    QVERIFY(fixture.initialize());
    QVERIFY(fixture.createDeck());
    QImage wide(900, 300, QImage::Format_ARGB32);
    wide.fill(Qt::white);
    const QString imagePath = fixture.dir.filePath("wide.png");
    QVERIFY(wide.save(imagePath));
    const QString answer = QStringLiteral("<img src=\"%1\" width=\"900\" height=\"300\">%2")
                               .arg(QUrl::fromLocalFile(imagePath).toString(), manyCardLines(30));
    QVERIFY(fixture.createCard("Short question", answer));
    fixture.selectDeck();
    fixture.prepareMode(QStringLiteral("cram"));

    QVERIFY(fixture.loadWindow(StudyViewFixture::Sizing::KeepWindowSize, QSize(760, 540)));
    auto *window = fixture.window();
    QVERIFY(window);
    QVERIFY(fixture.enterStudy(QStringLiteral("cram")));
    QCOMPARE(window->width(), 760);
    QCOMPARE(window->height(), 540);
    QCOMPARE(fixture.screenName(), QStringLiteral("study"));

    const QStringList names{"textInsideContent", "gapToHint",          "gapToRatings",       "scrollRange",
                            "lastLineBottomGap", "horizontalOverflow", "answerContentWidth", "textWidth",
                            "answerFontPixels",  "questionFontPixels"};
    const QVariantMap questionFacts = fixture.visualFacts();
    for (const QString &name : names)
        QVERIFY2(questionFacts.contains(name), qPrintable(name + QStringLiteral(" missing in question facts")));

    QVERIFY(questionFacts.value("textInsideContent").toBool());
    QVERIFY2(questionFacts.value("gapToHint").toDouble() >= 8.0, "question text touches the hint");
    QVERIFY2(questionFacts.value("horizontalOverflow").toDouble() <= 1.0, "horizontal overflow in question state");

    QVERIFY(fixture.revealAndResetFlashcardViewport());
    QVERIFY(waitForShowingAnswer(fixture, true));
    QVERIFY(fixture.backend.showingAnswer());
    QVERIFY(QTest::qWaitFor([&]() { return fixture.visualFacts().value(QStringLiteral("textInsideContent")).toBool(); },
                            1000));

    const QVariantMap answerFacts = fixture.visualFacts();
    for (const QString &name : names)
        QVERIFY2(answerFacts.contains(name), qPrintable(name + QStringLiteral(" missing in answer facts")));

    QVERIFY(answerFacts.value("textInsideContent").toBool());
    QVERIFY2(answerFacts.value("gapToRatings").toDouble() >= 8.0, "answer text touches the Again/Good row");
    QVERIFY2(answerFacts.value("scrollRange").toDouble() > 50.0, "long answer should scroll");
    QVERIFY2(qAbs(answerFacts.value("lastLineBottomGap").toDouble()) <= 1.0,
             "last answer line should lie at the scrollable content bottom");
    QVERIFY2(answerFacts.value("horizontalOverflow").toDouble() <= 1.0, "horizontal overflow in answer state");
    QVERIFY2(answerFacts.value("answerContentWidth").toDouble() <= answerFacts.value("textWidth").toDouble() + 1.0,
             "wide image should fit inside the text column");
    QCOMPARE(answerFacts.value("answerFontPixels").toInt(), 24);
    QCOMPARE(answerFacts.value("questionFontPixels").toInt(), 30);
}

void TestBackend::qmlCramLabelUsesCurrentLeitnerBox() {
    QTemporaryDir dir;
    Backend backend(dir.path(), dir.filePath("state.db"));
    QString error;
    QVERIFY(backend.initialize(&error));
    QVERIFY(backend.createDeck("Test", &error));
    QVERIFY(backend.createCard("Test", "Question?", "Answer", "basic", {}, &error));
    backend.selectDeck("Test");
    backend.setMode("cram");
    backend.refresh(); // startStudy() in Main.qml sets the mode, then refreshes

    MainWindowHarness view(backend);
    QVERIFY(view.window);

    QVERIFY(!backend.property("box").isValid());
    const QVariant distribution = backend.property("boxDistribution");
    QVERIFY(distribution.isValid());
    QCOMPARE(distribution.toList(), QVariantList({1, 0, 0, 0, 0}));
    QQuickItem *label = view.item(QStringLiteral("cramLeitnerBoxLabel"));
    QVERIFY(label);
    const int current = backend.currentLeitnerBox();
    QVERIFY(current >= 1);
    QVERIFY(label->property("text").toString().contains(QStringLiteral("BOX %1 OF 5").arg(current)));
}

void TestBackend::qmlCramBoxDistributionShowsCountsTimingAndHighlight() {
    StudyViewFixture fixture;
    QVERIFY(fixture.initialize());
    QVERIFY(fixture.createDeck());
    QVERIFY(fixture.createCard("Q1", "A1"));
    QVERIFY(fixture.createCard("Q2", "A2"));
    QVERIFY(fixture.createCard("Q3", "A3"));
    fixture.selectDeck();
    fixture.prepareMode(QStringLiteral("cram"));

    QVERIFY(fixture.loadWindow());
    QVERIFY(fixture.enterStudy(QStringLiteral("cram")));

    const QVariantList counts = fixture.backend.property("boxDistribution").toList();
    QCOMPARE(counts, QVariantList({3, 0, 0, 0, 0}));
    QCOMPARE(fixture.backend.property("cramNextInCards").toInt(), 1);

    QQuickItem *display = fixture.view->item(QStringLiteral("boxDistributionDisplay"));
    QVERIFY(display);
    QVERIFY(display->isVisible());
    QQuickItem *status = fixture.view->item(QStringLiteral("studyStatusLabel"));
    QVERIFY(status);
    QVERIFY(!status->isVisible()); // only one status format appears at a time

    const QColor green(fixture.view->theme.green());
    const QColor muted(fixture.view->theme.muted());
    for (int leitnerBox = 1; leitnerBox <= Config::kLeitnerBoxes; ++leitnerBox) {
        QQuickItem *label = fixture.view->item(QStringLiteral("boxDistributionCount%1").arg(leitnerBox));
        QVERIFY2(label, qPrintable(QStringLiteral("boxDistributionCount%1 is missing").arg(leitnerBox)));
        QCOMPARE(label->property("text").toString(),
                 QStringLiteral("Box %1: %2").arg(leitnerBox).arg(counts.at(leitnerBox - 1).toInt()));
        QCOMPARE(label->property("color").value<QColor>(), leitnerBox == 1 ? green : muted);
    }

    QQuickItem *timing = fixture.view->item(QStringLiteral("cramNextInLabel"));
    QVERIFY(timing);
    QCOMPARE(timing->property("text").toString(), QStringLiteral("next in 1 cards"));
    QCOMPARE(timing->property("color").value<QColor>(), muted);

    QQuickItem *dot = fixture.view->item(QStringLiteral("studyFooterDot"));
    QVERIFY(dot);
    QCOMPARE(dot->property("color").value<QColor>(), green);
}

void TestBackend::qmlCramBoxDistributionFollowsRatings() {
    StudyViewFixture fixture;
    QVERIFY(fixture.initialize());
    QVERIFY(fixture.createDeck());
    QVERIFY(fixture.createCard("Q1", "A1"));
    QVERIFY(fixture.createCard("Q2", "A2"));
    fixture.selectDeck();
    fixture.prepareMode(QStringLiteral("cram"));

    QVERIFY(fixture.loadWindow());
    QVERIFY(fixture.enterStudy(QStringLiteral("cram")));

    QQuickItem *box1 = fixture.view->item(QStringLiteral("boxDistributionCount1"));
    QQuickItem *box2 = fixture.view->item(QStringLiteral("boxDistributionCount2"));
    QQuickItem *timing = fixture.view->item(QStringLiteral("cramNextInLabel"));
    QVERIFY(box1 && box2 && timing);
    const QColor green(fixture.view->theme.green());
    const QColor muted(fixture.view->theme.muted());

    QCOMPARE(box1->property("text").toString(), QStringLiteral("Box 1: 2"));
    QCOMPARE(box2->property("text").toString(), QStringLiteral("Box 2: 0"));
    QCOMPARE(box1->property("color").value<QColor>(), green);
    QCOMPARE(box2->property("color").value<QColor>(), muted);
    QCOMPARE(timing->property("text").toString(), QStringLiteral("next in 1 cards"));

    fixture.backend.reveal();
    fixture.backend.rate(3);
    QCOMPARE(box1->property("text").toString(), QStringLiteral("Box 1: 1"));
    QCOMPARE(box2->property("text").toString(), QStringLiteral("Box 2: 1"));
    QCOMPARE(box1->property("color").value<QColor>(), green);
    QCOMPARE(timing->property("text").toString(), QStringLiteral("next in 1 cards"));

    fixture.backend.reveal();
    fixture.backend.rate(3);
    QCOMPARE(box1->property("text").toString(), QStringLiteral("Box 1: 0"));
    QCOMPARE(box2->property("text").toString(), QStringLiteral("Box 2: 2"));
    QCOMPARE(box2->property("color").value<QColor>(), green);
    QCOMPARE(box1->property("color").value<QColor>(), muted);
    QCOMPARE(timing->property("text").toString(), QStringLiteral("next in 2 cards"));

    fixture.backend.reveal();
    fixture.backend.rate(1);
    QCOMPARE(box1->property("text").toString(), QStringLiteral("Box 1: 1"));
    QCOMPARE(box2->property("text").toString(), QStringLiteral("Box 2: 1"));
    QCOMPARE(box2->property("color").value<QColor>(), green); // the next Flashcard, not the reset one
    QCOMPARE(timing->property("text").toString(), QStringLiteral("next in 2 cards"));

    // A Deck change rebuilds the queue; no stale counts or highlight linger.
    QVERIFY(fixture.backend.createCard("Study", "Q3", "A3"));
    QVERIFY(waitForItemText(box1, QStringLiteral("Box 1: 3")));
    QVERIFY(waitForItemText(timing, QStringLiteral("next in 1 cards")));
    QCOMPARE(fixture.backend.property("boxDistribution").toList(), QVariantList({3, 0, 0, 0, 0}));
    QCOMPARE(box1->property("text").toString(), QStringLiteral("Box 1: 3"));
    QCOMPARE(box2->property("text").toString(), QStringLiteral("Box 2: 0"));
    QCOMPARE(box1->property("color").value<QColor>(), green);
    QCOMPARE(timing->property("text").toString(), QStringLiteral("next in 1 cards"));
}

void TestBackend::qmlCramBoxDistributionIsCramOnlyAndHidesWhenEmpty() {
    StudyViewFixture fixture;
    QVERIFY(fixture.initialize());
    QVERIFY(fixture.createDeck());
    QVERIFY(fixture.createCard("Q1", "A1"));
    QVERIFY(fixture.createCard("Q2", "A2"));
    fixture.selectDeck();
    fixture.prepareMode(QStringLiteral("review"));

    QVERIFY(fixture.loadWindow());
    QVERIFY(fixture.enterStudy(QStringLiteral("review")));
    QQuickItem *display = fixture.view->item(QStringLiteral("boxDistributionDisplay"));
    QQuickItem *status = fixture.view->item(QStringLiteral("studyStatusLabel"));
    QVERIFY(display && status);
    QVERIFY(!display->isVisible());
    QVERIFY(status->isVisible());

    auto *window = fixture.window();
    QVERIFY(QMetaObject::invokeMethod(window, "startStudy", Q_ARG(QVariant, QStringLiteral("cram"))));
    QVERIFY(waitForVisible(display, true));
    QVERIFY(display->isVisible());
    QVERIFY(!status->isVisible());

    QVERIFY(QMetaObject::invokeMethod(window, "startStudy", Q_ARG(QVariant, QStringLiteral("review"))));
    QVERIFY(waitForVisible(display, false));
    QVERIFY(!display->isVisible());
    QVERIFY(status->isVisible());

    StudyViewFixture empty;
    QVERIFY(empty.initialize());
    QVERIFY(empty.createDeck());
    empty.selectDeck();
    empty.prepareMode(QStringLiteral("cram"));
    QVERIFY(empty.loadWindow());
    QVERIFY(empty.enterStudy(QStringLiteral("cram")));
    QVERIFY(!empty.backend.hasCard());
    QCOMPARE(empty.backend.property("boxDistribution").toList(), QVariantList({0, 0, 0, 0, 0}));
    QQuickItem *emptyDisplay = empty.view->item(QStringLiteral("boxDistributionDisplay"));
    QQuickItem *emptyStatus = empty.view->item(QStringLiteral("studyStatusLabel"));
    QVERIFY(emptyDisplay && emptyStatus);
    QVERIFY(!emptyDisplay->isVisible());
    QVERIFY(emptyStatus->isVisible());
    QVERIFY(emptyStatus->property("text").toString().contains(QStringLiteral("No cards")));
}

void TestBackend::qmlCramLeitnerBoxHighlightFollowsThemeChange() {
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    QVERIFY(QDir(dir.path()).mkpath(QStringLiteral("theme")));
    const QString colors = dir.filePath(QStringLiteral("theme/colors.toml"));
    QVERIFY(writeFile(colors, "green = \"#112233\"\n"));
    ScopedEnv guard("OMACARDS_THEME_DIR", dir.path());

    StudyViewFixture fixture;
    QVERIFY(fixture.initialize());
    QVERIFY(fixture.createDeck());
    QVERIFY(fixture.createCard("Q1", "A1"));
    fixture.selectDeck();
    fixture.prepareMode(QStringLiteral("cram"));
    QVERIFY(fixture.loadWindow());
    QVERIFY(fixture.enterStudy(QStringLiteral("cram")));

    QCOMPARE(fixture.view->theme.green(), QString("#112233"));
    QQuickItem *highlight = fixture.view->item(QStringLiteral("boxDistributionCount1"));
    QQuickItem *dot = fixture.view->item(QStringLiteral("studyFooterDot"));
    QQuickItem *mutedCount = fixture.view->item(QStringLiteral("boxDistributionCount2"));
    QVERIFY(highlight && dot && mutedCount);
    QCOMPARE(highlight->property("color").value<QColor>(), QColor(QStringLiteral("#112233")));
    QCOMPARE(dot->property("color").value<QColor>(), QColor(QStringLiteral("#112233")));

    QVERIFY(writeFile(colors, "green = \"#445566\"\n"));
    QTRY_VERIFY_WITH_TIMEOUT(fixture.view->theme.green() == QStringLiteral("#445566"), 3000);
    QCOMPARE(highlight->property("color").value<QColor>(), QColor(QStringLiteral("#445566")));
    QCOMPARE(dot->property("color").value<QColor>(), QColor(QStringLiteral("#445566")));
    QCOMPARE(mutedCount->property("color").value<QColor>(), QColor(fixture.view->theme.muted()));
}

void TestBackend::qmlGoodLabelUsesGoodCount() {
    QTemporaryDir dir;
    Backend backend(dir.path(), dir.filePath("state.db"));
    QString error;
    QVERIFY(backend.initialize(&error));
    QVERIFY(backend.createDeck("Test", &error));
    QVERIFY(backend.createCard("Test", "Question?", "Answer", "basic", {}, &error));
    backend.selectDeck("Test");
    backend.refresh();

    MainWindowHarness view(backend);
    QVERIFY(view.window);

    // The facade exposes only the Good property; the label forwards it.
    QVERIFY(!backend.property("correct").isValid());
    QCOMPARE(backend.property("good").toInt(), 0);
    QQuickItem *label = view.item(QStringLiteral("reviewGoodLabel"));
    QVERIFY(label);
    QCOMPARE(label->property("text").toString(), QString("0 reviewed · 0 Good"));

    backend.reveal();
    backend.rate(3);
    QCOMPARE(backend.property("good").toInt(), 1);
    QCOMPARE(label->property("text").toString(), QString("1 reviewed · 1 Good"));

    QVERIFY(QMetaObject::invokeMethod(view.window, "openStats"));
    const QVariantMap stats = view.window->property("statsData").toMap();
    QCOMPARE(stats.value("sessionGood").toInt(), 1);
    QVERIFY(!stats.contains("sessionCorrect"));
    QCOMPARE(stats.value("studyDayRatings").toInt(), 1);
    QCOMPARE(stats.value("studyDayGood").toInt(), 1);
    QCOMPARE(stats.value("totalRatings").toInt(), 1);
    QVERIFY(!stats.contains("today"));
}

void TestBackend::qmlStatsForecastModulesUseCurrentSchedulingState() {
    QTemporaryDir dir;
    Backend backend(dir.path(), dir.filePath("state.db"));
    QString error;
    QVERIFY(backend.initialize(&error));
    QVERIFY(backend.createDeck(QStringLiteral("Alpha"), &error));
    QVERIFY(backend.createDeck(QStringLiteral("Beta"), &error));
    for (const QString &question :
         {QStringLiteral("overdue"), QStringLiteral("today"), QStringLiteral("plus1"), QStringLiteral("plus20"),
          QStringLiteral("plus21"), QStringLiteral("plus95"), QStringLiteral("new")})
        QVERIFY(backend.createCard(QStringLiteral("Alpha"), question, QStringLiteral("A"), QStringLiteral("basic"), {},
                                   &error));
    QVERIFY(backend.createCard(QStringLiteral("Beta"), QStringLiteral("beta-plus5"), QStringLiteral("A"),
                               QStringLiteral("basic"), {}, &error));
    backend.setDayStartHour(4);

    const QDate today = Config::studyDay(QDateTime::currentMSecsSinceEpoch(), 4);
    const auto at = [&today](int offset) { return QDateTime(today.addDays(offset), QTime(12, 0)).toMSecsSinceEpoch(); };
    QHash<QString, Card> cards;
    for (const Deck &deck : backend.allDecks())
        for (const Card &card : deck.cards)
            cards.insert(card.question, card);
    const auto seed = [&](const QString &question, int offset, int reps) {
        const Card card = cards.value(question);
        QVERIFY(!card.id.isEmpty());
        FsrsState state;
        state.due = at(offset);
        state.reps = reps;
        state.stability = 2.0;
        state.difficulty = 5.0;
        state.lastReview = at(-1);
        backend.store().save(card.id, DeckIO::contentHash(card), state);
    };
    seed(QStringLiteral("overdue"), -1, 2);
    seed(QStringLiteral("today"), 0, 3);
    seed(QStringLiteral("plus1"), 1, 2);
    seed(QStringLiteral("plus20"), 20, 3);
    seed(QStringLiteral("plus21"), 21, 3);
    seed(QStringLiteral("plus95"), 95, 3);
    seed(QStringLiteral("beta-plus5"), 5, 2);
    QVERIFY(backend.store().lastError().isEmpty());
    backend.refresh();

    MainWindowHarness view(backend);
    QVERIFY(view.window);
    auto *window = qobject_cast<QQuickWindow *>(view.window);
    QVERIFY(window);
    QVERIFY(QTest::qWaitForWindowExposed(window));
    window->resize(window->minimumWidth(), window->minimumHeight());
    QVERIFY(QTest::qWaitFor(
        [&]() { return window->width() == window->minimumWidth() && window->height() == window->minimumHeight(); },
        1000));

    const auto collect = [&](const QString &objectName) {
        QList<QQuickItem *> found;
        QList<QQuickItem *> pending{window->contentItem()};
        while (!pending.isEmpty()) {
            QQuickItem *current = pending.takeFirst();
            if (current->objectName() == objectName)
                found << current;
            pending.append(current->childItems());
        }
        return found;
    };

    QVERIFY(QMetaObject::invokeMethod(view.window, "openStats"));
    QVERIFY(QTest::qWaitFor([&]() { return view.window->property("statsVisible").toBool(); }, 1000));
    QVERIFY(QTest::qWaitFor([&]() { return collect(QStringLiteral("statsRowLabel")).size() == 9; }, 1000));

    // The nine existing rows stay as they were, and the two Forecast modules
    // are separate named surfaces with their own legends.
    const QStringList expectedLabels{
        QStringLiteral("Reviews today"), QStringLiteral("Accuracy today"), QStringLiteral("New cards today"),
        QStringLiteral("Due now"),       QStringLiteral("Streak"),         QStringLiteral("Total reviews"),
        QStringLiteral("Cards"),         QStringLiteral("Decks"),          QStringLiteral("This session")};
    QStringList labels;
    for (QQuickItem *label : collect(QStringLiteral("statsRowLabel")))
        labels << label->property("text").toString();
    QCOMPARE(labels, expectedLabels);
    QVERIFY(view.item(QStringLiteral("scheduleHeatmap")));
    QVERIFY(view.item(QStringLiteral("cardCompositionChart")));
    QVERIFY(view.item(QStringLiteral("scheduleHeatmapLegend")));
    QVERIFY(view.item(QStringLiteral("cardCompositionLegend")));
    QCOMPARE(collect(QStringLiteral("scheduleHeatmapLegendEntry")).size(), 5);

    // One value, held in Config, drives both the panel and the CLI command.
    const QVariantList days = view.window->property("forecastDays").toList();
    QCOMPARE(days.size(), Config::kForecastWindowDays);
    QCOMPARE(days.first().toMap().value(QStringLiteral("date")).toString(),
             today.toString(QStringLiteral("yyyy-MM-dd")));
    QCOMPARE(days.last().toMap().value(QStringLiteral("date")).toString(),
             today.addDays(Config::kForecastWindowDays - 1).toString(QStringLiteral("yyyy-MM-dd")));

    const QList<QQuickItem *> cells = collect(QStringLiteral("scheduleHeatmapCell"));
    QCOMPARE(cells.size(), Config::kForecastWindowDays);
    const auto cellAt = [&cells](int index) -> QQuickItem * {
        for (QQuickItem *cell : cells)
            if (cell->property("dayIndex").toInt() == index)
                return cell;
        return nullptr;
    };
    QVERIFY(cellAt(0) && cellAt(1) && cellAt(5) && cellAt(20) && cellAt(21) && cellAt(89));
    QCOMPARE(cellAt(0)->property("dayCount").toInt(), 2); // overdue and current-day returns share the first cell
    QCOMPARE(cellAt(1)->property("dayCount").toInt(), 1);
    QCOMPARE(cellAt(5)->property("dayCount").toInt(), 1); // Beta is present despite Alpha being current
    QCOMPARE(cellAt(20)->property("dayCount").toInt(), 1);
    QCOMPARE(cellAt(21)->property("dayCount").toInt(), 1);
    QCOMPARE(cellAt(89)->property("dayCount").toInt(), 0);

    // Bands adapt to the busiest day. Their colours are derived from the live
    // theme at runtime, not pinned to a palette value.
    QQuickItem *heatmap = view.item(QStringLiteral("scheduleHeatmap"));
    QCOMPARE(heatmap->property("maxCount").toInt(), 2);
    QCOMPARE(cellAt(0)->property("band").toInt(), 4);
    QCOMPARE(cellAt(89)->property("band").toInt(), 0);
    const QColor accent(view.theme.accent());
    const QColor busy = cellAt(0)->property("color").value<QColor>();
    const QColor empty = cellAt(89)->property("color").value<QColor>();
    QCOMPARE(busy.red(), accent.red());
    QCOMPARE(busy.green(), accent.green());
    QCOMPARE(busy.blue(), accent.blue());
    QVERIFY(busy.alphaF() > empty.alphaF());

    const QList<QQuickItem *> slices = collect(QStringLiteral("compositionSlice"));
    QCOMPARE(slices.size(), 4);
    QHash<QString, int> counts;
    QHash<QString, QColor> colors;
    for (QQuickItem *slice : slices) {
        const QString name = slice->property("sliceName").toString();
        counts.insert(name, slice->property("sliceCount").toInt());
        colors.insert(name, slice->property("sliceColor").value<QColor>());
    }
    QCOMPARE(counts.value(QStringLiteral("New")), 1);
    QCOMPARE(counts.value(QStringLiteral("Learning")), 2);
    QCOMPARE(counts.value(QStringLiteral("Young")), 3);
    QCOMPARE(counts.value(QStringLiteral("Mature")), 2);
    QCOMPARE(colors.value(QStringLiteral("New")), QColor(view.theme.soft()));
    QCOMPARE(colors.value(QStringLiteral("Learning")), QColor(view.theme.red()));
    QCOMPARE(colors.value(QStringLiteral("Young")), QColor(view.theme.yellow()));
    QCOMPARE(colors.value(QStringLiteral("Mature")), QColor(view.theme.green()));

    // At the minimum window size the overlay stays inside the window and the
    // rows and modules remain reachable by scrolling.
    QQuickItem *scroll = view.item(QStringLiteral("statsScroll"));
    QQuickItem *column = view.item(QStringLiteral("statsColumn"));
    QVERIFY(scroll && column);
    QVERIFY(QTest::qWaitFor([&]() { return column->height() > scroll->height(); }, 1000));
    const QRectF scrollScene = scroll->mapRectToScene(scroll->boundingRect());
    const QRectF windowScene = window->contentItem()->boundingRect();
    QVERIFY(windowScene.contains(scrollScene.adjusted(-1.0, -1.0, 1.0, 1.0)));
    QVERIFY(scroll->property("contentHeight").toReal() >= column->height());
    QVERIFY(column->height() > scroll->height());
    QVERIFY(scroll->property("contentWidth").toReal() <= scroll->width() + 1.0);

    QQuickItem *keyHandler = view.item(QStringLiteral("keyHandler"));
    QVERIFY(keyHandler);
    keyHandler->forceActiveFocus();
    QTest::keyClick(window, Qt::Key_S);
    QVERIFY(QTest::qWaitFor([&]() { return !view.window->property("statsVisible").toBool(); }, 1000));
}

void TestBackend::qmlSettingsRowsFitTheirContent() {
    QTemporaryDir dir;
    Backend backend(dir.path(), dir.filePath("state.db"));
    QString error;
    QVERIFY(backend.initialize(&error));

    MainWindowHarness view(backend);
    QVERIFY(view.window);
    auto *window = qobject_cast<QQuickWindow *>(view.window);
    QVERIFY(window);
    QVERIFY(QTest::qWaitForWindowExposed(window));

    window->resize(window->minimumWidth(), window->minimumHeight());
    QVERIFY(QTest::qWaitFor(
        [&]() { return window->width() == window->minimumWidth() && window->height() == window->minimumHeight(); },
        1000));
    QVERIFY(QMetaObject::invokeMethod(view.window, "openSettings"));
    QVERIFY(waitForScreen(view, QStringLiteral("settings")));
    QCOMPARE(view.window->property("screen").toString(), QString("settings"));

    auto visualRect = [](QQuickItem *item) { return item->mapRectToScene(item->boundingRect()); };
    auto isInside = [visualRect](QQuickItem *outer, QQuickItem *inner) {
        return visualRect(outer).contains(visualRect(inner));
    };
    auto leftOf = [visualRect](QQuickItem *left, QQuickItem *right) {
        return visualRect(left).right() <= visualRect(right).left() + 1.0;
    };
    auto above = [visualRect](QQuickItem *top, QQuickItem *bottom) {
        return visualRect(top).bottom() <= visualRect(bottom).top() + 1.0;
    };
    auto nameOf = [](QQuickItem *item) { return item ? item->objectName() : QStringLiteral("<missing>"); };

    QQuickItem *allowancePanel = view.item(QStringLiteral("settingsNewCardAllowancePanel"));
    QQuickItem *allowanceTitle = view.item(QStringLiteral("settingsNewCardAllowanceTitle"));
    QQuickItem *allowanceDescription = view.item(QStringLiteral("settingsNewCardAllowanceDescription"));
    QQuickItem *allowanceMinus = view.item(QStringLiteral("settingsNewCardAllowanceMinus"));
    QQuickItem *allowanceValue = view.item(QStringLiteral("settingsNewCardAllowanceValue"));
    QQuickItem *allowancePlus = view.item(QStringLiteral("settingsNewCardAllowancePlus"));
    QQuickItem *dayPanel = view.item(QStringLiteral("settingsDayStartHourPanel"));
    QQuickItem *dayTitle = view.item(QStringLiteral("settingsDayStartHourTitle"));
    QQuickItem *dayDescription = view.item(QStringLiteral("settingsDayStartHourDescription"));
    QQuickItem *dayMinus = view.item(QStringLiteral("settingsDayStartHourMinus"));
    QQuickItem *dayValue = view.item(QStringLiteral("settingsDayStartHourValue"));
    QQuickItem *dayPlus = view.item(QStringLiteral("settingsDayStartHourPlus"));
    QQuickItem *retentionPanel = view.item(QStringLiteral("settingsRetentionPanel"));
    QQuickItem *retentionTitle = view.item(QStringLiteral("settingsRetentionTitle"));
    QQuickItem *retentionValue = view.item(QStringLiteral("settingsRetentionValue"));
    QQuickItem *retentionSlider = view.item(QStringLiteral("settingsRetentionSlider"));
    QQuickItem *retentionDescription = view.item(QStringLiteral("settingsRetentionDescription"));
    QQuickItem *mathPanel = view.item(QStringLiteral("settingsMathPanel"));
    QQuickItem *mathTitle = view.item(QStringLiteral("settingsMathTitle"));
    QQuickItem *mathDescription = view.item(QStringLiteral("settingsMathDescription"));
    QQuickItem *mathEngine = view.item(QStringLiteral("settingsMathEngine"));
    QQuickItem *deckPanel = view.item(QStringLiteral("settingsDeckFilesPanel"));
    QQuickItem *deckTitle = view.item(QStringLiteral("settingsDeckFilesTitle"));
    QQuickItem *deckPath = view.item(QStringLiteral("settingsDeckFilesPath"));
    QQuickItem *deckEdit = view.item(QStringLiteral("settingsDeckFilesEditButton"));
    QQuickItem *scroll = view.item(QStringLiteral("settingsScrollView"));
    QQuickItem *back = view.item(QStringLiteral("settingsBack"));
    QVERIFY(allowancePanel && allowanceTitle && allowanceDescription && allowanceMinus);
    QVERIFY(allowanceValue && allowancePlus && dayPanel && dayTitle && dayDescription);
    QVERIFY(dayMinus && dayValue && dayPlus && retentionPanel && retentionTitle);
    QVERIFY(retentionValue && retentionSlider && retentionDescription && mathPanel);
    QVERIFY(mathTitle && mathDescription && mathEngine && deckPanel && deckTitle);
    QVERIFY(deckPath && deckEdit && scroll && back);

    QCOMPARE(allowanceTitle->property("text").toString(), QString("New-card allowance"));
    QCOMPARE(dayTitle->property("text").toString(), QString("Day-start hour"));

    auto checkLayout = [&]() -> bool {
        bool ok = true;
        auto inside = [&](QQuickItem *outer, QQuickItem *inner) {
            if (!isInside(outer, inner)) {
                qWarning() << nameOf(inner) << "paints outside" << nameOf(outer) << visualRect(inner)
                           << visualRect(outer);
                ok = false;
            }
        };
        auto separated = [&](QQuickItem *text, QQuickItem *control) {
            if (!leftOf(text, control)) {
                qWarning() << nameOf(text) << "overlaps" << nameOf(control) << visualRect(text) << visualRect(control);
                ok = false;
            }
        };
        auto fixedWidth = [&](QQuickItem *item, qreal expected) {
            if (qAbs(item->width() - expected) > 1.0) {
                qWarning() << nameOf(item) << "width" << item->width() << "expected" << expected;
                ok = false;
            }
        };

        inside(allowancePanel, allowanceTitle);
        inside(allowancePanel, allowanceDescription);
        inside(allowancePanel, allowanceMinus);
        inside(allowancePanel, allowanceValue);
        inside(allowancePanel, allowancePlus);
        separated(allowanceTitle, allowanceMinus);
        separated(allowanceDescription, allowanceMinus);
        fixedWidth(allowanceMinus, 38.0);
        fixedWidth(allowanceValue, 34.0);
        fixedWidth(allowancePlus, 38.0);

        inside(dayPanel, dayTitle);
        inside(dayPanel, dayDescription);
        inside(dayPanel, dayMinus);
        inside(dayPanel, dayValue);
        inside(dayPanel, dayPlus);
        separated(dayTitle, dayMinus);
        separated(dayDescription, dayMinus);
        fixedWidth(dayMinus, 38.0);
        fixedWidth(dayValue, 46.0);
        fixedWidth(dayPlus, 38.0);

        inside(retentionPanel, retentionTitle);
        inside(retentionPanel, retentionValue);
        inside(retentionPanel, retentionSlider);
        inside(retentionPanel, retentionDescription);
        separated(retentionTitle, retentionValue);
        if (!above(retentionSlider, retentionDescription)) {
            qWarning() << "retention slider overlaps description" << visualRect(retentionSlider)
                       << visualRect(retentionDescription);
            ok = false;
        }

        inside(mathPanel, mathTitle);
        inside(mathPanel, mathDescription);
        inside(mathPanel, mathEngine);
        separated(mathTitle, mathEngine);
        separated(mathDescription, mathEngine);

        inside(deckPanel, deckTitle);
        inside(deckPanel, deckPath);
        inside(deckPanel, deckEdit);
        separated(deckTitle, deckEdit);
        separated(deckPath, deckEdit);

        return ok;
    };

    QVERIFY2(checkLayout(), "Settings geometry failed with English descriptions");

    const qreal ordinaryAllowanceHeight = allowancePanel->height();
    const qreal ordinaryRetentionHeight = retentionPanel->height();
    const QString longDescription =
        QStringLiteral("Keeps a large import manageable. ") +
        QStringLiteral("A long translated description can wrap across many lines in this row. ").repeated(5);
    allowanceDescription->setProperty("text", longDescription);
    retentionDescription->setProperty("text", longDescription);
    QVERIFY(QTest::qWaitFor(
        [&]() {
            return allowancePanel->height() > ordinaryAllowanceHeight + 1.0 &&
                   retentionPanel->height() > ordinaryRetentionHeight + 1.0;
        },
        1000));

    QVERIFY2(allowancePanel->height() > ordinaryAllowanceHeight + 1.0,
             "New-card allowance box did not grow with its description");
    QVERIFY2(retentionPanel->height() > ordinaryRetentionHeight + 1.0,
             "Desired retention box did not grow with its description");
    QVERIFY2(checkLayout(), "Settings geometry failed with long descriptions");

    const QString longPath =
        QStringLiteral("/home/learner/decks/") +
        QStringLiteral("a-very-long-decks-directory-name-that-must-not-stretch-the-row/").repeated(6);
    deckPath->setProperty("text", longPath);
    QVERIFY(QTest::qWaitFor(checkLayout, 1000));

    const qreal deckPanelWidth = deckPanel->width();
    const qreal deckPanelHeight = deckPanel->height();
    QVERIFY2(checkLayout(), "Settings geometry failed with a long decks directory path");
    QCOMPARE(deckPanel->width(), deckPanelWidth);
    QCOMPARE(deckPanel->height(), deckPanelHeight);

    QQuickItem *flickable = scroll->property("contentItem").value<QQuickItem *>();
    QVERIFY(flickable);
    const qreal maxContentY = qMax<qreal>(0.0, flickable->property("contentHeight").toReal() - flickable->height());
    QVERIFY2(maxContentY > 0.0, "Settings content should scroll after boxes grow");
    flickable->setProperty("contentY", maxContentY);
    QVERIFY(QTest::qWaitFor([&]() { return isInside(flickable, back); }, 1000));
    QVERIFY2(isInside(flickable, back), "Back button is not reachable by scrolling");
}

void TestBackend::backendAppliesNewCardLimit() {
    QTemporaryDir dir;
    const QString database = dir.filePath("state.db");
    {
        Backend backend(dir.path(), database);
        QString error;
        QVERIFY(backend.initialize(&error));
        QVERIFY(backend.createDeck("Limit", &error));
        for (int i = 0; i < 5; ++i)
            QVERIFY(backend.createCard("Limit", QString("Q%1").arg(i), "A", "basic", {}, &error));
        backend.selectDeck("Limit");
        QCOMPARE(backend.counts(CountScope::allDecks()).totalDue(), 5);
        QCOMPARE(backend.counts(CountScope::allDecks()).dueNow(), 5);

        backend.setNewCardAllowance(2);
        QCOMPARE(backend.counts(CountScope::allDecks()).dueNow(), 2);
        QCOMPARE(backend.dueCount(), 2);
        QCOMPARE(backend.reviewSummary().newCardsOnStudyDay, 0);

        backend.reveal();
        backend.rate(3);
        backend.reveal();
        backend.rate(3);
        QCOMPARE(backend.reviewSummary().newCardsOnStudyDay, 2);
        QCOMPARE(backend.counts(CountScope::allDecks()).dueNow(), 0);
        QCOMPARE(backend.dueCount(), 0);

        backend.setNewCardAllowance(3);
        QCOMPARE(backend.counts(CountScope::allDecks()).dueNow(), 1);
        backend.setDesiredRetention(0.85);
    }
    Backend reopened(dir.path(), database);
    QString error;
    QVERIFY(reopened.initialize(&error));
    QCOMPARE(reopened.newCardAllowance(), 3);
    QCOMPARE(reopened.desiredRetention(), 0.85);
}

void TestBackend::perDeckAllowanceSpendsOnlyRatedDeck() {
    QTemporaryDir dir;
    Backend backend(dir.path(), dir.filePath("state.db"));
    QString error;
    QVERIFY(backend.initialize(&error));
    QVERIFY(backend.createDeck("Alpha", &error));
    for (int i = 0; i < 3; ++i)
        QVERIFY(backend.createCard("Alpha", QString("A%1").arg(i), "a", "basic", {}, &error));
    QVERIFY(backend.createDeck("Beta", &error));
    for (int i = 0; i < 3; ++i)
        QVERIFY(backend.createCard("Beta", QString("B%1").arg(i), "b", "basic", {}, &error));

    backend.setNewCardAllowance(2);
    backend.selectDeck("Alpha");
    backend.setMode("review");
    QVERIFY(backend.hasCard());
    backend.reveal();
    backend.rate(3);
    backend.selectDeck("Beta");
    QVERIFY(backend.hasCard());
    backend.reveal();
    backend.rate(3);
    backend.selectDeck("Beta");

    // Each Deck spent one of its own two cards; the current Deck drives Home.
    QCOMPARE(backend.newCardsOnStudyDay("Alpha"), 1);
    QCOMPARE(backend.newCardsOnStudyDay("Beta"), 1);
    QCOMPARE(backend.newCardsOnStudyDay(), 1);
    QCOMPARE(backend.newRemaining("Alpha"), 1);
    QCOMPARE(backend.newRemaining("Beta"), 1);
    QCOMPARE(backend.reviewSummary().newCardsOnStudyDay, 2);
    QCOMPARE(backend.newCount(), 1);

    const QVariantList summaries = backend.deckSummaries();
    QCOMPARE(summaries.at(0).toMap().value("new").toInt(), 1);
    QCOMPARE(summaries.at(1).toMap().value("new").toInt(), 1);

    MainWindowHarness view(backend);
    QVERIFY(view.window);
    auto *window = qobject_cast<QQuickWindow *>(view.window);
    QVERIFY(window);
    QVERIFY(QTest::qWaitForWindowExposed(window));
    QCOMPARE(homeStatValue(view, QStringLiteral("New (this deck)")), QStringLiteral("1"));
}

void TestBackend::qmlReviewActionAddsSessionOnlyNewCards() {
    StudyViewFixture fixture;
    QVERIFY(fixture.initialize());
    QVERIFY(fixture.createDeck());
    for (int i = 1; i <= 7; ++i)
        QVERIFY(fixture.createCard(QString("Q%1").arg(i), "A", "basic", {}));
    fixture.selectDeck();
    fixture.backend.setNewCardAllowance(1);
    QVERIFY(waitForCardCountAtLeast(fixture.backend, 7));
    QVERIFY(fixture.loadWindow());
    auto *window = fixture.window();
    QVERIFY(window);
    QVERIFY(fixture.enterStudy(QStringLiteral("review")));
    QVERIFY(fixture.backend.question().contains(QStringLiteral("Q1")));

    QTest::keyClick(window, Qt::Key_Space);
    QVERIFY(waitForShowingAnswer(fixture, true));
    QTest::keyClick(window, Qt::Key_2);
    QVERIFY(waitForReviewed(fixture, 1));
    QVERIFY(waitForHasCard(fixture, false));
    QVERIFY(waitForReviewButtonLabel(fixture, QStringLiteral("Add 5")));

    const QVariantMap statsBefore = fixture.backend.statsSummary();
    const int ratingsBefore = fixture.backend.reviewSummary().total;
    const int newUsedBefore = fixture.backend.newCardsOnStudyDay(QStringLiteral("Study"));
    const int dueBefore = fixture.backend.dueCount();

    QQuickItem *reviewButton = fixture.item(QStringLiteral("studyReviewButton"));
    QVERIFY(reviewButton);
    QVERIFY(reviewButton->isVisible());
    QSignalSpy clickSpy(reviewButton, SIGNAL(clicked()));
    QVERIFY(clickSpy.isValid());
    // The offscreen platform does not deliver a window-level click to this
    // just-relaid-out header: three presses at a point inside the enabled
    // button never reached its MouseArea on CI. The contract here is the
    // empty-session action, so drive the button's clicked() signal; coordinate
    // clicks stay covered by the other button tests.
    QVERIFY(QMetaObject::invokeMethod(reviewButton, "clicked"));
    QCOMPARE(clickSpy.count(), 1);
    QVERIFY2(waitForHasCard(fixture, true), qPrintable(QStringLiteral("Review button left mode=%1 hasCard=%2 label=%3")
                                                           .arg(fixture.backend.mode())
                                                           .arg(fixture.backend.hasCard())
                                                           .arg(reviewButtonLabel(fixture))));
    QVERIFY(waitForQuestionContains(fixture, QStringLiteral("Q2")));

    // The first eligible New card is shown without leaving Study, and moving
    // cards into the queue is not a rating, a due card or a daily-count write.
    QVERIFY(fixture.backend.hasCard());
    QVERIFY(fixture.backend.question().contains(QStringLiteral("Q2")));
    QCOMPARE(fixture.backend.reviewSummary().total, ratingsBefore);
    QCOMPARE(fixture.backend.newCardsOnStudyDay(QStringLiteral("Study")), newUsedBefore);
    QCOMPARE(fixture.backend.newCount(), 0);
    QCOMPARE(fixture.backend.dueCount(), dueBefore);
    QCOMPARE(fixture.backend.reviewed(), statsBefore.value(QStringLiteral("sessionReviewed")).toInt());
    QCOMPARE(fixture.backend.statsSummary().value(QStringLiteral("studyDayRatings")).toInt(),
             statsBefore.value(QStringLiteral("studyDayRatings")).toInt());

    // A fresh Backend sees only the one rating and no Scheduling debt.
    {
        Backend reopened(fixture.dir.path(), fixture.dir.filePath("state.db"));
        QString error;
        QVERIFY(reopened.initialize(&error));
        QCOMPARE(reopened.reviewSummary().total, ratingsBefore);
        QCOMPARE(reopened.newCardsOnStudyDay(QStringLiteral("Study")), newUsedBefore);
        QCOMPARE(reopened.counts(CountScope::deck(QStringLiteral("Study"))).dueNow(), 0);
        QVariantMap queuedCard;
        for (const QVariant &entry : reopened.cardList()) {
            const QVariantMap map = entry.toMap();
            if (map.value(QStringLiteral("question")).toString() == QStringLiteral("Q2"))
                queuedCard = map;
        }
        QVERIFY(queuedCard.value(QStringLiteral("new")).toBool());
        QCOMPARE(queuedCard.value(QStringLiteral("reps")).toInt(), 0);
        QCOMPARE(queuedCard.value(QStringLiteral("dueText")).toString(), QStringLiteral("new"));
    }

    // A press adds at most five: Q2..Q6 exhaust the first batch, and the next
    // empty-queue press is the only way to reach Q7.
    for (int i = 2; i <= 6; ++i) {
        QVERIFY(fixture.backend.question().contains(QString("Q%1").arg(i)));
        QTest::keyClick(window, Qt::Key_Space);
        QVERIFY(waitForShowingAnswer(fixture, true));
        QTest::keyClick(window, Qt::Key_2);
        QVERIFY(waitForReviewed(fixture, i));
        if (i < 6)
            QVERIFY(waitForQuestionContains(fixture, QStringLiteral("Q%1").arg(i + 1)));
        else
            QVERIFY(waitForHasCard(fixture, false));
    }
    QVERIFY(!fixture.backend.hasCard());
    QCOMPARE(reviewButtonLabel(fixture), QStringLiteral("Add 5"));
    QTest::keyClick(window, Qt::Key_R);
    QVERIFY(waitForQuestionContains(fixture, QStringLiteral("Q7")));
    QVERIFY(waitForHasCard(fixture, true));

    QTest::keyClick(window, Qt::Key_Space);
    QVERIFY(waitForShowingAnswer(fixture, true));
    QTest::keyClick(window, Qt::Key_2);
    QVERIFY(waitForReviewed(fixture, 7));
    QVERIFY(waitForHasCard(fixture, false));
    QCOMPARE(reviewButtonLabel(fixture), QStringLiteral("Review"));
    QTest::keyClick(window, Qt::Key_R);
    QVERIFY(waitForHasCard(fixture, false));
    QVERIFY(waitForReviewButtonLabel(fixture, QStringLiteral("Review")));
}

void TestBackend::qmlReviewActionPresentsPendingRepeatFirst() {
    ScopedEnv delay("OMACARDS_AGAIN_DELAY_MS", "2000");
    StudyViewFixture fixture;
    QVERIFY(fixture.initialize());
    QVERIFY(fixture.createDeck());
    for (int i = 1; i <= 3; ++i)
        QVERIFY(fixture.createCard(QString("Q%1").arg(i), "A", "basic", {}));
    fixture.selectDeck();
    fixture.backend.setNewCardAllowance(1);
    QVERIFY(waitForCardCountAtLeast(fixture.backend, 3));
    QVERIFY(fixture.loadWindow());
    auto *window = fixture.window();
    QVERIFY(window);
    QVERIFY(fixture.enterStudy(QStringLiteral("review")));
    QVERIFY(fixture.backend.question().contains(QStringLiteral("Q1")));

    QTest::keyClick(window, Qt::Key_Space);
    QVERIFY(waitForShowingAnswer(fixture, true));
    QTest::keyClick(window, Qt::Key_1);
    QVERIFY(waitForReviewed(fixture, 1));
    QVERIFY(waitForHasCard(fixture, true));
    QVERIFY(waitForQuestionContains(fixture, QStringLiteral("Q1")));
    // The only queued card was rated Again: it returns at once, and R is not
    // needed to pull it out of a waiting screen.
    QVERIFY(fixture.backend.hasCard());
    QVERIFY(fixture.backend.question().contains(QStringLiteral("Q1")));
    QVERIFY(!fixture.backend.status().contains(QStringLiteral("moment")));
    QVERIFY(waitForReviewButtonLabel(fixture, QStringLiteral("Review")));
    const int reviewedBefore = fixture.backend.reviewed();

    QTest::keyClick(window, Qt::Key_Space);
    QVERIFY(waitForShowingAnswer(fixture, true));
    QTest::keyClick(window, Qt::Key_2);
    QVERIFY(waitForReviewed(fixture, reviewedBefore + 1));
    QVERIFY(waitForHasCard(fixture, false));
    QVERIFY(waitForReviewButtonLabel(fixture, QStringLiteral("Add 5")));

    // Issue 181's Add 5 path still owns the empty Review queue: R adds
    // session-only New cards without leaving Study.
    QTest::keyClick(window, Qt::Key_R);
    QVERIFY(waitForQuestionContains(fixture, QStringLiteral("Q2")));
    QVERIFY(waitForHasCard(fixture, true));
}

void TestBackend::qmlEndStateHasNoWaitingScreen() {
    ScopedEnv delay("OMACARDS_AGAIN_DELAY_MS", "2000");
    StudyViewFixture fixture;
    QVERIFY(fixture.initialize());
    QVERIFY(fixture.createDeck());
    QVERIFY(fixture.createCard(QStringLiteral("Q1"), QStringLiteral("A1"), QStringLiteral("basic"), {}));
    fixture.selectDeck();
    QVERIFY(waitForCardCountAtLeast(fixture.backend, 1));
    QVERIFY(fixture.loadWindow());
    auto *window = fixture.window();
    QVERIFY(window);
    QVERIFY(fixture.enterStudy(QStringLiteral("review")));
    QVERIFY(fixture.backend.question().contains(QStringLiteral("Q1")));

    QTest::keyClick(window, Qt::Key_Space);
    QVERIFY(waitForShowingAnswer(fixture, true));
    QTest::keyClick(window, Qt::Key_1);
    QVERIFY(waitForReviewed(fixture, 1));
    QVERIFY(waitForHasCard(fixture, true));
    QVERIFY(waitForQuestionContains(fixture, QStringLiteral("Q1")));
    QVERIFY(fixture.backend.hasCard()); // the repeat is on screen, not pending a wait
    QVERIFY(fixture.backend.question().contains(QStringLiteral("Q1")));

    QTest::keyClick(window, Qt::Key_Space);
    QVERIFY(waitForShowingAnswer(fixture, true));
    QTest::keyClick(window, Qt::Key_2);
    QVERIFY(waitForReviewed(fixture, 2));
    QVERIFY(waitForHasCard(fixture, false));
    QVERIFY(waitForStudyEmptyText(fixture, QStringLiteral("All caught up.")));
    QVERIFY(fixture.backend.status().contains(QStringLiteral("All caught up")));

    const QStringList texts = studyEmptyTexts(fixture);
    QVERIFY(texts.contains(QStringLiteral("All caught up.")));
    const QString emptyHint = "Nothing is waiting in this deck. Add a card, import a file, "
                              "or keep the material warm with cram.";
    QVERIFY(texts.contains(emptyHint));
    QVERIFY(texts.contains(QStringLiteral("Cram this deck")));
    QVERIFY(texts.contains(QStringLiteral("Back home")));
    for (const QString &text : texts) {
        QVERIFY(!text.contains(QStringLiteral("One more try")));
        QVERIFY(!text.contains(QStringLiteral("coming back shortly")));
    }
}

void TestBackend::backendKeepsPendingRepeatInSameSession() {
    QTemporaryDir dir;
    ScopedEnv delay("OMACARDS_AGAIN_DELAY_MS", "5");
    {
        Backend backend(dir.path(), dir.filePath("state.db"));
        QString error;
        QVERIFY(backend.initialize(&error));
        QVERIFY(backend.createDeck("Repeats", &error));
        QVERIFY(backend.createCard("Repeats", "Q1", "A1", "basic", {}, &error));
        QVERIFY(backend.createCard("Repeats", "Q2", "A2", "basic", {}, &error));
        backend.selectDeck("Repeats");
        QVERIFY(backend.question().contains("Q1"));

        backend.reveal();
        backend.rate(1); // Again: Q1 waits, Q2 is shown next.
        QVERIFY(backend.hasCard());
        QVERIFY(backend.question().contains("Q2"));

        backend.reveal();
        backend.rate(3); // Good: the Pending Q1 is presented at once.
        QVERIFY(backend.hasCard());
        QVERIFY(backend.question().contains("Q1"));
        QVERIFY(!backend.status().contains(QStringLiteral("moment")));

        const QVariantList cards = backend.cardList();
        QVariantMap againCard;
        for (const QVariant &entry : cards) {
            const QVariantMap map = entry.toMap();
            if (map.value("question").toString() == "Q1")
                againCard = map;
        }
        QVERIFY(!againCard.isEmpty());
        QCOMPARE(againCard.value("reps").toInt(), 1);
        QVERIFY(againCard.value("due").toLongLong() > QDateTime::currentMSecsSinceEpoch());

        backend.reveal();
        backend.rate(3);
        QVERIFY(!backend.hasCard());
    }
}

void TestBackend::unreadableDeckKeepsSchedulingState() {
    QTemporaryDir dir;
    const QString database = dir.filePath("state.db");
    const QString deckPath = QDir(dir.path()).filePath("Keep.txt");
    {
        Backend backend(dir.path(), database);
        QString error;
        QVERIFY(backend.initialize(&error));
        QVERIFY(backend.createDeck("Keep", &error));
        QVERIFY(backend.createCard("Keep", "Q1", "A1", "basic", {}, &error));
        backend.selectDeck("Keep");
        backend.reveal();
        backend.rate(3);

        Store store(database);
        QVERIFY(store.open(&error));
        const QString cardId = backend.cardList().first().toMap().value("id").toString();
        QVERIFY(store.states().contains(cardId));

        QVERIFY(QFile::setPermissions(deckPath, QFile::Permissions{}));
        if (QFileInfo(deckPath).isReadable()) {
            QFile::setPermissions(deckPath, QFile::ReadOwner | QFile::WriteOwner);
            QSKIP("file permissions are ignored for this user");
        }
        backend.refresh();
        QVERIFY2(store.states().contains(cardId), "an unreadable deck must not erase its FSRS state");
        QFile::setPermissions(deckPath, QFile::ReadOwner | QFile::WriteOwner);
    }
}

void TestBackend::failedCardWriteDoesNotMutateBackend() {
    QTemporaryDir dir;
    {
        Backend backend(dir.path(), dir.filePath("state.db"));
        QString error;
        QVERIFY(backend.initialize(&error));
        QVERIFY(backend.createDeck("Files", &error));
        QVERIFY(backend.createCard("Files", "Q1", "A1", "basic", {}, &error));
        QCOMPARE(backend.cardList().size(), 1);

        QVERIFY(QFile::setPermissions(dir.path(), QFile::ReadOwner | QFile::ExeOwner));
        if (QFileInfo(dir.path()).isWritable()) {
            QFile::setPermissions(dir.path(), QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
            QSKIP("directory permissions are ignored for this user");
        }
        QVERIFY(!backend.createCard("Files", "Q2", "A2", "basic", {}, &error));
        QVERIFY(!error.isEmpty());
        QCOMPARE(backend.cardList().size(), 1);
        QVERIFY(backend.question().contains("Q1"));
        QFile::setPermissions(dir.path(), QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
    }
}

void TestBackend::unreadableStateDoesNotTreatEveryCardAsNew() {
    QTemporaryDir dir;
    const QString database = dir.filePath("state.db");
    Backend backend(dir.path(), database);
    QString error;
    QVERIFY(backend.initialize(&error));
    QVERIFY(backend.createDeck("Deck", &error));
    QVERIFY(backend.createCard("Deck", "Q1", "A1", "basic", {}, &error));
    QCOMPARE(backend.newCount(), 1);

    // Simulate a failed query after startup (schema drift, damaged DB).
    QSqlDatabase db = QSqlDatabase::addDatabase("QSQLITE", "omacards-unreadable-test");
    db.setDatabaseName(database);
    QVERIFY(db.open());
    QSqlQuery query(db);
    QVERIFY(query.exec("DROP TABLE cards"));
    query.finish();
    db.close();
    db = QSqlDatabase();
    QSqlDatabase::removeDatabase("omacards-unreadable-test");

    backend.refresh();
    QCOMPARE(backend.totalCards(), 1);
    QCOMPARE(backend.counts(CountScope::allDecks()).dueNow(), 0);
    QCOMPARE(backend.newCount(), 0);
    QCOMPARE(backend.dueCount(), 0);
    QVERIFY(!backend.hasCard());
}

void TestBackend::deckCountsMatchLibrarySummaries() {
    QTemporaryDir dir;
    Backend backend(dir.path(), dir.filePath("state.db"));
    QString error;
    QVERIFY(backend.initialize(&error));
    QVERIFY(backend.createDeck("First", &error));
    for (int i = 0; i < 2; ++i)
        QVERIFY(backend.createCard("First", QString("F%1").arg(i), "a", "basic", {}, &error));
    QVERIFY(backend.createDeck("Second", &error));
    for (int i = 0; i < 2; ++i)
        QVERIFY(backend.createCard("Second", QString("S%1").arg(i), "b", "basic", {}, &error));

    backend.setNewCardAllowance(3);
    backend.selectDeck("Second");
    const QVariantList summaries = backend.deckSummaries();
    QCOMPARE(summaries.at(0).toMap().value("new").toInt(), 2);
    QCOMPARE(summaries.at(1).toMap().value("new").toInt(), 2);
    QCOMPARE(backend.deckNew(), 2);
    QCOMPARE(backend.deckDue(), 2);
    QCOMPARE(backend.newCount(), 2);
    QCOMPARE(backend.counts(CountScope::allDecks()).dueNow(), 4); // two New cards left in each Deck
}

void TestBackend::deckCreationRejectsSanitizedPathCollision() {
    QTemporaryDir dir;
    Backend backend(dir.path(), dir.filePath("state.db"));
    QString error;
    QVERIFY(backend.initialize(&error));
    QVERIFY(backend.createDeck("A/B", &error));
    QVERIFY(!backend.createDeck("A-B", &error));
    QCOMPARE(backend.decks().size(), 1);
    QCOMPARE(backend.decks().first(), QString("A/B"));
}

void TestBackend::refreshKeepsPendingAgainRepeat() {
    QTemporaryDir dir;
    ScopedEnv delay("OMACARDS_AGAIN_DELAY_MS", "50");
    {
        Backend backend(dir.path(), dir.filePath("state.db"));
        QString error;
        QVERIFY(backend.initialize(&error));
        QVERIFY(backend.createDeck("Repeats", &error));
        QVERIFY(backend.createCard("Repeats", "Q1", "A1", "basic", {}, &error));
        QVERIFY(backend.createCard("Repeats", "Q2", "A2", "basic", {}, &error));
        backend.selectDeck("Repeats");
        backend.reveal();
        backend.rate(1);
        QVERIFY(backend.question().contains("Q2"));

        backend.refresh(); // same path the file watcher uses
        QVERIFY(backend.question().contains("Q2"));
        backend.reveal();
        backend.rate(3);
        QTRY_VERIFY_WITH_TIMEOUT(backend.question().contains("Q1"), 2000);
    }
}

void TestBackend::deckSwitchStartsFreshSession() {
    QTemporaryDir dir;
    ScopedEnv delay("OMACARDS_AGAIN_DELAY_MS", "25");
    {
        Backend backend(dir.path(), dir.filePath("state.db"));
        QString error;
        QVERIFY(backend.initialize(&error));
        QVERIFY(backend.createDeck("First", &error));
        QVERIFY(backend.createCard("First", "Q1", "A1", "basic", {}, &error));
        QVERIFY(backend.createCard("First", "Q2", "A2", "basic", {}, &error));
        QVERIFY(backend.createDeck("Second", &error));
        QVERIFY(backend.createCard("Second", "Q3", "A3", "basic", {}, &error));

        backend.selectDeck("First");
        backend.reveal();
        backend.rate(1); // Q1 waits; Q2 is current.
        QVERIFY(backend.question().contains("Q2"));

        backend.selectDeck("Second");
        QVERIFY(backend.question().contains("Q3"));
        backend.selectDeck("First");
        // Switching back starts over: the Pending repeat and the counters from
        // the old Study session do not follow the learner to the new one.
        const QString freshQuestion = backend.question();
        QVERIFY(!freshQuestion.isEmpty());
        QCOMPARE(backend.reviewed(), 0);
        QCOMPARE(backend.good(), 0);
        QTest::qWait(10); // the old 5 ms repeat would have fired by now
        QCOMPARE(backend.question(), freshQuestion);
    }
}

void TestBackend::deckSwitchKeepsModeAndResetsLeitnerBox() {
    QTemporaryDir dir;
    Backend backend(dir.path(), dir.filePath("state.db"));
    QString error;
    QVERIFY(backend.initialize(&error));
    QVERIFY(backend.createDeck("First", &error));
    QVERIFY(backend.createCard("First", "Q1", "A1", "basic", {}, &error));
    QVERIFY(backend.createDeck("Second", &error));
    QVERIFY(backend.createCard("Second", "Q3", "A3", "basic", {}, &error));

    backend.selectDeck("First");
    backend.setMode("cram");
    backend.reveal();
    backend.rate(3);
    QCOMPARE(backend.currentLeitnerBox(), 2);
    QCOMPARE(backend.reviewed(), 1);

    backend.selectDeck("Second");
    QCOMPARE(backend.mode(), QString("cram"));
    QCOMPARE(backend.currentLeitnerBox(), 1);
    QCOMPARE(backend.reviewed(), 0);
    QVERIFY(backend.question().contains("Q3"));
}

void TestBackend::setMathColorsNotifiesColorChange() {
    QTemporaryDir dir;
    Backend backend(dir.path(), dir.filePath("state.db"));
    QString error;
    QVERIFY(backend.initialize(&error));
    QVERIFY(backend.createDeck("Math", &error));
    QVERIFY(backend.createCard("Math", "What is \\(x^2\\)?", "A", "basic", {}, &error));
    backend.selectDeck("Math");
    QVERIFY(backend.hasCard());
    QVERIFY(!backend.question().isEmpty());

    int cardChanges = 0;
    QObject::connect(&backend, &Backend::cardChanged, &backend, [&cardChanges] { ++cardChanges; });
    backend.setMathColors("#112233", "#445566");
    QCOMPARE(cardChanges, 1);
    backend.setMathColors("#112233", "#445566"); // unchanged colors are a no-op
    QCOMPARE(cardChanges, 1);
    backend.setMathColors("#000000", "#000000");
    QCOMPARE(cardChanges, 2);
}

void TestBackend::statsSummaryKeepsContract() {
    QTemporaryDir dir;
    Backend backend(dir.path(), dir.filePath("state.db"));
    QString error;
    QVERIFY(backend.initialize(&error));
    QVERIFY(backend.createDeck("Stats", &error));
    QVERIFY(backend.createCard("Stats", "Q1", "A1", "basic", {}, &error));
    backend.selectDeck("Stats");
    backend.reveal();
    backend.rate(3);

    const QVariantMap summary = backend.statsSummary();
    QStringList keys = summary.keys();
    keys.sort();
    QStringList expected{"accuracy",
                         "cards",
                         "dayStartHour",
                         "decks",
                         "due",
                         "newAvailable",
                         "newCardAllowance",
                         "newCardsOnStudyDay",
                         "retention",
                         "sessionGood",
                         "sessionReviewed",
                         "streak",
                         "studyDayRatings",
                         "studyDayGood",
                         "totalRatings"};
    expected.sort();
    QCOMPARE(keys, expected);
    QCOMPARE(summary.value("cards").toInt(), backend.totalCards());
    QCOMPARE(summary.value("decks").toInt(), backend.decks().size());
    QCOMPARE(summary.value("due").toInt(), backend.dueCount());
    QCOMPARE(summary.value("sessionReviewed").toInt(), backend.reviewed());
    QCOMPARE(summary.value("sessionGood").toInt(), backend.good());
    QCOMPARE(backend.reviewSummary().total, 1); // one GUI rating appends one review
    QCOMPARE(summary.value("studyDayGood").toInt(), 1);
}

void TestBackend::setModeBoundarySemantics() {
    QTemporaryDir dir;
    Backend backend(dir.path(), dir.filePath("state.db"));
    QString error;
    QVERIFY(backend.initialize(&error));
    QVERIFY(backend.createDeck("Modes", &error));
    QVERIFY(backend.createCard("Modes", "Q1", "A1", "basic", {}, &error));
    QVERIFY(backend.createCard("Modes", "Q2", "A2", "basic", {}, &error));
    QVERIFY(backend.createCard("Modes", "Q3", "A3", "basic", {}, &error));
    backend.selectDeck("Modes");
    QVERIFY(backend.hasCard());
    QCOMPARE(backend.mode(), QString("review"));

    QSignalSpy modeChanged(&backend, &Backend::modeChanged);
    QSignalSpy statsChanged(&backend, &Backend::statsChanged);
    QSignalSpy cardChanged(&backend, &Backend::cardChanged);
    QStringList order;
    QObject::connect(&backend, &Backend::modeChanged, &backend, [&order] { order << QStringLiteral("mode"); });
    QObject::connect(&backend, &Backend::statsChanged, &backend, [&order] { order << QStringLiteral("stats"); });

    // Unknown text normalizes to review, but the raw argument differs from the
    // canonical mode, so both boundaries run: the session resets counters and
    // emits modeChanged before statsChanged, then the facade rebuilds.
    backend.reveal();
    QVERIFY(backend.showingAnswer());
    backend.rate(3);
    QCOMPARE(backend.reviewed(), 1);
    modeChanged.clear();
    statsChanged.clear();
    cardChanged.clear();
    order.clear();
    backend.setMode("banana");
    QCOMPARE(backend.mode(), QString("review"));
    QCOMPARE(backend.reviewed(), 0);
    QCOMPARE(backend.good(), 0);
    QCOMPARE(modeChanged.count(), 1);
    QVERIFY(statsChanged.count() >= 1);
    QVERIFY(cardChanged.count() >= 1);
    QVERIFY(!backend.showingAnswer()); // rebuild re-presented the card
    QCOMPARE(order.first(), QStringLiteral("mode"));
    QVERIFY(order.contains(QStringLiteral("stats")));

    backend.reveal();
    backend.rate(3);
    QCOMPARE(backend.reviewed(), 1);
    modeChanged.clear();
    statsChanged.clear();
    cardChanged.clear();
    order.clear();
    backend.setMode("CRAM");
    QCOMPARE(backend.mode(), QString("review"));
    QCOMPARE(backend.reviewed(), 0);
    QCOMPARE(backend.good(), 0);
    QCOMPARE(modeChanged.count(), 1);
    QVERIFY(statsChanged.count() >= 1);
    QVERIFY(cardChanged.count() >= 1);
    QVERIFY(!backend.showingAnswer());
    QCOMPARE(order.first(), QStringLiteral("mode"));

    // Canonical input in the current mode is a complete no-op.
    modeChanged.clear();
    statsChanged.clear();
    cardChanged.clear();
    order.clear();
    backend.setMode("review");
    QCOMPARE(modeChanged.count(), 0);
    QCOMPARE(statsChanged.count(), 0);
    QCOMPARE(cardChanged.count(), 0);
    QVERIFY(order.isEmpty());

    // A real switch resets the session counters and emits modeChanged first.
    backend.reveal();
    backend.rate(3);
    QCOMPARE(backend.reviewed(), 1);
    QCOMPARE(backend.good(), 1);
    modeChanged.clear();
    statsChanged.clear();
    order.clear();
    backend.setMode("cram");
    QCOMPARE(backend.mode(), QString("cram"));
    QCOMPARE(backend.reviewed(), 0);
    QCOMPARE(backend.good(), 0);
    QCOMPARE(modeChanged.count(), 1);
    QVERIFY(statsChanged.count() >= 1);
    QVERIFY(order.size() >= 2);
    QCOMPARE(order.at(0), QStringLiteral("mode"));
    QCOMPARE(order.at(1), QStringLiteral("stats"));
}

void TestBackend::modeSwitchStopsRepeatTimerAndClearsPending() {
    QTemporaryDir dir;
    ScopedEnv delay("OMACARDS_AGAIN_DELAY_MS", "5");
    {
        // Keep deck files out of the state-db directory so a SQLite write
        // cannot trigger the deck watcher's debounced reload mid-test. Create
        // it first so initialize() does not seed the two-card Welcome deck.
        const QString decksDir = dir.filePath("decks");
        QVERIFY(QDir().mkpath(decksDir));
        Backend backend(decksDir, dir.filePath("state.db"));
        QString error;
        QVERIFY(backend.initialize(&error));
        QVERIFY(backend.createDeck("Atomic", &error));
        QVERIFY(backend.createCard("Atomic", "Q1", "A1", "basic", {}, &error));
        QVERIFY(backend.createCard("Atomic", "Q2", "A2", "basic", {}, &error));
        backend.selectDeck("Atomic");

        backend.reveal();
        backend.rate(1); // Again: Q1 Pending, Q2 presented
        QVERIFY(backend.question().contains("Q2"));
        QCOMPARE(backend.dueCount(), 2);

        // Backend no longer pairs setMode() with rebuild(); the switch alone
        // stops the timer, drops the Pending repeat and presents the new queue.
        backend.setMode("cram");
        QCOMPARE(backend.mode(), QString("cram"));
        QCOMPARE(backend.reviewed(), 0);
        QCOMPARE(backend.good(), 0);
        QVERIFY(!backend.status().contains(QStringLiteral("moment")));
        QCOMPARE(backend.dueCount(), 1);
        QVERIFY(backend.hasCard());
        QVERIFY(backend.status().contains("Cram"));

        QSignalSpy cardSpy(&backend, &Backend::cardChanged);
        const QString cramCard = backend.currentCardId();
        // The pending pool is empty after the switch, so a stale Review timer
        // has nothing to present. The wait stays short: a math render also
        // emits cardChanged, and the Review delay is 200 ms so it cannot fire
        // here (a 5 ms delay raced once #194 let an available repeat compete).
        QTest::qWait(10);
        QCOMPARE(cardSpy.count(), 0);
        QCOMPARE(backend.currentCardId(), cramCard);
    }
}

void TestBackend::qmlCramInjectedOrderPresentsExactNextFlashcard() {
    StudyViewFixture fixture([](const QVector<Card> &cards) { return cards; });
    QVERIFY(fixture.initialize());
    QVERIFY(fixture.createDeck());
    QVERIFY(fixture.createCard("Alpha", "A"));
    QVERIFY(fixture.createCard("Bravo", "B"));
    QVERIFY(fixture.createCard("Charlie", "C"));
    fixture.selectDeck();

    QVERIFY(fixture.loadWindow());
    QVERIFY(fixture.enterStudy(QStringLiteral("cram")));

    const QVector<Card> deckCards = fixture.backend.searchCards({}, QStringLiteral("Study"));
    QCOMPARE(deckCards.size(), 3);
    QCOMPARE(fixture.backend.mode(), QStringLiteral("cram"));
    QVERIFY(fixture.backend.status().contains(QStringLiteral("Cram")));
    QCOMPARE(fixture.backend.currentCardId(), deckCards.at(0).id);

    const auto rateGood = [&fixture] {
        const int reviewedBefore = fixture.backend.reviewed();
        QTest::keyClick(fixture.window(), Qt::Key_Space);
        QVERIFY(waitForShowingAnswer(fixture, true));
        QTest::keyClick(fixture.window(), Qt::Key_2);
        QVERIFY(waitForReviewed(fixture, reviewedBefore + 1));
    };
    rateGood();
    QCOMPARE(fixture.backend.currentCardId(), deckCards.at(1).id);
    rateGood();
    QCOMPARE(fixture.backend.currentCardId(), deckCards.at(2).id);
    rateGood();
    QCOMPARE(fixture.backend.currentCardId(), deckCards.at(0).id);
}

void TestBackend::invalidRatingsAreNoOps() {
    QTemporaryDir dir;
    Backend backend(dir.path(), dir.filePath("state.db"));
    QString error;
    QVERIFY(backend.initialize(&error));
    QVERIFY(backend.createDeck("Ratings", &error));
    QVERIFY(backend.createCard("Ratings", "Q1", "A1", "basic", {}, &error));
    backend.selectDeck("Ratings");
    QVERIFY(backend.hasCard());

    QSignalSpy statsChanged(&backend, &Backend::statsChanged);
    QSignalSpy cardChanged(&backend, &Backend::cardChanged);
    QSignalSpy statusChanged(&backend, &Backend::statusChanged);
    QSignalSpy decksChanged(&backend, &Backend::decksChanged);
    const QString status = backend.status();
    for (int rating : {0, 2, 4}) {
        backend.rate(rating);
        QCOMPARE(backend.reviewed(), 0);
        QCOMPARE(backend.good(), 0);
        QCOMPARE(backend.status(), status);
    }
    QCOMPARE(statsChanged.count(), 0);
    QCOMPARE(cardChanged.count(), 0);
    QCOMPARE(statusChanged.count(), 0);
    QCOMPARE(decksChanged.count(), 0);

    QTemporaryDir emptyRoot;
    Backend empty(emptyRoot.path(), emptyRoot.filePath("state.db"));
    QVERIFY(empty.initialize(&error));
    QVERIFY(!empty.hasCard());
    QSignalSpy emptyStats(&empty, &Backend::statsChanged);
    QSignalSpy emptyCards(&empty, &Backend::cardChanged);
    empty.rate(3);
    QCOMPARE(empty.reviewed(), 0);
    QCOMPARE(emptyStats.count(), 0);
    QCOMPARE(emptyCards.count(), 0);
}

void TestBackend::settingsClampAndPersist() {
    QTemporaryDir dir;
    const QString database = dir.filePath("state.db");
    {
        Backend backend(dir.path(), database);
        QString error;
        QVERIFY(backend.initialize(&error));
        QSignalSpy changed(&backend, &Backend::settingsChanged);

        backend.setNewCardAllowance(-5);
        QCOMPARE(backend.newCardAllowance(), 0);
        QCOMPARE(changed.count(), 1);
        backend.setNewCardAllowance(10000);
        QCOMPARE(backend.newCardAllowance(), Config::kMaxNewPerDay);
        QCOMPARE(changed.count(), 2);

        backend.setDesiredRetention(0.1);
        QCOMPARE(backend.desiredRetention(), Config::kMinRetention);
        QCOMPARE(changed.count(), 3);
        backend.setDesiredRetention(2.0);
        QCOMPARE(backend.desiredRetention(), Config::kMaxRetention);
        QCOMPARE(changed.count(), 4);

        backend.setDayStartHour(12);
        QCOMPARE(changed.count(), 5);
        backend.setDayStartHour(-3);
        QCOMPARE(backend.dayStartHour(), 0);
        QCOMPARE(changed.count(), 6);
        backend.setDayStartHour(99);
        QCOMPARE(backend.dayStartHour(), Config::kMaxDayStartHour);
        QCOMPARE(changed.count(), 7);
    }
    {
        Backend reopened(dir.path(), database);
        QString error;
        QVERIFY(reopened.initialize(&error));
        QCOMPARE(reopened.newCardAllowance(), Config::kMaxNewPerDay);
        QCOMPARE(reopened.desiredRetention(), Config::kMaxRetention);
        QCOMPARE(reopened.dayStartHour(), Config::kMaxDayStartHour);
    }

    QTemporaryDir rawDir;
    const QString rawDatabase = rawDir.filePath("state.db");
    {
        Store store(rawDatabase);
        QString error;
        QVERIFY(store.open(&error));
        QVERIFY(store.setSetting("new_card_allowance", "100000"));
        QVERIFY(store.setSetting("desired_retention", "7.5"));
        QVERIFY(store.setSetting("day_start_hour", "77"));
    }
    Backend clamped(rawDir.path(), rawDatabase);
    QString error;
    QVERIFY(clamped.initialize(&error));
    QCOMPARE(clamped.newCardAllowance(), Config::kMaxNewPerDay);
    QCOMPARE(clamped.desiredRetention(), Config::kMaxRetention);
    QCOMPARE(clamped.dayStartHour(), Config::kMaxDayStartHour);
}

void TestBackend::legacyAllowanceSettingMigratesAndMirrorsWrites() {
    QTemporaryDir dir;
    const QString database = dir.filePath("state.db");
    const QString connection = QStringLiteral("omacards-backend-allowance-setup");
    {
        QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
        db.setDatabaseName(database);
        QVERIFY(db.open());
        QSqlQuery query(db);
        QVERIFY(query.exec(QStringLiteral("CREATE TABLE settings (key TEXT PRIMARY KEY, value TEXT NOT NULL)")));
        QVERIFY(query.exec(QStringLiteral("INSERT INTO settings (key, value) VALUES ('new_per_day', '4')")));
        db.close();
        db = QSqlDatabase();
    }
    QSqlDatabase::removeDatabase(connection);

    Backend backend(dir.path(), database);
    QString error;
    QVERIFY(backend.initialize(&error));
    QCOMPARE(backend.newCardAllowance(), 4);

    backend.setNewCardAllowance(6);
    {
        Store reader(database);
        QVERIFY(reader.open(&error));
        QCOMPARE(reader.setting(QStringLiteral("new_card_allowance")), QStringLiteral("6"));
        QCOMPARE(reader.setting(QStringLiteral("new_per_day")), QStringLiteral("6"));
    }
    Backend reopened(dir.path(), database);
    QVERIFY(reopened.initialize(&error));
    QCOMPARE(reopened.newCardAllowance(), 6);
}

void TestBackend::signalContractsForRefreshAndNavigation() {
    QTemporaryDir dir;
    Backend backend(dir.path(), dir.filePath("state.db"));
    QString error;
    QVERIFY(backend.initialize(&error));
    QVERIFY(backend.createDeck("Nav", &error));
    QVERIFY(backend.createCard("Nav", "Q1", "A1", "basic", {}, &error));
    backend.selectDeck("Nav");

    QSignalSpy decks(&backend, &Backend::decksChanged);
    QSignalSpy current(&backend, &Backend::currentDeckChanged);
    QSignalSpy cards(&backend, &Backend::cardsChanged);
    QSignalSpy filter(&backend, &Backend::cardFilterChanged);

    backend.refresh();
    QCOMPARE(decks.count(), 1);
    QCOMPARE(current.count(), 1);
    QCOMPARE(cards.count(), 1);

    decks.clear();
    current.clear();
    cards.clear();
    backend.selectDeck("");
    backend.selectDeck("NoSuchDeck");
    QCOMPARE(decks.count(), 0);
    QCOMPARE(current.count(), 0);
    QCOMPARE(cards.count(), 0);

    backend.setCardFilter("Q1");
    QCOMPARE(filter.count(), 1);
    QCOMPARE(cards.count(), 1);
    filter.clear();
    cards.clear();
    backend.setCardFilter("Q1");
    QCOMPARE(filter.count(), 0);
    QCOMPARE(cards.count(), 0);

    QTemporaryDir emptyRoot;
    Backend empty(emptyRoot.path(), emptyRoot.filePath("state.db"));
    QVERIFY(empty.initialize(&error));
    QSignalSpy status(&empty, &Backend::statusChanged);
    QVERIFY(!empty.canUndo());
    QVERIFY(!empty.canRedo());
    empty.undo();
    QCOMPARE(empty.status(), QString("Nothing to undo"));
    QCOMPARE(status.count(), 1);
    empty.redo();
    QCOMPARE(empty.status(), QString("Nothing to redo"));
    QCOMPARE(status.count(), 2);
}

void TestBackend::modifyCardInvalidTypeNormalizesToBasic() {
    QTemporaryDir dir;
    Backend backend(dir.path(), dir.filePath("state.db"));
    QString error;
    QVERIFY(backend.initialize(&error));
    QVERIFY(backend.createDeck("Types", &error));
    QVERIFY(backend.createCard("Types", "Q", "A", "basic", {}, &error));
    const QString id = backend.allDecks().first().cards.first().id;
    QString finalId;
    QVERIFY(backend.modifyCard("Types", id, "Q", "A", "not-a-type", {}, &error, &finalId));
    QVERIFY(error.isEmpty());
    QVERIFY(!finalId.isEmpty());
    QCOMPARE(backend.allDecks().first().cards.first().type.kind, CardType::Basic);

    QVERIFY(backend.modifyCard("Types", finalId, "Q {{c1::blank}}", "A", "cloze", {}, &error, &finalId));
    QCOMPARE(backend.allDecks().first().cards.first().type.kind, CardType::Cloze);
}

void TestBackend::deckSummariesAndSearchFilterByDeck() {
    QTemporaryDir dir;
    Backend backend(dir.path(), dir.filePath("state.db"));
    QString error;
    QVERIFY(backend.initialize(&error));
    QVERIFY(backend.createDeck("Alpha", &error));
    QVERIFY(backend.createCard("Alpha", "alpha question", "one", "basic", {}, &error));
    QVERIFY(backend.createCard("Alpha", "other card", "two", "basic", {}, &error));
    QVERIFY(backend.createDeck("Beta", &error));
    QVERIFY(backend.createCard("Beta", "beta question", "three", "basic", {}, &error));

    backend.selectDeck("Alpha");
    QVariantList summaries = backend.deckSummaries();
    QCOMPARE(summaries.size(), 2);
    QVERIFY(summaries.at(0).toMap().value("isCurrent").toBool());
    QVERIFY(!summaries.at(1).toMap().value("isCurrent").toBool());

    backend.selectDeck("Beta");
    summaries = backend.deckSummaries();
    QVERIFY(!summaries.at(0).toMap().value("isCurrent").toBool());
    QVERIFY(summaries.at(1).toMap().value("isCurrent").toBool());

    QCOMPARE(backend.counts(CountScope::deck("Alpha")).dueNow(), 2);
    QCOMPARE(backend.counts(CountScope::deck("Beta")).dueNow(), 1);
    QCOMPARE(backend.counts(CountScope::allDecks()).dueNow(), 3);

    QCOMPARE(backend.searchCards("question").size(), 2);
    QCOMPARE(backend.searchCards("question", "Alpha").size(), 1);
    QCOMPARE(backend.searchCards("").size(), 3);
    QCOMPARE(backend.searchCards("", "Beta").size(), 1);

    // The selector reorders the same summaries; the Library list keeps file order.
    const auto namesOf = [](const QVariantList &entries) {
        QStringList names;
        for (const QVariant &entry : entries)
            names << entry.toMap().value("name").toString();
        return names;
    };
    QCOMPARE(namesOf(backend.deckSummaries()), QStringList({"Alpha", "Beta"}));
    QCOMPARE(namesOf(backend.deckSelector()), QStringList({"Beta", "Alpha"}));
    const QVariantMap first = backend.deckSelector().first().toMap();
    QCOMPARE(first.value("cards").toInt(), 1);
    QCOMPARE(first.value("due").toInt(), 0); // a New card is not Due by day
}

void TestBackend::currentDeckAndRecencyPersistAcrossBackends() {
    QTemporaryDir dir;
    const QString database = dir.filePath("state.db");
    {
        Backend backend(dir.path(), database);
        QString error;
        QVERIFY(backend.initialize(&error));
        QVERIFY(backend.createDeck("Alpha", &error));
        QVERIFY(backend.createCard("Alpha", "Q1", "A1", "basic", {}, &error));
        QVERIFY(backend.createDeck("Beta", &error));
        QVERIFY(backend.createCard("Beta", "Q2", "A2", "basic", {}, &error));

        // Gamma is added behind the Backend so it has no last-studied record.
        const QString gamma = dir.filePath("Gamma.txt");
        QVERIFY(TestSupport::writeFile(gamma, "# Deck: Gamma\n"));
        backend.refresh();
        QCOMPARE(backend.decks(), QStringList({"Alpha", "Beta", "Gamma"}));

        backend.selectDeck("Beta");
        backend.selectDeck("Alpha");
        const auto namesOf = [](const QVariantList &entries) {
            QStringList names;
            for (const QVariant &entry : entries)
                names << entry.toMap().value("name").toString();
            return names;
        };
        QCOMPARE(namesOf(backend.deckSelector()), QStringList({"Alpha", "Beta", "Gamma"}));
    }
    {
        Backend reopened(dir.path(), database);
        QString error;
        QVERIFY(reopened.initialize(&error));
        QCOMPARE(reopened.currentDeck(), QString("Alpha"));
        const auto namesOf = [](const QVariantList &entries) {
            QStringList names;
            for (const QVariant &entry : entries)
                names << entry.toMap().value("name").toString();
            return names;
        };
        QCOMPARE(namesOf(reopened.deckSelector()), QStringList({"Alpha", "Beta", "Gamma"}));
    }
}

void TestBackend::selectionUpdatesRecencyOnlyOnExplicitChoice() {
    QTemporaryDir dir;
    Backend backend(dir.path(), dir.filePath("state.db"));
    QString error;
    QVERIFY(backend.initialize(&error));
    QVERIFY(backend.createDeck("Alpha", &error));
    QVERIFY(backend.createCard("Alpha", "Q1", "A1", "basic", {}, &error));
    QVERIFY(backend.createDeck("Beta", &error));
    QVERIFY(backend.createCard("Beta", "Q2", "A2", "basic", {}, &error));

    const auto namesOf = [&]() {
        QStringList names;
        for (const QVariant &entry : backend.deckSelector())
            names << entry.toMap().value("name").toString();
        return names;
    };
    backend.selectDeck("Alpha");
    backend.selectDeck("Beta");
    const QStringList afterSelection{"Beta", "Alpha"};
    QCOMPARE(namesOf(), afterSelection);

    backend.setMode("cram");
    backend.reveal();
    backend.rate(3);
    backend.refresh();
    QCOMPARE(namesOf(), afterSelection);
}

void TestBackend::missingDeckFallbackPersistsAndSelectorAgrees() {
    QTemporaryDir dir;
    const QString database = dir.filePath("state.db");
    {
        Backend backend(dir.path(), database);
        QString error;
        QVERIFY(backend.initialize(&error));
        QVERIFY(backend.createDeck("Alpha", &error));
        QVERIFY(backend.createDeck("Beta", &error));
        backend.selectDeck("Beta");
        QCOMPARE(backend.currentDeck(), QString("Beta"));

        QString betaPath;
        for (const Deck &deck : backend.allDecks())
            if (deck.name == QStringLiteral("Beta"))
                betaPath = deck.path;
        QVERIFY(!betaPath.isEmpty());
        QVERIFY(QFile::remove(betaPath));
        backend.refresh();
        QCOMPARE(backend.currentDeck(), QString("Alpha"));
        QCOMPARE(backend.deckSelector().first().toMap().value("name").toString(), QString("Alpha"));
    }
    {
        Backend reopened(dir.path(), database);
        QString error;
        QVERIFY(reopened.initialize(&error));
        QCOMPARE(reopened.currentDeck(), QString("Alpha"));
    }
}

void TestBackend::emptySessionHelpersAndStatsText() {
    QTemporaryDir dir;
    Backend backend(dir.path(), dir.filePath("state.db"));
    QString error;
    QVERIFY(backend.initialize(&error));
    QVERIFY(!backend.hasCard());

    QSignalSpy cardChanged(&backend, &Backend::cardChanged);
    QSignalSpy statusChanged(&backend, &Backend::statusChanged);
    backend.reveal();
    backend.showNext();
    QCOMPARE(cardChanged.count(), 0);
    QCOMPARE(statusChanged.count(), 0);

    QSignalSpy shown(&backend, &Backend::showWindowRequested);
    backend.requestShow();
    QCOMPARE(shown.count(), 1);

    QVERIFY(backend.createDeck("Stats", &error));
    QVERIFY(backend.createCard("Stats", "Q1", "A1", "basic", {}, &error));
    backend.selectDeck("Stats");
    backend.setMode("cram");
    backend.reveal();
    backend.rate(3);
    QCOMPARE(backend.reviewed(), 1);
    QCOMPARE(backend.good(), 1);
    QCOMPARE(backend.currentLeitnerBox(), 2);
    QCOMPARE(backend.statsText(), QString("1 reviewed · 100% Good"));
}

void TestBackend::setDeckDescriptionAndQmlErrorSignals() {
    QTemporaryDir dir;
    Backend backend(dir.path(), dir.filePath("state.db"));
    QString error;
    QVERIFY(backend.initialize(&error));
    QVERIFY(backend.createDeck("Described", &error, "Original"));

    QSignalSpy decks(&backend, &Backend::decksChanged);
    QVERIFY(backend.setDeckDescription("Described", " Original "));
    QCOMPARE(decks.count(), 0);
    QVERIFY(backend.setDeckDescription("Described", "Updated"));
    QCOMPARE(decks.count(), 1);
    QCOMPARE(backend.allDecks().first().description, QString("Updated"));

    QSignalSpy errors(&backend, &Backend::errorOccurred);
    backend.newDeck("");
    QCOMPARE(errors.count(), 1);
    QVERIFY(!backend.status().isEmpty());

    QTemporaryDir emptyRoot;
    Backend empty(emptyRoot.path(), emptyRoot.filePath("state.db"));
    QVERIFY(empty.initialize(&error));
    QSignalSpy emptyErrors(&empty, &Backend::errorOccurred);
    empty.addCard("Q", "A");
    QCOMPARE(emptyErrors.count(), 1);
    QVERIFY(!empty.status().isEmpty());
}

void TestBackend::qmlStudyShowsMathPlaceholderUntilSvgArrives() {
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString bin = dir.filePath("bin");
    // normalizeCachedSvg() supersamples the root to 120px x 48px and
    // svgPixelSize() halves it again, for a 60 x 24 logical size. At the
    // question scale the finished image would be 120 x 48 if it were sized
    // from the SVG instead of the reserved box.
    const QSize svgImageSize(120, 48);
    const QString svg = QStringLiteral("<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"60px\" height=\"24px\" "
                                       "viewBox=\"0 0 60 24\"><g fill=\"rgb(0%, 0%, 0%)\"/></svg>");
    const QString release = dir.filePath("math-release");
    const QString delay = QStringLiteral("while [ ! -f \"$OMACARDS_MATH_RELEASE\" ]; do sleep 0.01; done\n");
    QVERIFY(writeFakePdfToolchain(bin, svg, delay));

    TestSupport::ScopedEnv cacheEnv("XDG_CACHE_HOME", dir.filePath("cache"));
    TestSupport::ScopedEnv releaseEnv("OMACARDS_MATH_RELEASE", release);
    PathGuard pathGuard(bin);
    StudyViewFixture fixture;
    QVERIFY(fixture.initialize());
    QVERIFY(fixture.createDeck());
    QVERIFY(fixture.createCard(QStringLiteral("What is \\(f'''(x)\\)?"), QStringLiteral("plain answer")));
    fixture.selectDeck();
    QVERIFY(fixture.loadWindow());
    QVERIFY(fixture.enterStudy(QStringLiteral("review")));

    auto *question = fixture.item(QStringLiteral("studyQuestionLabel"));
    auto *answer = fixture.item(QStringLiteral("studyAnswerLabel"));
    QVERIFY(question);
    QVERIFY(answer);
    fixture.backend.reveal();
    QVERIFY(waitForVisible(answer, true));
    QVERIFY(answer->isVisible());
    qreal previousAnswerTop = -1.0;
    int stableTops = 0;
    QVERIFY(QTest::qWaitFor(
        [&]() {
            const qreal answerTop = answer->mapRectToScene(answer->boundingRect()).top();
            stableTops = qAbs(answerTop - previousAnswerTop) < 1.0 ? stableTops + 1 : 0;
            previousAnswerTop = answerTop;
            return stableTops >= 2 && fixture.visualFacts().value(QStringLiteral("textInsideContent")).toBool();
        },
        1000));

    const QString text = question->property("text").toString();
    QVERIFY2(text.contains(QStringLiteral("<!--omacards-math:")), qPrintable(text));
    QVERIFY(!text.contains(QStringLiteral("<img src='data:image/svg+xml;base64,")));
    QVERIFY(!text.contains(QStringLiteral("font-family: monospace")));
    // The font-metric reservation must differ from the SVG's eventual size;
    // otherwise the fixture would hide the bug again.
    const QSize reserved = parsedMathImageSize(text);
    QVERIFY(!reserved.isEmpty());
    QVERIFY(reserved != svgImageSize);

    const QSizeF questionSizeBefore(question->property("contentWidth").toReal(),
                                    question->property("contentHeight").toReal());
    const qreal answerTopBefore = answer->mapRectToScene(answer->boundingRect()).top();

    QFile marker(release);
    QVERIFY(marker.open(QIODevice::WriteOnly));
    marker.write("release");
    marker.close();

    QTRY_VERIFY_WITH_TIMEOUT(!question->property("text").toString().contains(QStringLiteral("<!--omacards-math:")),
                             5000);
    const QString swapped = question->property("text").toString();
    QVERIFY(swapped.contains(QStringLiteral("<img src='data:image/svg+xml;base64,")));
    // A centered rich-text line narrower than its label misplaces inline images:
    // Qt Quick leaves the centering gap after the first image. The label is
    // sized to its content and left-aligned, while plain text stays centered.
    QCOMPARE(question->property("horizontalAlignment").toInt(), static_cast<int>(Qt::AlignLeft));
    QVERIFY(question->width() < question->parentItem()->width());
    QCOMPARE(answer->property("horizontalAlignment").toInt(), static_cast<int>(Qt::AlignHCenter));
    QVERIFY(svgFromMathHtml(swapped).contains(QStringLiteral("width=\"120px\" height=\"48px\"")));
    // The apostrophes used to close the alt attribute early, so Qt parsed the
    // finished image as 0x0 and the SVG took its intrinsic size. It must parse
    // to a real box. The sticky placeholder box is deliberately not reused:
    // its Unicode-derived height differs from the SVG's, and stretching the
    // image into it compressed tall formulas. Keep the reserved width and the
    // SVG's 120:48 aspect, so the box may get shorter but never distorted.
    const QSize natural = svgImageSize;
    const QSize expectedReservedAspect(reserved.width(),
                                       qRound(reserved.width() * double(natural.height()) / natural.width()));
    QCOMPARE(parsedMathImageSize(swapped), expectedReservedAspect);

    const QSizeF questionSizeAfter(question->property("contentWidth").toReal(),
                                   question->property("contentHeight").toReal());
    // Horizontal layout is stable; the image may be shorter than the
    // placeholder, which moves the answer up instead of stretching the math.
    QCOMPARE(questionSizeAfter.width(), questionSizeBefore.width());
    QVERIFY(questionSizeAfter.height() <= questionSizeBefore.height());
    QVERIFY(answer->mapRectToScene(answer->boundingRect()).top() <= answerTopBefore);
}

void TestBackend::qmlStudyRecolorsCachedSvgWhenThemeChanges() {
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString bin = dir.filePath("bin");
    const QString cache = dir.filePath("cache/omacards/math");
    const QString argsLog = dir.filePath("args.log");
    const QString svg = QStringLiteral("<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"10pt\" height=\"5pt\" "
                                       "viewBox=\"0 0 10 5\"><g fill=\"rgb(0%, 0%, 0%)\"/></svg>");
    QVERIFY(writeFakePdfToolchain(bin, svg));

    TestSupport::ScopedEnv cacheEnv("XDG_CACHE_HOME", dir.filePath("cache"));
    TestSupport::ScopedEnv argsEnv("OMACARDS_TEST_ARGS", argsLog);
    PathGuard pathGuard(bin);
    MathRenderer prewarm(cache);
    QVERIFY(prewarm.hasRenderer());
    QVERIFY(prewarm.renderExpression("x^2", QStringLiteral("#112233"), MathScale::kQuestion)
                .startsWith(QStringLiteral("<img ")));
    QVERIFY(prewarm.renderExpression("y^2", QStringLiteral("#112233"), MathScale::kQuestion)
                .startsWith(QStringLiteral("<img ")));
    const QStringList filesBefore = QDir(cache).entryList({"*.svg"});

    StudyViewFixture fixture;
    QVERIFY(fixture.initialize());
    QVERIFY(fixture.createDeck());
    QVERIFY(fixture.createCard(QStringLiteral("What is \\(x^2\\)?"), QStringLiteral("plain answer")));
    QVERIFY(fixture.createCard(QStringLiteral("Next \\(y^2\\)"), QStringLiteral("plain answer")));
    fixture.backend.setMathColors(QStringLiteral("#112233"), QStringLiteral("#445566"));
    fixture.selectDeck();
    QVERIFY(fixture.loadWindow());
    QVERIFY(fixture.enterStudy(QStringLiteral("review")));

    auto *question = fixture.item(QStringLiteral("studyQuestionLabel"));
    QVERIFY(question);
    const QString before = question->property("text").toString();
    QVERIFY(before.contains(QStringLiteral("<img src='data:image/svg+xml;base64,")));
    QVERIFY(svgFromMathHtml(before).contains(QStringLiteral("fill=\"#112233\"")));
    const int rendersBefore = toolchainRenders(argsLog);

    fixture.backend.setMathColors(QStringLiteral("#abcdef"), QStringLiteral("#123456"));
    QVERIFY(QTest::qWaitFor(
        [&]() {
            return svgFromMathHtml(question->property("text").toString()).contains(QStringLiteral("fill=\"#abcdef\""));
        },
        1000));
    const QString after = question->property("text").toString();
    QVERIFY(after.contains(QStringLiteral("<img src='data:image/svg+xml;base64,")));
    QVERIFY(!after.contains(QStringLiteral("<!--omacards-math:")));
    QVERIFY(svgFromMathHtml(after).contains(QStringLiteral("fill=\"#abcdef\"")));
    QVERIFY(!svgFromMathHtml(after).contains(QStringLiteral("fill=\"#112233\"")));

    QCOMPARE(toolchainRenders(argsLog), rendersBefore);
    QCOMPARE(QDir(cache).entryList({"*.svg"}), filesBefore);
}

void TestBackend::qmlStudyUsesCachedSvgWithoutPlaceholder() {
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString bin = dir.filePath("bin");
    const QString cache = dir.filePath("cache/omacards/math");
    const QString svg = QStringLiteral("<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"10pt\" height=\"5pt\" "
                                       "viewBox=\"0 0 10 5\"><g fill=\"rgb(0%, 0%, 0%)\"/></svg>");
    QVERIFY(writeFakePdfToolchain(bin, svg));

    TestSupport::ScopedEnv cacheEnv("XDG_CACHE_HOME", dir.filePath("cache"));
    PathGuard pathGuard(bin);
    MathRenderer prewarm(cache);
    QVERIFY(prewarm.hasRenderer());
    QVERIFY(prewarm.renderExpression("x^2", QStringLiteral("#000000"), MathScale::kQuestion)
                .startsWith(QStringLiteral("<img ")));

    StudyViewFixture fixture;
    QVERIFY(fixture.initialize());
    QVERIFY(fixture.createDeck());
    QVERIFY(fixture.createCard(QStringLiteral("What is \\(x^2\\)?"), QStringLiteral("plain answer")));
    fixture.selectDeck();
    QVERIFY(fixture.loadWindow());
    QVERIFY(fixture.enterStudy(QStringLiteral("review")));

    auto *question = fixture.item(QStringLiteral("studyQuestionLabel"));
    QVERIFY(question);
    const QString text = question->property("text").toString();
    QVERIFY(text.contains(QStringLiteral("<img src='data:image/svg+xml;base64,")));
    QVERIFY(!text.contains(QStringLiteral("<!--omacards-math:")));
}

void TestBackend::cachedBackendListsFollowMutations() {
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString decksDir = dir.filePath("decks");
    QVERIFY(QDir().mkpath(decksDir));
    Backend backend(decksDir, dir.filePath("state.db"));
    QString error;
    QVERIFY(backend.initialize(&error));
    QVERIFY(backend.createDeck("Alpha", &error));
    QVERIFY(backend.createCard("Alpha", "Q1", "A1", "basic", {}, &error));
    QVERIFY(backend.createCard("Alpha", "Q2", "A2", "basic", {}, &error));
    backend.selectDeck("Alpha");

    const auto namesOf = [](const QVariantList &entries) {
        QStringList names;
        for (const QVariant &entry : entries)
            names << entry.toMap().value(QStringLiteral("name")).toString();
        return names;
    };

    QCOMPARE(backend.cardList().size(), 2);
    QCOMPARE(namesOf(backend.deckSummaries()), QStringList({"Alpha"}));
    QCOMPARE(namesOf(backend.deckSelector()), QStringList({"Alpha"}));

    backend.setCardFilter("Q2");
    QCOMPARE(backend.cardList().size(), 1);
    QCOMPARE(backend.cardList().first().toMap().value("question").toString(), QString("Q2"));
    QCOMPARE(namesOf(backend.deckSelector()), QStringList({"Alpha"}));

    QVERIFY(backend.createCard("Alpha", "Q3", "A3", "basic", {}, &error));
    backend.setCardFilter({});
    QCOMPARE(backend.cardList().size(), 3);

    QVERIFY(backend.createDeck("Beta", &error));
    QVERIFY(backend.createCard("Beta", "B1", "B answer", "basic", {}, &error));
    backend.selectDeck("Beta");
    QCOMPARE(backend.currentDeck(), QString("Beta"));
    QCOMPARE(backend.cardList().size(), 1);
    QCOMPARE(namesOf(backend.deckSelector()), QStringList({"Beta", "Alpha"}));

    const QString cardId = backend.cardList().first().toMap().value("id").toString();
    backend.updateCard(cardId, "B1 edited", "B answer", "basic", {});
    QCOMPARE(backend.cardList().first().toMap().value("question").toString(), QString("B1 edited"));
    backend.removeCard(cardId);
    QCOMPARE(backend.cardList().size(), 0);
}

void TestBackend::cardEditRefreshesOnceWithoutWatcherEcho() {
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString decksDir = dir.filePath("decks");
    QVERIFY(QDir().mkpath(decksDir));
    Backend backend(decksDir, dir.filePath("state.db"));
    QString error;
    QVERIFY(backend.initialize(&error));
    QVERIFY(backend.createDeck("Edits", &error));
    QVERIFY(backend.createCard("Edits", "Q", "A", "basic", {}, &error));
    backend.selectDeck("Edits");
    const QString id = backend.cardList().first().toMap().value("id").toString();

    QSignalSpy decks(&backend, &Backend::decksChanged);
    QSignalSpy cards(&backend, &Backend::cardsChanged);
    QVERIFY(backend.modifyCard("Edits", id, "Edited", "A", "basic", {}, &error));
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QCOMPARE(decks.count(), 1);
    QCOMPARE(cards.count(), 1);

    // The repository pauses its watcher across its own write. A refresh is
    // the observable settle point: any echo from the edit would already have
    // added a second notification before this one.
    backend.refresh();
    QCOMPARE(decks.count(), 2);
    QCOMPARE(cards.count(), 2);
    QCOMPARE(backend.cardList().first().toMap().value("question").toString(), QString("Edited"));
}

void TestBackend::ratingRefreshesCachedBoxCountsBeforeStats() {
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString decksDir = dir.filePath("decks");
    QVERIFY(QDir().mkpath(decksDir));
    Backend backend(decksDir, dir.filePath("state.db"));
    QString error;
    QVERIFY(backend.initialize(&error));
    QVERIFY(backend.createDeck("Cram", &error));
    QVERIFY(backend.createCard("Cram", "Q1", "A1", "basic", {}, &error));
    QVERIFY(backend.createCard("Cram", "Q2", "A2", "basic", {}, &error));
    backend.selectDeck("Cram");
    backend.setMode("cram");
    backend.refresh();
    QCOMPARE(backend.boxDistribution(), QVariantList({2, 0, 0, 0, 0}));

    QSignalSpy statsChanged(&backend, &Backend::statsChanged);
    QSignalSpy cardsChanged(&backend, &Backend::cardsChanged);
    QSignalSpy decksChanged(&backend, &Backend::decksChanged);
    QList<QVariantList> seenDistributions;
    QObject::connect(&backend, &Backend::statsChanged, &backend,
                     [&] { seenDistributions << backend.boxDistribution(); });

    backend.reveal();
    backend.rate(3);

    QCOMPARE(statsChanged.count(), 1);
    QCOMPARE(cardsChanged.count(), 1);
    QCOMPARE(decksChanged.count(), 1);
    QCOMPARE(seenDistributions.size(), 1);
    QCOMPARE(seenDistributions.first(), QVariantList({1, 1, 0, 0, 0}));
    QCOMPARE(backend.boxDistribution(), seenDistributions.first());
}

void TestBackend::qmlSettingsBoundsFollowConfig() {
    QTemporaryDir dir;
    Backend backend(dir.path(), dir.filePath("state.db"));
    QString error;
    QVERIFY(backend.initialize(&error));

    // The QML-facing bounds are the Config constants, not fresh literals.
    QCOMPARE(backend.property("minNewCardAllowance").toInt(), Config::kMinNewPerDay);
    QCOMPARE(backend.property("maxNewCardAllowance").toInt(), Config::kMaxNewPerDay);
    QCOMPARE(backend.property("minDayStartHour").toInt(), Config::kMinDayStartHour);
    QCOMPARE(backend.property("maxDayStartHour").toInt(), Config::kMaxDayStartHour);
    QCOMPARE(backend.property("minDesiredRetention").toDouble(), Config::kMinRetention);
    QCOMPARE(backend.property("maxDesiredRetention").toDouble(), Config::kMaxRetention);

    MainWindowHarness view(backend);
    QVERIFY(view.window);
    auto *window = qobject_cast<QQuickWindow *>(view.window);
    QVERIFY(window);
    QVERIFY(QTest::qWaitForWindowExposed(window));
    QVERIFY(QMetaObject::invokeMethod(view.window, "openSettings"));
    QVERIFY(waitForScreen(view, QStringLiteral("settings")));

    QQuickItem *allowanceMinus = view.item(QStringLiteral("settingsNewCardAllowanceMinus"));
    QQuickItem *allowancePlus = view.item(QStringLiteral("settingsNewCardAllowancePlus"));
    QQuickItem *dayMinus = view.item(QStringLiteral("settingsDayStartHourMinus"));
    QQuickItem *dayPlus = view.item(QStringLiteral("settingsDayStartHourPlus"));
    QQuickItem *slider = view.item(QStringLiteral("settingsRetentionSlider"));
    QVERIFY(allowanceMinus && allowancePlus && dayMinus && dayPlus && slider);
    QCOMPARE(slider->property("from").toDouble(), Config::kMinRetention);
    QCOMPARE(slider->property("to").toDouble(), Config::kMaxRetention);

    backend.setNewCardAllowance(Config::kMaxNewPerDay - 1);
    QVERIFY(QTest::qWaitFor(
        [&]() {
            QQuickItem *value = view.item(QStringLiteral("settingsNewCardAllowanceValue"));
            return value && value->property("text").toInt() == backend.newCardAllowance();
        },
        1000));
    QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, centerInWindow(window, allowancePlus));
    QVERIFY(QTest::qWaitFor([&]() { return backend.newCardAllowance() == Config::kMaxNewPerDay; }, 1000));
    QCOMPARE(backend.newCardAllowance(), Config::kMaxNewPerDay);

    backend.setNewCardAllowance(Config::kMinNewPerDay);
    QVERIFY(QTest::qWaitFor(
        [&]() {
            QQuickItem *value = view.item(QStringLiteral("settingsNewCardAllowanceValue"));
            return value && value->property("text").toInt() == backend.newCardAllowance();
        },
        1000));
    QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, centerInWindow(window, allowanceMinus));
    QVERIFY(QTest::qWaitFor([&]() { return backend.newCardAllowance() == Config::kMinNewPerDay; }, 1000));
    QCOMPARE(backend.newCardAllowance(), Config::kMinNewPerDay);

    backend.setDayStartHour(Config::kMaxDayStartHour);
    QVERIFY(QTest::qWaitFor(
        [&]() {
            QQuickItem *value = view.item(QStringLiteral("settingsDayStartHourValue"));
            return value && value->property("text").toString() ==
                                QString::number(backend.dayStartHour()).rightJustified(2, QLatin1Char('0')) + ":00";
        },
        1000));
    QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, centerInWindow(window, dayPlus));
    QVERIFY(QTest::qWaitFor([&]() { return backend.dayStartHour() == Config::kMinDayStartHour; }, 1000));
    QCOMPARE(backend.dayStartHour(), Config::kMinDayStartHour);

    QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, centerInWindow(window, dayMinus));
    QVERIFY(QTest::qWaitFor([&]() { return backend.dayStartHour() == Config::kMaxDayStartHour; }, 1000));
    QCOMPARE(backend.dayStartHour(), Config::kMaxDayStartHour);
}

void TestBackend::qmlLibrarySelectionClampsAfterExternalRefresh() {
    QTemporaryDir dir;
    Backend backend(dir.path(), dir.filePath("state.db"));
    QString error;
    QVERIFY(backend.initialize(&error));
    QVERIFY(backend.createDeck("Test", &error));
    for (int i = 0; i < 3; ++i)
        QVERIFY(backend.createCard("Test", QString("Q%1").arg(i), "A", "basic", {}, &error));
    backend.selectDeck("Test");

    MainWindowHarness view(backend);
    QVERIFY(view.window);
    auto *window = qobject_cast<QQuickWindow *>(view.window);
    QVERIFY(window);
    QVERIFY(QTest::qWaitForWindowExposed(window));
    const auto press = [&](Qt::Key key) {
        QTest::keyClick(window, key);
        QCoreApplication::processEvents();
    };
    const auto moveTo = [&](Qt::Key key, int index) {
        QTest::keyClick(window, key);
        return waitForCardIndex(view, index);
    };

    QVERIFY(QMetaObject::invokeMethod(view.window, "openLibrary"));
    QVERIFY(waitForScreen(view, QStringLiteral("library")));
    QVERIFY(QMetaObject::invokeMethod(view.window, "moveCardSelection", Q_ARG(QVariant, 2)));
    QCOMPARE(view.window->property("cardIndex").toInt(), 2);

    // An outside write shrinks the Card list. The QML index must follow it.
    QVERIFY(backend.deleteCard("Test", backend.allDecks().last().cards.at(2).id, &error));
    QVERIFY(QTest::qWaitFor([&]() { return backend.cardList().size() == 2; }, 1000));
    backend.refresh();
    QVERIFY(waitForCardIndex(view, 1));
    QCOMPARE(backend.cardList().size(), 2);
    QCOMPARE(view.window->property("cardIndex").toInt(), 1);
    QVariant selected;
    QVERIFY(QMetaObject::invokeMethod(view.window, "selectedCard", Q_RETURN_ARG(QVariant, selected)));
    QCOMPARE(selected.toMap().value("question").toString(), QString("Q1"));

    // J, K, Enter and Delete all act on the clamped selection after the refresh.
    QVERIFY(moveTo(Qt::Key_J, 0));
    QCOMPARE(view.window->property("cardIndex").toInt(), 0);
    QVERIFY(moveTo(Qt::Key_K, 1));
    QCOMPARE(view.window->property("cardIndex").toInt(), 1);

    press(Qt::Key_Return);
    QObject *editor = window->findChild<QObject *>(QStringLiteral("editCardDialog"));
    QVERIFY(editor);
    QVERIFY(QTest::qWaitFor([&]() { return editor->property("opened").toBool(); }, 1000));
    press(Qt::Key_Escape);
    QVERIFY(QTest::qWaitFor([&]() { return !editor->property("opened").toBool(); }, 1000));
    QQuickItem *keyHandler = view.item(QStringLiteral("keyHandler"));
    QVERIFY(keyHandler);
    keyHandler->forceActiveFocus();

    QTest::keyClick(window, Qt::Key_Delete);
    QVERIFY(QTest::qWaitFor(
        [&]() { return backend.totalCards() == 1 && view.window->property("cardIndex").toInt() == 0; }, 1000));
    QCOMPARE(backend.totalCards(), 1);
    QCOMPARE(view.window->property("cardIndex").toInt(), 0);
}

void TestBackend::qmlNoticeKeepsErrorSignalMessage() {
    QTemporaryDir dir;
    Backend backend(dir.path(), dir.filePath("state.db"));
    QString error;
    QVERIFY(backend.initialize(&error));
    QVERIFY(backend.createDeck("Test", &error));

    MainWindowHarness view(backend);
    QVERIFY(view.window);
    auto *window = qobject_cast<QQuickWindow *>(view.window);
    QVERIFY(window);
    QVERIFY(QTest::qWaitForWindowExposed(window));

    QObject *notice = window->findChild<QObject *>(QStringLiteral("noticePopup"));
    QQuickItem *label = view.item(QStringLiteral("noticeLabel"));
    QVERIFY(notice && label);
    QVERIFY(!notice->property("visible").toBool());

    QSignalSpy errors(&backend, &Backend::errorOccurred);
    backend.newDeck("");
    QCOMPARE(errors.count(), 1);
    const QString message = errors.at(0).at(0).toString();
    QVERIFY(QTest::qWaitFor(
        [&]() { return notice->property("visible").toBool() && label->property("text").toString() == message; }, 1000));
    QVERIFY(notice->property("visible").toBool());
    QCOMPARE(label->property("text").toString(), message);

    // A later non-error status must not replace the message while the red
    // notice is still on screen.
    backend.undo();
    QVERIFY(backend.status() != message);
    QVERIFY(QTest::qWaitFor(
        [&]() { return notice->property("visible").toBool() && label->property("text").toString() == message; }, 1000));
    QVERIFY(notice->property("visible").toBool());
    QCOMPARE(label->property("text").toString(), message);
}

void TestBackend::qmlDialogsKeepInputOnRejectedSubmit() {
    QTemporaryDir dir;
    Backend backend(dir.path(), dir.filePath("state.db"));
    QString error;
    QVERIFY(backend.initialize(&error));
    QVERIFY(backend.createDeck("Test", &error));
    QVERIFY(backend.createCard("Test", "Existing?", "Answer", "basic", {}, &error));

    MainWindowHarness view(backend);
    QVERIFY(view.window);
    auto *window = qobject_cast<QQuickWindow *>(view.window);
    QVERIFY(window);
    QVERIFY(QTest::qWaitForWindowExposed(window));

    const auto openDialog = [&](const QString &name) {
        QObject *dialog = window->findChild<QObject *>(name);
        if (dialog)
            QMetaObject::invokeMethod(dialog, "open");
        return dialog;
    };

    // New card: a rejected Basic card without an answer keeps the dialog and
    // its question, and shows the backend message in the dialog.
    QObject *cardDialog = openDialog(QStringLiteral("newCardDialog"));
    QVERIFY(cardDialog);
    QVERIFY(QTest::qWaitFor([&] { return cardDialog->property("opened").toBool(); }, 1000));
    auto *question = cardDialog->findChild<QQuickItem *>(QStringLiteral("newCardQuestion"));
    auto *answer = cardDialog->findChild<QQuickItem *>(QStringLiteral("newCardAnswer"));
    auto *add = cardDialog->findChild<QQuickItem *>(QStringLiteral("newCardAddButton"));
    auto *cardError = cardDialog->findChild<QQuickItem *>(QStringLiteral("newCardError"));
    QVERIFY(question && answer && add && cardError);
    question->setProperty("text", QStringLiteral("Kept?"));
    answer->setProperty("text", QString());
    QVERIFY(QMetaObject::invokeMethod(add, "clicked"));
    QVERIFY(QTest::qWaitFor([&] { return cardError->property("visible").toBool(); }, 1000));
    QVERIFY(cardDialog->property("opened").toBool());
    QCOMPARE(question->property("text").toString(), QStringLiteral("Kept?"));
    QVERIFY(!cardError->property("text").toString().isEmpty());
    QMetaObject::invokeMethod(cardDialog, "close");

    // New deck: an empty name is rejected in place instead of closing.
    QObject *deckDialog = openDialog(QStringLiteral("newDeckDialog"));
    QVERIFY(deckDialog);
    QVERIFY(QTest::qWaitFor([&] { return deckDialog->property("opened").toBool(); }, 1000));
    auto *create = deckDialog->findChild<QQuickItem *>(QStringLiteral("newDeckCreateButton"));
    auto *deckError = deckDialog->findChild<QQuickItem *>(QStringLiteral("newDeckError"));
    QVERIFY(create && deckError);
    QVERIFY(QMetaObject::invokeMethod(create, "clicked"));
    QVERIFY(QTest::qWaitFor([&] { return deckError->property("visible").toBool(); }, 1000));
    QVERIFY(deckDialog->property("opened").toBool());
    QVERIFY(!deckError->property("text").toString().isEmpty());
    QMetaObject::invokeMethod(deckDialog, "close");

    // Import: a missing file keeps both the dialog and the chosen path.
    QObject *import = openDialog(QStringLiteral("importDialog"));
    QVERIFY(import);
    QVERIFY(QTest::qWaitFor([&] { return import->property("opened").toBool(); }, 1000));
    auto *path = import->findChild<QQuickItem *>(QStringLiteral("importPathField"));
    auto *submit = import->findChild<QQuickItem *>(QStringLiteral("importSubmitButton"));
    auto *importError = import->findChild<QQuickItem *>(QStringLiteral("importError"));
    QVERIFY(path && submit && importError);
    const QString missing = dir.filePath(QStringLiteral("missing.csv"));
    path->setProperty("text", missing);
    QVERIFY(QMetaObject::invokeMethod(submit, "clicked"));
    QVERIFY(QTest::qWaitFor([&] { return importError->property("visible").toBool(); }, 1000));
    QVERIFY(import->property("opened").toBool());
    QCOMPARE(path->property("text").toString(), missing);
    QMetaObject::invokeMethod(import, "close");

    // Edit: an external delete makes Save fail; the edited text survives.
    QVariantMap card;
    card.insert(QStringLiteral("id"), backend.allDecks().first().cards.first().id);
    card.insert(QStringLiteral("question"), QStringLiteral("Kept question?"));
    card.insert(QStringLiteral("answer"), QStringLiteral("Kept answer"));
    card.insert(QStringLiteral("type"), QStringLiteral("basic"));
    card.insert(QStringLiteral("tags"), QString());
    QVERIFY(QMetaObject::invokeMethod(view.window, "openEditor", Q_ARG(QVariant, card)));
    QObject *edit = window->findChild<QObject *>(QStringLiteral("editCardDialog"));
    QVERIFY(edit);
    QVERIFY(QTest::qWaitFor([&] { return edit->property("opened").toBool(); }, 1000));
    auto *editQuestion = edit->findChild<QQuickItem *>(QStringLiteral("editCardQuestion"));
    auto *save = edit->findChild<QQuickItem *>(QStringLiteral("editCardSaveButton"));
    auto *editError = edit->findChild<QQuickItem *>(QStringLiteral("editCardError"));
    QVERIFY(editQuestion && save && editError);
    editQuestion->setProperty("text", QStringLiteral("Kept question?"));
    QVERIFY(backend.deleteCard("Test", card.value(QStringLiteral("id")).toString(), &error));
    QVERIFY(QMetaObject::invokeMethod(save, "clicked"));
    QVERIFY(QTest::qWaitFor([&] { return editError->property("visible").toBool(); }, 1000));
    QVERIFY(edit->property("opened").toBool());
    QCOMPARE(editQuestion->property("text").toString(), QStringLiteral("Kept question?"));
}

void TestBackend::qmlOverlaysFitMinimumWindow() {
    QTemporaryDir dir;
    Backend backend(dir.path(), dir.filePath("state.db"));
    QString error;
    QVERIFY(backend.initialize(&error));
    QVERIFY(backend.createDeck("Test", &error));
    QVERIFY(backend.createCard("Test", "Question?", "Answer", "basic", {}, &error));
    backend.selectDeck("Test");

    MainWindowHarness view(backend);
    QVERIFY(view.window);
    auto *window = qobject_cast<QQuickWindow *>(view.window);
    QVERIFY(window);
    QVERIFY(QTest::qWaitForWindowExposed(window));
    window->resize(window->minimumWidth(), window->minimumHeight());
    QVERIFY(QTest::qWaitFor(
        [&]() { return window->width() == window->minimumWidth() && window->height() == window->minimumHeight(); },
        1000));

    const auto sceneRect = [](QQuickItem *item) { return item->mapRectToScene(item->boundingRect()); };
    const auto insideWindow = [&](QQuickItem *item) {
        return sceneRect(item).intersected(QRectF(0, 0, window->width(), window->height())) == sceneRect(item);
    };

    // The help panel is capped to the window, its close affordance is outside
    // the scroll area, and the last content line can be reached by scrolling.
    window->setProperty("helpVisible", true);
    QQuickItem *helpPanel = view.item(QStringLiteral("helpPanel"));
    QQuickItem *helpScroll = view.item(QStringLiteral("helpScroll"));
    QQuickItem *helpClose = view.item(QStringLiteral("helpCloseButton"));
    QQuickItem *undoNote = view.item(QStringLiteral("helpUndoNote"));
    QVERIFY(helpPanel && helpScroll && helpClose && undoNote);
    QVERIFY(QTest::qWaitFor([&] { return helpPanel->isVisible() && helpScroll->height() > 0; }, 1000));
    QVERIFY(QTest::qWaitFor([&] { return insideWindow(helpPanel) && insideWindow(helpClose); }, 1000));
    QVERIFY(sceneRect(helpPanel).height() <= window->height() - 40 + 1.0);
    const qreal contentHeight = helpScroll->property("contentHeight").toReal();
    QVERIFY2(
        contentHeight > helpScroll->height(),
        qPrintable(QStringLiteral("help content %1 fits viewport %2").arg(contentHeight).arg(helpScroll->height())));
    auto *contentItem = helpScroll->property("contentItem").value<QQuickItem *>();
    QVERIFY(contentItem);
    const QRectF noteInContent = undoNote->mapRectToItem(contentItem, undoNote->boundingRect());
    QVERIFY(noteInContent.bottom() <= contentHeight + 1.0);

    // The stats close control sits in a fixed footer below the scroll area.
    window->setProperty("helpVisible", false);
    QVERIFY(QMetaObject::invokeMethod(view.window, "openStats"));
    QQuickItem *statsPanel = view.item(QStringLiteral("statsPanel"));
    QQuickItem *statsScroll = view.item(QStringLiteral("statsScroll"));
    QQuickItem *statsHint = view.item(QStringLiteral("statsCloseHint"));
    QVERIFY(statsPanel && statsScroll && statsHint);
    QVERIFY(QTest::qWaitFor(
        [&] {
            return statsHint->isVisible() && statsScroll->height() > 0 && insideWindow(statsPanel) &&
                   insideWindow(statsHint);
        },
        1000));
    QVERIFY(sceneRect(statsHint).top() >= sceneRect(statsScroll).bottom() - 1.0);
}

void TestBackend::qmlCountScopesSeparateDeckDueAndNew() {
    QTemporaryDir dir;
    Backend backend(dir.path(), dir.filePath("state.db"));
    QString error;
    QVERIFY(backend.initialize(&error));
    QVERIFY(backend.createDeck("Scheduled", &error));
    QVERIFY(backend.createCard("Scheduled", "due", "A", "basic", {}, &error));
    QVERIFY(backend.createCard("Scheduled", "fresh one", "A", "basic", {}, &error));
    QVERIFY(backend.createCard("Scheduled", "fresh two", "A", "basic", {}, &error));
    QVERIFY(backend.createDeck("Fresh", &error));
    QVERIFY(backend.createCard("Fresh", "fresh only", "A", "basic", {}, &error));

    // One Scheduled card is already in Review and due; the other two are New.
    const Card *dueCard = nullptr;
    for (const Deck &deck : backend.allDecks())
        for (const Card &card : deck.cards)
            if (card.question == "due")
                dueCard = &card;
    QVERIFY(dueCard);
    FsrsState state;
    state.due = QDateTime::currentMSecsSinceEpoch() - 1000;
    state.lastReview = QDateTime::currentMSecsSinceEpoch() - 86400000;
    state.reps = 2;
    state.stability = 2.0;
    state.difficulty = 5.0;
    backend.store().save(dueCard->id, DeckIO::contentHash(*dueCard), state);
    backend.refresh();
    backend.selectDeck("Scheduled");

    QCOMPARE(backend.deckScheduledDue(), 1);
    QCOMPARE(backend.deckNew(), 2);
    QCOMPARE(backend.deckDue(), 3); // legacy property still counts New too
    QCOMPARE(backend.allScheduledDue(), 1);
    QCOMPARE(backend.sessionScheduledDue(), 1);

    MainWindowHarness view(backend);
    QVERIFY(view.window);
    auto *window = qobject_cast<QQuickWindow *>(view.window);
    QVERIFY(window);
    QVERIFY(QTest::qWaitForWindowExposed(window));

    QVariant detail;
    QVERIFY(QMetaObject::invokeMethod(view.window, "heroDetail", Q_RETURN_ARG(QVariant, detail)));
    QVERIFY2(detail.toString().contains(QStringLiteral("1 due in Scheduled")), qPrintable(detail.toString()));
    QVariant title;
    QVERIFY(QMetaObject::invokeMethod(view.window, "heroTitle", Q_RETURN_ARG(QVariant, title)));
    QCOMPARE(title.toString(), QStringLiteral("Time to review."));

    // The Study header counts scheduled due for the session scope; the two
    // New cards are not shown as due.
    QVERIFY(QMetaObject::invokeMethod(view.window, "startStudy", Q_ARG(QVariant, QStringLiteral("review"))));
    QVERIFY(waitForScreen(view, QStringLiteral("study")));
    QQuickItem *header = view.item(QStringLiteral("cramLeitnerBoxLabel"));
    QVERIFY(header);
    QVERIFY(QTest::qWaitFor(
        [&] { return header->property("text").toString().contains(QStringLiteral("REVIEW · 1 DUE")); }, 1000));

    // A deck with only New cards is described as New; its session has no
    // scheduled due, so the header says zero rather than counting the New card.
    backend.selectDeck("Fresh");
    QCOMPARE(backend.deckScheduledDue(), 0);
    QCOMPARE(backend.deckNew(), 1);
    QVERIFY(QMetaObject::invokeMethod(view.window, "heroDetail", Q_RETURN_ARG(QVariant, detail)));
    QCOMPARE(detail.toString(), QStringLiteral("One new card left today in Fresh."));
    QVERIFY(QTest::qWaitFor(
        [&] { return header->property("text").toString().contains(QStringLiteral("REVIEW · 0 DUE")); }, 1000));

    // The all-decks session reports the all-decks scheduled count.
    backend.startAllDue();
    QVERIFY(QTest::qWaitFor(
        [&] { return header->property("text").toString().contains(QStringLiteral("REVIEW · 1 DUE")); }, 1000));
}

void TestBackend::qmlEmptyStatesOfferCreateAndImport() {
    QTemporaryDir dir;
    Backend backend(dir.path(), dir.filePath("state.db"));
    QString error;
    QVERIFY(backend.initialize(&error));

    MainWindowHarness view(backend);
    QVERIFY(view.window);
    auto *window = qobject_cast<QQuickWindow *>(view.window);
    QVERIFY(window);
    QVERIFY(QTest::qWaitForWindowExposed(window));

    // First run: Create deck and Import are the primary actions, and Review
    // and Cram are visibly disabled rather than opening an empty session.
    QQuickItem *createDeck = view.item(QStringLiteral("homeCreateDeckButton"));
    QQuickItem *import = view.item(QStringLiteral("homeImportButton"));
    QQuickItem *review = view.item(QStringLiteral("homeStartReviewButton"));
    QQuickItem *cram = view.item(QStringLiteral("homeCramButton"));
    QVERIFY(createDeck && import && review && cram);
    QVERIFY(createDeck->isVisible());
    QVERIFY(import->isVisible());
    QVERIFY(!review->property("enabled").toBool());
    QVERIFY(!cram->property("enabled").toBool());

    QObject *deckDialog = window->findChild<QObject *>(QStringLiteral("newDeckDialog"));
    QObject *importDialog = window->findChild<QObject *>(QStringLiteral("importDialog"));
    QVERIFY(deckDialog && importDialog);
    QVERIFY(QMetaObject::invokeMethod(createDeck, "clicked"));
    QVERIFY(QTest::qWaitFor([&] { return deckDialog->property("opened").toBool(); }, 1000));
    QMetaObject::invokeMethod(deckDialog, "close");
    QVERIFY(QMetaObject::invokeMethod(import, "clicked"));
    QVERIFY(QTest::qWaitFor([&] { return importDialog->property("opened").toBool(); }, 1000));
    QMetaObject::invokeMethod(importDialog, "close");

    // The Library without a Deck offers Create deck and Import instead of a
    // New card action that cannot work.
    QVERIFY(QMetaObject::invokeMethod(view.window, "openLibrary"));
    QVERIFY(waitForScreen(view, QStringLiteral("library")));
    QQuickItem *libraryCreate = view.item(QStringLiteral("libraryCreateDeckButton"));
    QQuickItem *libraryImport = view.item(QStringLiteral("libraryImportButton"));
    QQuickItem *libraryNewCard = view.item(QStringLiteral("libraryNewCardButton"));
    QVERIFY(libraryCreate && libraryImport && libraryNewCard);
    QVERIFY(libraryCreate->isVisible());
    QVERIFY(libraryImport->isVisible());
    QVERIFY(!libraryNewCard->property("enabled").toBool());

    // The Study empty state offers Add card and Import next to Cram/Back.
    QVERIFY(QMetaObject::invokeMethod(view.window, "goHome"));
    QVERIFY(waitForScreen(view, QStringLiteral("home")));
    QVERIFY(backend.createDeck("Empty", &error));
    backend.selectDeck("Empty");
    QVERIFY(QMetaObject::invokeMethod(view.window, "startStudy", Q_ARG(QVariant, QStringLiteral("review"))));
    QVERIFY(waitForScreen(view, QStringLiteral("study")));
    QQuickItem *addCard = view.item(QStringLiteral("studyAddCardButton"));
    QQuickItem *studyImport = view.item(QStringLiteral("studyImportButton"));
    QVERIFY(addCard && studyImport);
    QVERIFY(QTest::qWaitFor([&] { return addCard->isVisible() && studyImport->isVisible(); }, 1000));
    QVERIFY(QMetaObject::invokeMethod(addCard, "clicked"));
    QVERIFY(QTest::qWaitFor(
        [&] { return window->findChild<QObject *>(QStringLiteral("newCardDialog"))->property("opened").toBool(); },
        1000));
}

void TestBackend::qmlLibrarySearchAndDeckSwitch() {
    QTemporaryDir dir;
    Backend backend(dir.path(), dir.filePath("state.db"));
    QString error;
    QVERIFY(backend.initialize(&error));
    QVERIFY(backend.createDeck("Alpha", &error));
    QVERIFY(backend.createCard("Alpha", "alpha one", "A", "basic", {}, &error));
    QVERIFY(backend.createCard("Alpha", "alpha two", "A", "basic", {}, &error));
    QVERIFY(backend.createDeck("Beta", &error));
    QVERIFY(backend.createCard("Beta", "beta one", "B", "basic", {}, &error));
    backend.selectDeck("Alpha");

    MainWindowHarness view(backend);
    QVERIFY(view.window);
    auto *window = qobject_cast<QQuickWindow *>(view.window);
    QVERIFY(window);
    QVERIFY(QTest::qWaitForWindowExposed(window));

    QVERIFY(QMetaObject::invokeMethod(view.window, "openLibrary"));
    QVERIFY(waitForScreen(view, QStringLiteral("library")));
    QQuickItem *search = view.item(QStringLiteral("librarySearch"));
    QQuickItem *matches = view.item(QStringLiteral("libraryMatchCount"));
    QQuickItem *clear = view.item(QStringLiteral("libraryClearSearch"));
    QVERIFY(search && matches && clear);
    search->forceActiveFocus();
    search->setProperty("text", QStringLiteral("alpha"));
    QVERIFY(QTest::qWaitFor([&] { return backend.cardFilter() == QStringLiteral("alpha"); }, 1000));
    QVERIFY(QTest::qWaitFor([&] { return matches->isVisible(); }, 1000));
    QCOMPARE(matches->property("text").toString(), QStringLiteral("2 matches"));

    // The first Escape clears an active search without leaving the screen.
    QTest::keyClick(window, Qt::Key_Escape);
    QVERIFY(QTest::qWaitFor(
        [&] { return backend.cardFilter().isEmpty() && search->property("text").toString().isEmpty(); }, 1000));
    QCOMPARE(view.screenName(), QStringLiteral("library"));
    QVERIFY(!clear->isVisible());

    // The second Escape leaves the Library; the next visit starts unfiltered.
    QTest::keyClick(window, Qt::Key_Escape);
    QVERIFY(waitForScreen(view, QStringLiteral("home")));

    // Switching decks from a Study-opened Library asks before ending the
    // session, and the session stays live while the question is open.
    QVERIFY(QMetaObject::invokeMethod(view.window, "startStudy", Q_ARG(QVariant, QStringLiteral("cram"))));
    QVERIFY(waitForScreen(view, QStringLiteral("study")));
    QVERIFY(!backend.currentCardId().isEmpty());
    QTest::keyClick(window, Qt::Key_B);
    QVERIFY(waitForScreen(view, QStringLiteral("library")));
    QVERIFY(view.window->property("libraryReturnToStudy").toBool());
    QVERIFY(QMetaObject::invokeMethod(view.window, "requestDeckSwitch", Q_ARG(QVariant, QStringLiteral("Beta"))));
    QObject *dialog = window->findChild<QObject *>(QStringLiteral("deckSwitchDialog"));
    QVERIFY(dialog);
    QVERIFY(QTest::qWaitFor([&] { return dialog->property("opened").toBool(); }, 1000));
    QCOMPARE(backend.currentDeck(), QStringLiteral("Alpha"));
    QVERIFY(!backend.currentCardId().isEmpty());
    QQuickItem *confirm = view.item(QStringLiteral("deckSwitchConfirm"));
    QVERIFY(confirm);
    QVERIFY(QMetaObject::invokeMethod(confirm, "clicked"));
    QVERIFY(QTest::qWaitFor(
        [&] { return backend.currentDeck() == QStringLiteral("Beta") && !dialog->property("opened").toBool(); }, 1000));
}

void TestBackend::qmlNoticeAndUndoAffordances() {
    QTemporaryDir dir;
    Backend backend(dir.path(), dir.filePath("state.db"));
    QString error;
    QVERIFY(backend.initialize(&error));
    QVERIFY(backend.createDeck("Feed", &error));
    QVERIFY(backend.createCard("Feed", "first question", "A", "basic", {}, &error));
    QVERIFY(backend.createCard("Feed", "second question", "B", "basic", {}, &error));
    backend.selectDeck("Feed");

    MainWindowHarness view(backend);
    QVERIFY(view.window);
    auto *window = qobject_cast<QQuickWindow *>(view.window);
    QVERIFY(window);
    QVERIFY(QTest::qWaitForWindowExposed(window));

    // An error notice wraps, stays inside the window, and can be dismissed.
    QVERIFY(QMetaObject::invokeMethod(&backend, "deleteDeck", Q_ARG(QString, QStringLiteral("Missing"))));
    QObject *notice = window->findChild<QObject *>(QStringLiteral("noticePopup"));
    QQuickItem *label = view.item(QStringLiteral("noticeLabel"));
    QQuickItem *dismiss = view.item(QStringLiteral("noticeDismiss"));
    QVERIFY(notice && label && dismiss);
    QVERIFY(QTest::qWaitFor([&] { return notice->property("visible").toBool(); }, 1000));
    QVERIFY(label->property("wrapMode").toInt() != 0);
    QVERIFY(notice->property("width").toDouble() <= window->width() - 48 + 1);
    QVERIFY(dismiss->isVisible());
    QVERIFY(QMetaObject::invokeMethod(dismiss, "clicked"));
    QVERIFY(QTest::qWaitFor([&] { return !notice->property("visible").toBool(); }, 1000));

    // Deleting a card names the result and leaves a visible Undo action.
    QVERIFY(QMetaObject::invokeMethod(view.window, "openLibrary"));
    QVERIFY(waitForScreen(view, QStringLiteral("library")));
    QQuickItem *undo = view.item(QStringLiteral("libraryUndoButton"));
    QVERIFY(undo);
    const int before = backend.cardList().size();
    const QString cardId = backend.cardList().first().toMap().value(QStringLiteral("id")).toString();
    QVERIFY(!cardId.isEmpty());
    backend.removeCard(cardId);
    QCOMPARE(backend.cardList().size(), before - 1);
    QCOMPARE(backend.status(), QStringLiteral("Card removed"));
    QVERIFY(QTest::qWaitFor([&] { return undo->isVisible(); }, 1000));
    QVERIFY(QMetaObject::invokeMethod(undo, "clicked"));
    QVERIFY(QTest::qWaitFor([&] { return backend.cardList().size() == before; }, 1000));
}

void TestBackend::qmlKeyboardControlsAndDeckList() {
    QTemporaryDir dir;
    Backend backend(dir.path(), dir.filePath("state.db"));
    QString error;
    QVERIFY(backend.initialize(&error));
    QVERIFY(backend.createDeck("Alpha", &error));
    QVERIFY(backend.createCard("Alpha", "alpha question", "A", "basic", {}, &error));
    QVERIFY(backend.createDeck("Beta", &error));
    QVERIFY(backend.createCard("Beta", "beta question", "B", "basic", {}, &error));
    backend.selectDeck("Alpha");

    MainWindowHarness view(backend);
    QVERIFY(view.window);
    auto *window = qobject_cast<QQuickWindow *>(view.window);
    QVERIFY(window);
    QVERIFY(QTest::qWaitForWindowExposed(window));

    // The Library deck list takes focus, moves with arrows, and switches with
    // Return instead of needing a mouse click.
    QVERIFY(QMetaObject::invokeMethod(view.window, "openLibrary"));
    QVERIFY(waitForScreen(view, QStringLiteral("library")));
    QQuickItem *deckList = view.item(QStringLiteral("libraryDeckList"));
    QVERIFY(deckList);
    QVERIFY(deckList->property("activeFocusOnTab").toBool());
    deckList->forceActiveFocus();
    QVERIFY(QTest::qWaitFor([&] { return window->activeFocusItem() == deckList; }, 1000));
    QTest::keyClick(window, Qt::Key_Down);
    QVERIFY(QTest::qWaitFor([&] { return deckList->property("currentIndex").toInt() == 1; }, 1000));
    QTest::keyClick(window, Qt::Key_Return);
    QVERIFY(QTest::qWaitFor([&] { return backend.currentDeck() == QStringLiteral("Beta"); }, 1000));

    // Action and link controls activate from the keyboard.
    QVERIFY(QMetaObject::invokeMethod(view.window, "goHome"));
    QVERIFY(waitForScreen(view, QStringLiteral("home")));
    QQuickItem *libraryButton = view.item(QStringLiteral("homeLibraryButton"));
    QVERIFY(libraryButton);
    libraryButton->forceActiveFocus();
    QVERIFY(QTest::qWaitFor([&] { return libraryButton->hasActiveFocus(); }, 1000));
    QTest::keyClick(window, Qt::Key_Return);
    QVERIFY(waitForScreen(view, QStringLiteral("library")));

    QVERIFY(QMetaObject::invokeMethod(view.window, "goHome"));
    QVERIFY(waitForScreen(view, QStringLiteral("home")));
    QQuickItem *settingsLink = view.item(QStringLiteral("homeSettingsLink"));
    QVERIFY(settingsLink);
    settingsLink->forceActiveFocus();
    QVERIFY(QTest::qWaitFor([&] { return settingsLink->hasActiveFocus(); }, 1000));
    QTest::keyClick(window, Qt::Key_Space);
    QVERIFY(waitForScreen(view, QStringLiteral("settings")));

    QQuickItem *back = view.item(QStringLiteral("settingsBack"));
    QVERIFY(back);
    back->forceActiveFocus();
    QVERIFY(QTest::qWaitFor([&] { return back->hasActiveFocus(); }, 1000));
    QTest::keyClick(window, Qt::Key_Return);
    QVERIFY(waitForScreen(view, QStringLiteral("home")));

    // Tab leaves the shortcut handler instead of trapping focus there.
    QQuickItem *handler = view.item(QStringLiteral("keyHandler"));
    QVERIFY(handler);
    handler->forceActiveFocus();
    QVERIFY(QTest::qWaitFor([&] { return handler->hasActiveFocus(); }, 1000));
    QTest::keyClick(window, Qt::Key_Tab);
    QVERIFY(QTest::qWaitFor([&] { return window->activeFocusItem() != handler; }, 1000));
}

void TestBackend::importReportsCountsAndKeepsDialogOnFailure() {
    QTemporaryDir dir;
    Backend backend(dir.path(), dir.filePath("state.db"));
    QString error;
    QVERIFY(backend.initialize(&error));
    QVERIFY(backend.createDeck("Target", &error));
    QVERIFY(backend.createCard("Target", "existing", "card", "basic", {}, &error));
    backend.selectDeck("Target");

    const QString csv = dir.filePath(QStringLiteral("cards.csv"));
    {
        QFile file(csv);
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Text));
        file.write("question,answer,tags\nWhat is 2+2?,4,math\nNo answer here,,\nOnly one column\n");
    }
    QVERIFY(backend.importFrom(csv, "Target"));
    const QVariantMap summary = backend.lastImport();
    QCOMPARE(summary.value("imported").toInt(), 1);
    QCOMPARE(summary.value("skipped").toInt(), 2);
    QCOMPARE(summary.value("failed").toInt(), 0);
    QCOMPARE(summary.value("deck").toString(), QStringLiteral("Target"));
    QCOMPARE(summary.value("file").toString(), QStringLiteral("cards.csv"));
    QCOMPARE(summary.value("problems").toStringList().size(), 2);

    MainWindowHarness view(backend);
    QVERIFY(view.window);
    auto *window = qobject_cast<QQuickWindow *>(view.window);
    QVERIFY(window);
    QVERIFY(QTest::qWaitForWindowExposed(window));
    QVERIFY(window->findChild<QObject *>(QStringLiteral("importFilePicker")));

    QObject *dialog = window->findChild<QObject *>(QStringLiteral("importDialog"));
    QVERIFY(dialog);
    QVERIFY(QMetaObject::invokeMethod(dialog, "open"));
    QVERIFY(QTest::qWaitFor([&] { return dialog->property("opened").toBool(); }, 1000));
    QVERIFY(view.item(QStringLiteral("importDeckCombo")));
    QVERIFY(view.item(QStringLiteral("importBrowseButton")));
    QVERIFY(view.item(QStringLiteral("importFormatHelp")));

    // A failed import keeps the dialog and the chosen path, and says why.
    QQuickItem *pathField = view.item(QStringLiteral("importPathField"));
    QQuickItem *submit = view.item(QStringLiteral("importSubmitButton"));
    QQuickItem *failure = view.item(QStringLiteral("importError"));
    QQuickItem *summaryLabel = view.item(QStringLiteral("importSummary"));
    QVERIFY(pathField && submit && failure && summaryLabel);
    const QString missing = dir.filePath(QStringLiteral("missing.csv"));
    pathField->setProperty("text", missing);
    QVERIFY(QMetaObject::invokeMethod(submit, "clicked"));
    QVERIFY(QTest::qWaitFor([&] { return failure->isVisible(); }, 1000));
    QCOMPARE(pathField->property("text").toString(), missing);
    QCOMPARE(backend.lastImport().value("failed").toInt(), 1);
    QVERIFY(dialog->property("opened").toBool());

    // A successful import reports counts and keeps the dialog open.
    pathField->setProperty("text", csv);
    QVERIFY(QMetaObject::invokeMethod(submit, "clicked"));
    QVERIFY(QTest::qWaitFor([&] { return summaryLabel->isVisible(); }, 1000));
    QVERIFY(summaryLabel->property("text").toString().contains(QStringLiteral("Imported 1")));
    QVERIFY(dialog->property("opened").toBool());
    QCOMPARE(backend.lastImport().value("imported").toInt(), 1);
    QCOMPARE(backend.lastImport().value("skipped").toInt(), 2);
}

void TestBackend::qmlUndoShortcutsRespectKeyboardOwners() {
    QTemporaryDir dir;
    Backend backend(dir.path(), dir.filePath("state.db"));
    QString error;
    QVERIFY(backend.initialize(&error));
    QVERIFY(backend.createDeck("Test", &error));
    QVERIFY(backend.createCard("Test", "Question?", "Answer", "basic", {}, &error));
    const QString cardId = backend.allDecks().last().cards.first().id;

    MainWindowHarness view(backend);
    QVERIFY(view.window);
    auto *window = qobject_cast<QQuickWindow *>(view.window);
    QVERIFY(window);
    QVERIFY(QTest::qWaitForWindowExposed(window));
    const auto question = [&]() { return backend.allDecks().last().cards.first().question; };
    const auto setQuestion = [&](const QString &text) {
        QVERIFY(backend.modifyCard("Test", cardId, text, "Answer", "basic", {}, &error));
        QCOMPARE(question(), text);
    };
    const auto press = [&](Qt::Key key, const auto &ready, Qt::KeyboardModifiers modifiers = Qt::NoModifier) {
        QTest::keyClick(window, key, modifiers);
        return QTest::qWaitFor(ready, 1000);
    };

    // A plain Ctrl+Z still edits when nothing owns the keyboard.
    setQuestion(QStringLiteral("Edited?"));
    QVERIFY(press(Qt::Key_Z, [&] { return question() == QStringLiteral("Question?"); }, Qt::ControlModifier));
    QCOMPARE(question(), QStringLiteral("Question?"));

    // The two overlay panels own both undo and redo; Escape hands keys back.
    setQuestion(QStringLiteral("Edited?"));
    QVERIFY(press(Qt::Key_Z, [&] { return question() == QStringLiteral("Question?"); }, Qt::ControlModifier));
    QVERIFY(backend.canRedo());
    window->setProperty("helpVisible", true);
    QVERIFY(press(Qt::Key_Y, [&] { return question() == QStringLiteral("Question?"); }, Qt::ControlModifier));
    QCOMPARE(question(), QStringLiteral("Question?"));
    QVERIFY(press(
        Qt::Key_Z, [&] { return question() == QStringLiteral("Question?"); }, Qt::ControlModifier | Qt::ShiftModifier));
    QCOMPARE(question(), QStringLiteral("Question?"));
    QVERIFY(press(Qt::Key_Escape, [&] { return !window->property("helpVisible").toBool(); }));
    QVERIFY(!window->property("helpVisible").toBool());
    QVERIFY(press(Qt::Key_Y, [&] { return question() == QStringLiteral("Edited?"); }, Qt::ControlModifier));
    QCOMPARE(question(), QStringLiteral("Edited?"));

    setQuestion(QStringLiteral("Question?"));
    window->setProperty("statsVisible", true);
    setQuestion(QStringLiteral("Edited?"));
    QVERIFY(press(Qt::Key_Z, [&] { return question() == QStringLiteral("Edited?"); }, Qt::ControlModifier));
    QCOMPARE(question(), QStringLiteral("Edited?"));
    QVERIFY(press(Qt::Key_Escape, [&] { return !window->property("statsVisible").toBool(); }));
    QVERIFY(!window->property("statsVisible").toBool());
    QVERIFY(press(Qt::Key_Z, [&] { return question() == QStringLiteral("Question?"); }, Qt::ControlModifier));
    QCOMPARE(question(), QStringLiteral("Question?"));

    // Modal dialogs own undo too, even when focus is back on the key handler.
    QObject *dialog = window->findChild<QObject *>(QStringLiteral("newCardDialog"));
    QQuickItem *keyHandler = view.item(QStringLiteral("keyHandler"));
    QVERIFY(dialog && keyHandler);
    keyHandler->forceActiveFocus();
    QVERIFY(press(Qt::Key_N, [&] { return dialog->property("opened").toBool(); }));
    keyHandler->forceActiveFocus();
    setQuestion(QStringLiteral("Edited?"));
    QVERIFY(press(Qt::Key_Z, [&] { return question() == QStringLiteral("Edited?"); }, Qt::ControlModifier));
    QCOMPARE(question(), QStringLiteral("Edited?"));
    QVERIFY(press(Qt::Key_Escape, [&] { return !dialog->property("opened").toBool(); }));
    QVERIFY(press(Qt::Key_Z, [&] { return question() == QStringLiteral("Question?"); }, Qt::ControlModifier));
    QCOMPARE(question(), QStringLiteral("Question?"));

    // An open Deck selector is another keyboard owner, with its own Escape.
    QVERIFY(press(Qt::Key_BracketRight, [&] {
        QQuickItem *picker = view.item(QStringLiteral("homeDeckSelector"));
        return picker && picker->property("open").toBool();
    }));
    QQuickItem *picker = view.item(QStringLiteral("homeDeckSelector"));
    QVERIFY(picker && picker->property("open").toBool());
    setQuestion(QStringLiteral("Edited?"));
    QVERIFY(press(Qt::Key_Z, [&] { return question() == QStringLiteral("Edited?"); }, Qt::ControlModifier));
    QCOMPARE(question(), QStringLiteral("Edited?"));
    QVERIFY(press(Qt::Key_Escape, [&] { return !picker->property("open").toBool(); }));
    QVERIFY(!picker->property("open").toBool());
    QVERIFY(press(Qt::Key_Z, [&] { return question() == QStringLiteral("Question?"); }, Qt::ControlModifier));
    QCOMPARE(question(), QStringLiteral("Question?"));
}

void TestBackend::qmlStudyBSelectsCurrentCardInCurrentDeck() {
    StudyViewFixture fixture;
    QVERIFY(fixture.initialize());
    QVERIFY(fixture.createDeck());
    for (int i = 0; i < 3; ++i)
        QVERIFY(fixture.createCard(QStringLiteral("Q%1").arg(i), "A", "basic", {}));
    fixture.selectDeck();
    QVERIFY(fixture.loadWindow());
    auto *window = fixture.window();
    QVERIFY(window);

    // Both Study screens share the shortcut, and the highlight follows the
    // Flashcard id rather than the Library's saved row.
    for (const QString &mode : {QStringLiteral("review"), QStringLiteral("cram")}) {
        QVERIFY(fixture.enterStudy(mode));
        const QString currentId = fixture.backend.currentCardId();
        QVERIFY(!currentId.isEmpty());
        const int currentIndex = cardIndexForId(fixture.backend, currentId);
        QVERIFY(currentIndex >= 0);
        const int savedIndex = (currentIndex + 1) % fixture.backend.cardList().size();
        window->setProperty("cardIndex", savedIndex);
        QVERIFY(
            QTest::qWaitFor([&]() { return fixture.view->window->property("cardIndex").toInt() == savedIndex; }, 1000));

        QTest::keyClick(window, Qt::Key_B);
        QVERIFY(waitForScreen(*fixture.view, QStringLiteral("library")));
        QCOMPARE(fixture.view->window->property("cardIndex").toInt(), currentIndex);
        QCOMPARE(selectedCardId(*fixture.view), currentId);
        QCOMPARE(fixture.backend.currentDeck(), QStringLiteral("Study"));

        QTest::keyClick(window, Qt::Key_B);
        QVERIFY(waitForScreen(*fixture.view, QStringLiteral("study")));
        QCOMPARE(fixture.backend.currentCardId(), currentId);
    }
}

void TestBackend::qmlStudyBClearsHidingFilterOnlyWhenNeeded() {
    StudyViewFixture fixture;
    QVERIFY(fixture.initialize());
    QVERIFY(fixture.createDeck());
    QVERIFY(fixture.createCard("alpha question", "A", "basic", "red"));
    QVERIFY(fixture.createCard("beta question", "B", "basic", "blue"));
    fixture.selectDeck();
    QVERIFY(fixture.loadWindow());
    auto *window = fixture.window();
    QVERIFY(window);
    QVERIFY(fixture.enterStudy(QStringLiteral("cram")));

    const QString currentId = fixture.backend.currentCardId();
    QVERIFY(!currentId.isEmpty());
    const QString currentQuestion = cardFieldForId(fixture.backend, currentId, QStringLiteral("question"));
    QVERIFY(!currentQuestion.isEmpty());

    fixture.backend.setCardFilter(QStringLiteral("no-such-card"));
    QVERIFY(fixture.backend.cardList().isEmpty());
    QTest::keyClick(window, Qt::Key_B);
    QVERIFY(waitForScreen(*fixture.view, QStringLiteral("library")));
    QCOMPARE(fixture.backend.cardFilter(), QString());
    QCOMPARE(fixture.view->window->property("cardIndex").toInt(), cardIndexForId(fixture.backend, currentId));
    QCOMPARE(selectedCardId(*fixture.view), currentId);

    QTest::keyClick(window, Qt::Key_B);
    QVERIFY(waitForScreen(*fixture.view, QStringLiteral("study")));

    // A filter that still contains the Flashcard is left alone.
    fixture.backend.setCardFilter(currentQuestion);
    QVERIFY(cardIndexForId(fixture.backend, currentId) >= 0);
    QTest::keyClick(window, Qt::Key_B);
    QVERIFY(waitForScreen(*fixture.view, QStringLiteral("library")));
    QCOMPARE(fixture.backend.cardFilter(), currentQuestion);
    QCOMPARE(selectedCardId(*fixture.view), currentId);
}

void TestBackend::qmlStudyBFromEmptyStudyOpensUnselectedLibraryAndReturns() {
    ScopedEnv delay("OMACARDS_AGAIN_DELAY_MS", "2000");
    StudyViewFixture fixture;
    QVERIFY(fixture.initialize());
    QVERIFY(fixture.createDeck());
    QVERIFY(fixture.createCard(QStringLiteral("Q1"), QStringLiteral("A1"), QStringLiteral("basic"), {}));
    fixture.selectDeck();
    QVERIFY(fixture.loadWindow());
    auto *window = fixture.window();
    QVERIFY(window);
    QVERIFY(fixture.enterStudy(QStringLiteral("review")));

    // Rate the only card until the Study screen reaches its end state, while
    // the Current Deck still has a visible row in the Library.
    QTest::keyClick(window, Qt::Key_Space);
    QVERIFY(waitForShowingAnswer(fixture, true));
    QTest::keyClick(window, Qt::Key_1);
    QVERIFY(waitForReviewed(fixture, 1));
    QVERIFY(waitForHasCard(fixture, true));
    QTest::keyClick(window, Qt::Key_Space);
    QVERIFY(waitForShowingAnswer(fixture, true));
    QTest::keyClick(window, Qt::Key_2);
    QVERIFY(waitForReviewed(fixture, 2));
    QVERIFY(waitForHasCard(fixture, false));
    QVERIFY(waitForStudyEmptyText(fixture, QStringLiteral("All caught up.")));
    QQuickItem *empty = fixture.item(QStringLiteral("studyEmptyMessage"));
    QVERIFY(empty);
    QVERIFY(waitForVisible(empty, true));

    fixture.backend.setCardFilter(QStringLiteral("Q1"));
    QVERIFY(fixture.backend.cardList().size() == 1);
    QTest::keyClick(window, Qt::Key_B);
    QVERIFY(waitForScreen(*fixture.view, QStringLiteral("library")));
    QCOMPARE(fixture.view->window->property("cardIndex").toInt(), -1);
    QVERIFY(selectedCardId(*fixture.view).isEmpty());
    QCOMPARE(fixture.backend.cardFilter(), QStringLiteral("Q1"));

    // Escape now clears the visible filter before leaving the Library, then a
    // second Escape returns to the empty Study screen.
    QTest::keyClick(window, Qt::Key_Escape);
    QVERIFY(QTest::qWaitFor([&]() { return fixture.backend.cardFilter().isEmpty(); }, 1000));
    QCOMPARE(fixture.view->screenName(), QStringLiteral("library"));
    QTest::keyClick(window, Qt::Key_Escape);
    QVERIFY(waitForScreen(*fixture.view, QStringLiteral("study")));
    QVERIFY(waitForVisible(empty, true));
    QVERIFY(studyEmptyTexts(fixture).contains(QStringLiteral("All caught up.")));
    QVERIFY(!fixture.backend.hasCard());
    QCOMPARE(fixture.backend.reviewed(), 2);
}

void TestBackend::qmlStudyLibraryReturnKeepsSessionAndScroll() {
    StudyViewFixture fixture;
    QVERIFY(fixture.initialize());
    QVERIFY(fixture.createDeck());
    QVERIFY(fixture.createCard("Question?", manyCardLines(30), "basic", {}));
    QVERIFY(fixture.createCard("Second question", "short", "basic", {}));
    fixture.selectDeck();
    QVERIFY(fixture.loadWindow());
    auto *window = fixture.window();
    QVERIFY(window);
    QVERIFY(fixture.enterStudy(QStringLiteral("review")));

    QTest::keyClick(window, Qt::Key_Space);
    QVERIFY(waitForShowingAnswer(fixture, true));
    auto *scroll = fixture.item(QStringLiteral("flashcardViewport"));
    QVERIFY(scroll);
    auto *flickable = scroll->property("contentItem").value<QQuickItem *>();
    QVERIFY(flickable);
    flickable->setProperty("contentY", 72.0);
    QVERIFY(waitForContentY(flickable, 72.0));

    const QString currentId = fixture.backend.currentCardId();
    const bool showingAnswer = fixture.backend.showingAnswer();
    const int reviewed = fixture.backend.reviewed();
    const int good = fixture.backend.good();
    const QVariantList boxes = fixture.backend.property("boxDistribution").toList();
    const qreal scrollY = flickable->property("contentY").toReal();
    QVERIFY(scrollY > 0.0);
    const auto assertStudyUnchanged = [&]() {
        QCOMPARE(fixture.backend.currentCardId(), currentId);
        QCOMPARE(fixture.backend.showingAnswer(), showingAnswer);
        QCOMPARE(fixture.backend.reviewed(), reviewed);
        QCOMPARE(fixture.backend.good(), good);
        QCOMPARE(fixture.backend.property("boxDistribution").toList(), boxes);
        QVERIFY(waitForContentY(flickable, scrollY));
    };

    QTest::keyClick(window, Qt::Key_B);
    QVERIFY(waitForScreen(*fixture.view, QStringLiteral("library")));
    assertStudyUnchanged();
    QTest::keyClick(window, Qt::Key_B);
    QVERIFY(waitForScreen(*fixture.view, QStringLiteral("study")));
    assertStudyUnchanged();

    QTest::keyClick(window, Qt::Key_B);
    QVERIFY(waitForScreen(*fixture.view, QStringLiteral("library")));
    QTest::keyClick(window, Qt::Key_Escape);
    QVERIFY(waitForScreen(*fixture.view, QStringLiteral("study")));
    assertStudyUnchanged();

    QTest::keyClick(window, Qt::Key_B);
    QVERIFY(waitForScreen(*fixture.view, QStringLiteral("library")));
    QTest::keyClick(window, Qt::Key_Slash);
    QQuickItem *focused = window->activeFocusItem();
    QVERIFY(focused);
    QVERIFY2(focused->property("placeholderText").toString().contains(QStringLiteral("Search")),
             qPrintable(focused->property("placeholderText").toString()));
    QTest::keyClick(window, Qt::Key_Escape);
    QVERIFY(waitForScreen(*fixture.view, QStringLiteral("study")));
    assertStudyUnchanged();
}

void TestBackend::qmlStudyBShortcutRespectsKeyboardOwners() {
    StudyViewFixture fixture;
    QVERIFY(fixture.initialize());
    QVERIFY(fixture.createDeck());
    QVERIFY(fixture.createCard("Question?", "A", "basic", {}));
    fixture.selectDeck();
    QVERIFY(fixture.loadWindow());
    auto *window = fixture.window();
    QVERIFY(window);
    QVERIFY(fixture.enterStudy(QStringLiteral("cram")));

    QTest::keyClick(window, Qt::Key_BracketRight);
    QVERIFY(waitForPickerOpen(*fixture.view, QStringLiteral("studyDeckSelector"), true));
    QTest::keyClick(window, Qt::Key_B);
    QCOMPARE(fixture.view->screenName(), QStringLiteral("study"));
    QVERIFY(fixture.view->item(QStringLiteral("studyDeckSelector"))->property("open").toBool());
    QTest::keyClick(window, Qt::Key_Escape);
    QVERIFY(waitForPickerOpen(*fixture.view, QStringLiteral("studyDeckSelector"), false));

    window->setProperty("helpVisible", true);
    QTest::keyClick(window, Qt::Key_B);
    QCOMPARE(fixture.view->screenName(), QStringLiteral("study"));
    QVERIFY(window->property("helpVisible").toBool());
    QTest::keyClick(window, Qt::Key_Escape);
    QVERIFY(!window->property("helpVisible").toBool());

    QTest::keyClick(window, Qt::Key_N);
    QObject *dialog = window->findChild<QObject *>(QStringLiteral("newCardDialog"));
    QVERIFY(dialog);
    QVERIFY(QTest::qWaitFor([&]() { return dialog->property("opened").toBool(); }, 1000));
    QTest::keyClick(window, Qt::Key_B);
    QCOMPARE(fixture.view->screenName(), QStringLiteral("study"));
    QVERIFY(dialog->property("opened").toBool());
    QTest::keyClick(window, Qt::Key_Escape);
    QVERIFY(QTest::qWaitFor([&]() { return !dialog->property("opened").toBool(); }, 1000));
}

void TestBackend::qmlStudyLibraryHomeButtonAndHelpRow() {
    StudyViewFixture fixture;
    QVERIFY(fixture.initialize());
    QVERIFY(fixture.createDeck());
    QVERIFY(fixture.createCard("Question?", "A", "basic", {}));
    fixture.selectDeck();
    QVERIFY(fixture.loadWindow());
    auto *window = fixture.window();
    QVERIFY(window);
    QVERIFY(fixture.enterStudy(QStringLiteral("cram")));

    QTest::keyClick(window, Qt::Key_B);
    QVERIFY(waitForScreen(*fixture.view, QStringLiteral("library")));
    QQuickItem *homeButton = visibleHomeButton(*fixture.view);
    QVERIFY(homeButton);
    QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, centerInWindow(window, homeButton));
    QVERIFY(waitForScreen(*fixture.view, QStringLiteral("home")));

    // Home keeps the shortcut it has always had, including returning from a
    // Library opened there.
    QTest::keyClick(window, Qt::Key_B);
    QVERIFY(waitForScreen(*fixture.view, QStringLiteral("library")));
    QTest::keyClick(window, Qt::Key_B);
    QVERIFY(waitForScreen(*fixture.view, QStringLiteral("home")));

    window->setProperty("helpVisible", true);
    QQuickItem *row = fixture.view->visualItem(QStringLiteral("helpBrowseLibraryRow"));
    QVERIFY(row);
    QVERIFY(waitForVisible(row, true));
    QQuickItem *line = fixture.view->visualItem(QStringLiteral("helpBrowseLibraryRowText"));
    QVERIFY(line);
    const QString text = line->property("text").toString();
    for (const QString &part : {QStringLiteral("Current Deck"), QStringLiteral("Flashcard"), QStringLiteral("Study"),
                                QStringLiteral("Escape")}) {
        QVERIFY2(text.contains(part), qPrintable(QStringLiteral("missing '%1' in: %2").arg(part, text)));
    }
}

void TestBackend::qmlStudyEmptyImagesShowAltOrNothing() {
    StudyViewFixture fixture;
    QVERIFY(fixture.initialize());
    QVERIFY(fixture.createDeck());
    QVERIFY(fixture.createCard(QStringLiteral("<img alt=\"Diagram\" src=\"\"> then <img alt=\"\" src=\"\">"),
                               QStringLiteral("A pictureless answer")));
    fixture.selectDeck();

    QVERIFY(fixture.loadWindow());
    QVERIFY(fixture.enterStudy(QStringLiteral("review")));

    auto *question = fixture.item(QStringLiteral("studyQuestionLabel"));
    QVERIFY(question);
    const QString text = question->property("text").toString();
    QVERIFY2(!text.contains(QStringLiteral("<img")), qPrintable(text));
    QVERIFY2(!text.contains(QStringLiteral("alt=")), qPrintable(text));
    QVERIFY2(text.contains(QStringLiteral("Diagram")), qPrintable(text));
    QVERIFY2(text.contains(QStringLiteral("then")), qPrintable(text));
}

void TestBackend::qmlStudyCardActionsMenuIsKeyboardReachable() {
    StudyViewFixture fixture;
    QVERIFY(fixture.initialize());
    QVERIFY(fixture.createDeck());
    QVERIFY(fixture.createCard("Question", "Answer"));
    fixture.selectDeck();

    QVERIFY(fixture.loadWindow());
    auto *window = fixture.window();
    QVERIFY(window);
    QVERIFY(fixture.enterStudy(QStringLiteral("review")));
    const QString cardId = fixture.backend.currentCardId();
    QVERIFY(!cardId.isEmpty());

    auto *button = fixture.item(QStringLiteral("studyCardMenuButton"));
    QVERIFY(button);
    QVERIFY(button->isEnabled());

    QTest::keyClick(window, Qt::Key_M);
    auto *dialog = window->findChild<QObject *>(QStringLiteral("studyCardDialog"));
    QVERIFY(dialog);
    QVERIFY(QTest::qWaitFor([&]() { return dialog->property("opened").toBool(); }, 1000));
    QVERIFY(fixture.item(QStringLiteral("studyPauseCardButton"))->isVisible());
    QVERIFY(fixture.item(QStringLiteral("studySuspendCardButton"))->isVisible());
    QVERIFY(fixture.item(QStringLiteral("studyDeleteCardButton"))->isVisible());

    QTest::keyClick(window, Qt::Key_Escape);
    QVERIFY(QTest::qWaitFor([&]() { return !dialog->property("opened").toBool(); }, 1000));
    QCOMPARE(fixture.backend.currentCardId(), cardId);
}

void TestBackend::backendPausesSuspendsAndDeletesCards() {
    QTemporaryDir dir;
    Backend backend(dir.path(), dir.filePath("state.db"));
    QString error;
    QVERIFY(backend.initialize(&error));
    QVERIFY(backend.createDeck("Actions", &error));
    for (int i = 0; i < 3; ++i)
        QVERIFY(backend.createCard("Actions", QString("Q%1").arg(i), "A", "basic", {}, &error));
    backend.selectDeck("Actions");
    QCOMPARE(backend.counts(CountScope::allDecks()).dueNow(), 3);

    const QString paused = backend.currentCardId();
    QVERIFY(!paused.isEmpty());
    backend.pauseCurrentCard();
    QCOMPARE(backend.counts(CountScope::allDecks()).dueNow(), 2);
    QVERIFY(backend.currentCardId() != paused);
    const CardFlag pauseFlag = backend.store().cardFlags().value(paused);
    QVERIFY(pauseFlag.pausedUntil > QDateTime::currentMSecsSinceEpoch());

    const QString suspended = backend.currentCardId();
    backend.suspendCurrentCard();
    QCOMPARE(backend.deckSuspended(), 1);
    QCOMPARE(backend.counts(CountScope::allDecks()).dueNow(), 1);
    QVERIFY(backend.currentCardId() != suspended);

    backend.unsuspendAllCards();
    QCOMPARE(backend.deckSuspended(), 0);
    QCOMPARE(backend.counts(CountScope::allDecks()).dueNow(), 2); // the paused Card stays out for today

    const QString deleted = backend.currentCardId();
    QVERIFY(!deleted.isEmpty());
    backend.removeCurrentCard();
    QCOMPARE(backend.counts(CountScope::allDecks()).dueNow(), 1);
    QCOMPARE(backend.cardList().size(), 2);
}

void TestBackend::qmlScreenOrderAndRadiusHaveOneSource() {
    QTemporaryDir dir;
    Backend backend(dir.path(), dir.filePath("state.db"));
    QString error;
    QVERIFY(backend.initialize(&error));

    MainWindowHarness view(backend);
    QVERIFY(view.window);
    auto *window = qobject_cast<QQuickWindow *>(view.window);
    QVERIFY(window);
    QVERIFY(QTest::qWaitForWindowExposed(window));

    const QVariantList order = window->property("screenOrder").toList();
    QCOMPARE(order, QVariantList({QStringLiteral("home"), QStringLiteral("study"), QStringLiteral("library"),
                                  QStringLiteral("settings")}));
    QQuickItem *stack = view.item(QStringLiteral("screenStack"));
    QVERIFY(stack);
    for (int i = 0; i < order.size(); ++i) {
        window->setProperty("screen", order.at(i).toString());
        QVERIFY(QTest::qWaitFor(
            [&]() {
                return window->property("screenIndex").toInt() == i && stack->property("currentIndex").toInt() == i;
            },
            1000));
        QCOMPARE(window->property("screenIndex").toInt(), i);
        QCOMPARE(stack->property("currentIndex").toInt(), i);
    }

    QVariant capped;
    QVERIFY(
        QMetaObject::invokeMethod(view.window, "clampedRadius", Q_RETURN_ARG(QVariant, capped), Q_ARG(QVariant, 7)));
    QCOMPARE(capped.toInt(), qMin(7, view.theme.radius()));
}

void TestBackend::backendTestModeScoresMissesAndReusesThem() {
    QTemporaryDir dir;
    Backend backend(dir.path(), dir.filePath("state.db"));
    QString error;
    QVERIFY(backend.initialize(&error));
    QVERIFY(backend.createDeck("Test", &error));
    QVERIFY(backend.createCard("Test", "one", "ONE", "basic", {}, &error));
    QVERIFY(backend.createCard("Test", "two", "TWO", "basic", {}, &error));
    QVERIFY(backend.createCard("Test", "three", "THREE", "basic", {}, &error));
    backend.selectDeck("Test");

    backend.startTest();
    QCOMPARE(backend.mode(), QString("test"));
    QCOMPARE(backend.testSize(), 3);
    QVERIFY(!backend.testFinished());

    // Miss the first presented Card and pass the rest. The queue is shuffled,
    // so the test reads the question rather than assuming deck order.
    QString missedQuestion;
    while (backend.hasCard()) {
        if (missedQuestion.isEmpty()) {
            missedQuestion = backend.question();
            backend.rate(static_cast<int>(Rating::Again));
        } else {
            backend.rate(static_cast<int>(Rating::Good));
        }
    }
    QVERIFY(backend.testFinished());
    QCOMPARE(backend.testCorrect(), 2);
    QCOMPARE(backend.testMissed().size(), 1);
    QCOMPARE(backend.testMissed().first().toMap().value("question").toString(), missedQuestion);
    // Nothing was scheduled: every Card is still New.
    QCOMPARE(backend.deckNew(), 3);

    // The summary's Cram action keeps only the missed Card.
    backend.studyTestMissed();
    QCOMPARE(backend.mode(), QString("cram"));
    QVERIFY(backend.hasCard());
    QCOMPARE(backend.question(), missedQuestion);

    // The other action copies the miss into its own Deck and switches to it.
    QVERIFY(backend.createDeckFromTestMissed("Misses"));
    QCOMPARE(backend.currentDeck(), QString("Misses"));
    QCOMPARE(backend.totalCards(), 4);
    const QVariantList misses = backend.cardList();
    QCOMPARE(misses.size(), 1);
    QCOMPARE(misses.first().toMap().value("question").toString(), missedQuestion);
    // The source Deck keeps all three Cards.
    const QVariantList decks = backend.deckSummaries();
    for (const QVariant &entry : decks) {
        const QVariantMap deck = entry.toMap();
        if (deck.value("name").toString() == QStringLiteral("Test"))
            QCOMPARE(deck.value("cards").toInt(), 3);
    }
}

void TestBackend::qmlTestShortcutAndSlashHelp() {
    QTemporaryDir dir;
    Backend backend(dir.path(), dir.filePath("state.db"));
    QString error;
    QVERIFY(backend.initialize(&error));
    QVERIFY(backend.createDeck("Keys", &error));
    QVERIFY(backend.createCard("Keys", "Q1", "A1", "basic", {}, &error));
    backend.selectDeck("Keys");

    MainWindowHarness view(backend);
    QVERIFY(view.window);
    auto *window = qobject_cast<QQuickWindow *>(view.window);
    QVERIFY(window);
    QVERIFY(QTest::qWaitForWindowExposed(window));

    // A on Home studies every Deck's due Cards.
    QTest::keyClick(window, Qt::Key_A);
    QVERIFY(waitForScreen(view, QStringLiteral("study")));
    QVERIFY(backend.allDueSession());
    QTest::keyClick(window, Qt::Key_Escape);
    QVERIFY(waitForScreen(view, QStringLiteral("home")));

    // T on Home starts a Test of the Current Deck.
    QTest::keyClick(window, Qt::Key_T);
    QVERIFY(waitForScreen(view, QStringLiteral("study")));
    QCOMPARE(backend.mode(), QString("test"));
    QTest::keyClick(window, Qt::Key_Escape);
    QVERIFY(waitForScreen(view, QStringLiteral("home")));

    // Slash opens help on a screen with no slash action, and closes it again.
    QTest::keyClick(window, Qt::Key_Slash);
    QVERIFY(QTest::qWaitFor([&] { return view.window->property("helpVisible").toBool(); }, 1000));
    QTest::keyClick(window, Qt::Key_Slash);
    QVERIFY(QTest::qWaitFor([&] { return !view.window->property("helpVisible").toBool(); }, 1000));

    // The Library claims slash for search, so help stays shut there.
    QVERIFY(QMetaObject::invokeMethod(view.window, "openLibrary"));
    QVERIFY(waitForScreen(view, QStringLiteral("library")));
    QTest::keyClick(window, Qt::Key_Slash);
    QVERIFY(!view.window->property("helpVisible").toBool());
    QQuickItem *search = view.item(QStringLiteral("librarySearch"));
    QVERIFY(search);
    QVERIFY(QTest::qWaitFor([&] { return search->hasActiveFocus(); }, 1000));
}

void TestBackend::qmlLibraryBrowsesWithoutSwitching() {
    QTemporaryDir dir;
    Backend backend(dir.path(), dir.filePath("state.db"));
    QString error;
    QVERIFY(backend.initialize(&error));
    QVERIFY(backend.createDeck("Alpha", &error));
    QVERIFY(backend.createCard("Alpha", "alpha card", "A", "basic", {}, &error));
    QVERIFY(backend.createDeck("Beta", &error));
    QVERIFY(backend.createCard("Beta", "beta one", "B1", "basic", {}, &error));
    QVERIFY(backend.createCard("Beta", "{{c1::beta}} two", "B2", "cloze", {}, &error));
    backend.selectDeck("Alpha");

    MainWindowHarness view(backend);
    QVERIFY(view.window);
    QObject *libraryWindow = view.window;
    QVERIFY(QMetaObject::invokeMethod(libraryWindow, "openLibrary"));
    QVERIFY(waitForScreen(view, QStringLiteral("library")));

    // Exactly one row carries the Current Deck's check.
    const auto currentMark = [&](int row) {
        const QString name = QStringLiteral("libraryDeckCurrentMark%1").arg(row);
        QQuickItem *mark = view.item(name);
        return mark ? mark : view.visualItem(name);
    };
    QVERIFY(QTest::qWaitFor([&] { return currentMark(0) != nullptr; }, 1000));
    int visibleMarks = 0;
    for (int row = 0; row < backend.deckSummaries().size(); ++row) {
        QQuickItem *mark = currentMark(row);
        if (mark && mark->isVisible())
            ++visibleMarks;
    }
    QCOMPARE(visibleMarks, 1);
    QCOMPARE(backend.currentDeck(), QString("Alpha"));

    // Browsing Beta shows its Cards and leaves the Current Deck alone.
    QVERIFY(QMetaObject::invokeMethod(libraryWindow, "browseDeck", Q_ARG(QVariant, QString("Beta"))));
    QCOMPARE(backend.currentDeck(), QString("Alpha"));
    QCOMPARE(backend.libraryDeck(), QString("Beta"));
    QCOMPARE(backend.libraryCardList().size(), 2);
    QCOMPARE(backend.cardList().size(), 1);
    QQuickItem *switcher = view.item(QStringLiteral("librarySwitchDeckButton"));
    QVERIFY(switcher);
    QVERIFY(switcher->isVisible());
    // The preview reads the Flashcard text, so a Cloze row hides its marker.
    const QVariantList browsed = backend.libraryCardList();
    QCOMPARE(browsed.at(1).toMap().value("displayQuestion").toString(), QString("[\u2026] two"));

    // The Switch action commits the browsed Deck.
    QVERIFY(QMetaObject::invokeMethod(libraryWindow, "switchToBrowsedDeck"));
    QCOMPARE(backend.currentDeck(), QString("Beta"));
    QCOMPARE(backend.libraryDeck(), QString());
    QCOMPARE(backend.cardList().size(), 2);

    // A preview opens read-only on the selected Card.
    const QVariant card = backend.libraryCardList().first();
    QVERIFY(QMetaObject::invokeMethod(libraryWindow, "previewCard", Q_ARG(QVariant, card)));
    QObject *preview = view.window->findChild<QObject *>(QStringLiteral("cardPreviewDialog"));
    QVERIFY(preview);
    QVERIFY(QTest::qWaitFor([&] { return preview->property("opened").toBool(); }, 1000));
    QCOMPARE(preview->property("previewQuestion").toString(), card.toMap().value("displayQuestion").toString());
    QCOMPARE(preview->property("previewAnswer").toString(), card.toMap().value("displayAnswer").toString());
}
