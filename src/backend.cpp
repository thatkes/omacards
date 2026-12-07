// Backend is the QML/CLI facade: it validates input, keeps the current deck
// and settings, and forwards state from the repository, planner and session.
#include "backend.h"

#include "importer.h"
#include "mathrender.h"

#include <QDateTime>
#include <QDesktopServices>
#include <QFileInfo>
#include <QStandardPaths>
#include <QUrl>

#include <algorithm>
#include <utility>

namespace {
QString defaultDataDirectory() {
    // Use a deterministic base directory that does not depend on whether
    // QCoreApplication::setOrganizationName() has been called yet: the GUI
    // sets it to "omarchy", while the headless CLI path returns before that,
    // which previously made the two resolve different decks directories.
    return QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation) + "/omacards";
}

QString defaultDecksDirectory() {
    const QString fromEnv = qEnvironmentVariable("OMACARDS_DECKS_DIR");
    return fromEnv.isEmpty() ? defaultDataDirectory() + "/decks" : fromEnv;
}

QString defaultDatabasePath() {
    const QString fromEnv = qEnvironmentVariable("OMACARDS_STATE_DB");
    return fromEnv.isEmpty() ? defaultDataDirectory() + "/state.db" : fromEnv;
}

} // namespace

Backend::Backend(const QString &decksDirectory, const QString &databasePath, CramOrder cramOrder, QObject *parent,
                 int watcherDebounceMs)
    : QObject(parent), m_store(databasePath.isEmpty() ? defaultDatabasePath() : databasePath), m_ratingStore(m_store),
      m_ratings(m_ratingStore), m_deckRepo(decksDirectory.isEmpty() ? defaultDecksDirectory() : decksDirectory, m_store,
                                           m_history, this, watcherDebounceMs),
      m_plannerStore(m_store), m_planner(m_plannerStore),
      m_session(m_deckRepo, m_planner, m_ratings, std::move(cramOrder), this) {
    connect(&m_deckRepo, &DeckRepository::reloadRequested, this, &Backend::refresh);
    connect(&m_deckRepo, &DeckRepository::errorOccurred, &m_session, &StudySession::reportError);
    connect(&m_deckRepo, &DeckRepository::historyChanged, this, &Backend::historyChanged);
    connect(&m_deckRepo, &DeckRepository::statusMessage, &m_session, &StudySession::setStatus);
    connect(&m_session, &StudySession::modeChanged, this, &Backend::modeChanged);
    connect(&m_session, &StudySession::cardChanged, this, &Backend::cardChanged);
    connect(&m_session, &StudySession::dueCountChanged, this, &Backend::dueCountChanged);
    // The Review button's label depends on both the live queue and the
    // planner's deck-scoped allowance; either can change without a mode switch.
    connect(&m_session, &StudySession::cardChanged, this, &Backend::reviewActionChanged);
    connect(&m_session, &StudySession::dueCountChanged, this, &Backend::reviewActionChanged);
    connect(&m_session, &StudySession::statusChanged, this, &Backend::reviewActionChanged);
    connect(this, &Backend::decksChanged, this, &Backend::reviewActionChanged);
    connect(this, &Backend::settingsChanged, this, &Backend::reviewActionChanged);
    // Direct connections run in connection order, so subscribers to the
    // forwarded signal see box counts refreshed from the settled session.
    connect(&m_session, &StudySession::statsChanged, this, &Backend::refreshBoxDistributionCache);
    connect(&m_session, &StudySession::statsChanged, this, &Backend::statsChanged);
    connect(&m_session, &StudySession::statusChanged, this, &Backend::statusChanged);
    connect(&m_session, &StudySession::errorOccurred, this, &Backend::errorOccurred);
}

std::unique_ptr<Backend> Backend::fromEnvironment(QObject *parent) {
    return std::make_unique<Backend>(defaultDecksDirectory(), defaultDatabasePath(), CramOrder{}, parent);
}

bool Backend::initialize(QString *error) {
    if (!m_deckRepo.initialize(error))
        return false;

    if (!m_store.open(error)) {
        m_session.reportError(tr("Cannot open state database: %1").arg(m_store.path()));
        return false;
    }
    m_persistedDeck = m_store.currentDeck();
    m_currentDeck = m_persistedDeck;
    m_lastStudied = m_store.deckLastStudied();
    // Store::open copies legacy values forward; the nested fallback also
    // covers databases read without that migration step.
    const QString allowance =
        m_store.setting(QStringLiteral("new_card_allowance"),
                        m_store.setting(QStringLiteral("new_per_day"), QString::number(Config::kDefaultNewPerDay)));
    m_newCardAllowance = qBound(0, allowance.toInt(), Config::kMaxNewPerDay);
    m_desiredRetention =
        qBound(Config::kMinRetention,
               m_store.setting("desired_retention", QString::number(Config::kDefaultRetention)).toDouble(),
               Config::kMaxRetention);
    m_dayStartHour = qBound(Config::kMinDayStartHour,
                            m_store.setting("day_start_hour", QString::number(Config::kDefaultDayStartHour)).toInt(),
                            Config::kMaxDayStartHour);
    m_deckRepo.watchDirectory();
    refresh();
    return true;
}

int Backend::newCardsOnStudyDay(const QString &deckName) const {
    const QString scope = deckName.isEmpty() ? m_currentDeck : deckName;
    return m_store.newCardsOnStudyDay(m_dayStartHour, scope);
}

int Backend::newRemaining(const QString &deckId) const {
    const QString target = deckId.isEmpty() ? m_currentDeck : deckId;
    return m_planner.counts(CountScope::deck(target)).newRemaining;
}

QString Backend::reviewButtonLabel() const {
    return canAddNew() ? tr("Add 5") : tr("Review");
}

void Backend::reviewWhenEmpty(int count) {
    // The action is only meaningful in a live Review Study session with no ready
    // card. QML keeps the normal start-study path for every other case.
    if (m_mode != StudyMode::Review || m_session.hasCard())
        return;
    if (m_allDueSession) {
        // R after an All-decks session is the ordinary Current Deck action.
        setAllDueSession(false);
        m_session.rebuild(m_currentDeck);
    }
    m_session.reviewWhenEmpty(count);
}

void Backend::startAllDue() {
    if (m_mode != StudyMode::Review) {
        m_mode = StudyMode::Review;
        m_session.setMode(QStringLiteral("review"));
    }
    // One fresh Review Study session with the planner's unfiltered availability.
    // An empty deck name is the existing "every Deck" scope; Current Deck stays
    // put so the selector, Library and settings keep their usual default.
    // The flag keeps that scope when a deck-file watcher rebuilds the queue.
    setAllDueSession(true);
    m_session.startFresh(QString());
}

void Backend::startTest() {
    // A Test always covers the Current Deck; it never widens to every Deck.
    setAllDueSession(false);
    m_mode = StudyMode::Test;
    m_session.startTest(m_currentDeck);
}

void Backend::studyTestMissed() {
    const QStringList missed = m_session.testMissedIds();
    if (missed.isEmpty())
        return;
    m_mode = StudyMode::Cram;
    m_session.startCramSubset(missed);
}

bool Backend::createDeckFromTestMissed(const QString &name) {
    // Copy the Cards before creating the Deck: creation switches Deck and
    // clears the live Test state, including the miss list this reads.
    QVector<CardDraft> drafts;
    for (const QString &id : m_session.testMissedIds()) {
        const Card *card = m_deckRepo.cardById(id);
        if (!card)
            continue;
        drafts << CardDraft{card->question, card->answer, Domain::toString(card->type), card->tags};
    }
    if (drafts.isEmpty())
        return false;
    QString error;
    if (!createDeck(name, &error)) {
        m_session.reportError(error);
        return false;
    }
    QStringList createdIds;
    if (!createCards(name, drafts, nullptr, &createdIds, &error)) {
        m_session.reportError(error);
        return false;
    }
    m_session.setStatus(tr("Created %1 with %2 missed cards").arg(name).arg(drafts.size()));
    return true;
}

QVariantList Backend::testMissed() {
    QVariantList result;
    for (const QString &id : m_session.testMissedIds()) {
        const Card *card = m_deckRepo.cardById(id);
        if (!card)
            continue;
        QVariantMap entry;
        entry.insert(QStringLiteral("id"), card->id);
        entry.insert(QStringLiteral("deck"), card->deck);
        entry.insert(QStringLiteral("question"), DeckIO::displayQuestion(*card));
        entry.insert(QStringLiteral("answer"), DeckIO::displayAnswer(*card));
        result << entry;
    }
    return result;
}

void Backend::setLibraryDeck(const QString &name) {
    // The Current Deck is the default browse target, so it stays empty here.
    const QString next = name == m_currentDeck ? QString() : name;
    if (m_libraryDeck == next)
        return;
    m_libraryDeck = next;
    emit libraryDeckChanged();
    emit cardsChanged();
}

QVariantList Backend::libraryCardList() const {
    if (m_libraryDeck.isEmpty() || m_libraryDeck == m_currentDeck)
        return cardList();
    return m_planner.cardList(m_libraryDeck, m_cardFilter, tr("new"), tr("due now"));
}

void Backend::setAllDueSession(bool on) {
    if (m_allDueSession == on)
        return;
    m_allDueSession = on;
    emit allDueSessionChanged();
}

void Backend::refresh() {
    invalidateDerivedLists();
    m_deckRepo.load(&m_currentDeck);
    // A browsed Deck can disappear or be renamed on disk; fall back to the
    // Current Deck instead of showing a Deck that is no longer there.
    if (!m_libraryDeck.isEmpty() && !m_deckRepo.deckByName(m_libraryDeck)) {
        m_libraryDeck.clear();
        emit libraryDeckChanged();
    }
    // A stored Deck can vanish between launches. load() picks a usable one;
    // remember that fallback so the selector and the next launch agree.
    if (m_currentDeck != m_persistedDeck)
        recordDeckSelection(m_currentDeck);
    m_planner.setDecks(m_deckRepo.deckData());
    m_planner.configure(m_newCardAllowance, m_dayStartHour);
    QString storeError;
    if (!m_planner.refresh(&storeError))
        m_session.reportError(tr("Cannot read scheduling state: %1").arg(storeError));

    emit decksChanged();
    emit currentDeckChanged();
    emit cardsChanged();
    m_session.updateDueCount();
    m_session.rebuild(m_allDueSession ? QString() : m_currentDeck);
    refreshBoxDistributionCache();
}

void Backend::undo() {
    if (!m_history.canUndo()) {
        m_session.setStatus(tr("Nothing to undo"));
        return;
    }
    QString error;
    QString description;
    if (!m_deckRepo.undo(&error, &description))
        return;
    refresh();
    m_session.setStatus(tr("Undid %1").arg(description));
}

void Backend::redo() {
    if (!m_history.canRedo()) {
        m_session.setStatus(tr("Nothing to redo"));
        return;
    }
    QString error;
    QString description;
    if (!m_deckRepo.redo(&error, &description))
        return;
    refresh();
    m_session.setStatus(tr("Redid %1").arg(description));
}

void Backend::setCardFilter(const QString &filter) {
    if (m_cardFilter == filter)
        return;
    m_cardFilter = filter;
    invalidateDerivedLists();
    emit cardFilterChanged();
    emit cardsChanged();
}

void Backend::setNewCardAllowance(int count) {
    const int clean = qBound(Config::kMinNewPerDay, count, Config::kMaxNewPerDay);
    if (m_newCardAllowance == clean)
        return;
    m_newCardAllowance = clean;
    invalidateDerivedLists();
    m_store.setSetting(QStringLiteral("new_card_allowance"), QString::number(clean));
    // Mirror the old key until every consumer reads the canonical one.
    m_store.setSetting(QStringLiteral("new_per_day"), QString::number(clean));
    if (!m_store.lastError().isEmpty())
        m_session.reportError(tr("Cannot save settings: %1").arg(m_store.lastError()));
    m_planner.configure(clean, m_dayStartHour);
    QString storeError;
    m_planner.updateNewAllowances(&storeError);
    if (!storeError.isEmpty())
        m_session.reportError(tr("Cannot read scheduling state: %1").arg(storeError));
    emit settingsChanged();
    m_session.rebuild(m_currentDeck);
}

void Backend::setDesiredRetention(double retention) {
    const double clean = qBound(Config::kMinRetention, retention, Config::kMaxRetention);
    if (qFuzzyCompare(m_desiredRetention, clean))
        return;
    m_desiredRetention = clean;
    m_store.setSetting(QStringLiteral("desired_retention"), QString::number(clean, 'f', 2));
    if (!m_store.lastError().isEmpty())
        m_session.reportError(tr("Cannot save settings: %1").arg(m_store.lastError()));
    emit settingsChanged();
}

void Backend::setDayStartHour(int hour) {
    const int clean = qBound(Config::kMinDayStartHour, hour, Config::kMaxDayStartHour);
    if (m_dayStartHour == clean)
        return;
    m_dayStartHour = clean;
    m_store.setSetting(QStringLiteral("day_start_hour"), QString::number(clean));
    if (!m_store.lastError().isEmpty())
        m_session.reportError(tr("Cannot save settings: %1").arg(m_store.lastError()));
    emit settingsChanged();
    // The rollover changes which cards are due and which reviews count toward
    // today, so rebuild the derived counts and the current card as well.
    refresh();
    emit cardsChanged();
}

QString Backend::mathEngine() const {
    switch (m_session.mathEngine()) {
    case MathRenderer::Engine::LatexSvg:
        return tr("LaTeX (SVG)");
    case MathRenderer::Engine::Unicode:
    case MathRenderer::Engine::None:
        return tr("Unicode fallback");
    }
    return tr("Unicode fallback");
}

void Backend::recordDeckSelection(const QString &name) {
    if (name.isEmpty())
        return;
    // A strictly increasing stamp keeps selector order stable even when a
    // learner or an agent selects several decks within the same millisecond.
    qint64 stamp = QDateTime::currentMSecsSinceEpoch();
    for (qint64 previous : m_lastStudied)
        stamp = qMax(stamp, previous + 1);
    m_lastStudied.insert(name, stamp);
    m_store.clearError();
    const bool recencySaved = m_store.setDeckLastStudied(name, stamp);
    const bool currentSaved = m_store.setCurrentDeck(name);
    m_persistedDeck = name;
    if (!recencySaved || !currentSaved || !m_store.lastError().isEmpty())
        m_session.reportError(tr("Cannot save settings: %1").arg(m_store.lastError()));
}

void Backend::selectDeck(const QString &name) {
    if (name.isEmpty() || name == m_currentDeck || !m_deckRepo.deckByName(name))
        return;
    setAllDueSession(false);
    m_currentDeck = name;
    if (!m_libraryDeck.isEmpty()) {
        m_libraryDeck.clear();
        emit libraryDeckChanged();
    }
    invalidateDerivedLists();
    recordDeckSelection(name);
    emit currentDeckChanged();
    emit cardsChanged();
    emit decksChanged();
    m_session.startFresh(m_currentDeck);
}

QVariantList Backend::boxDistribution() const {
    if (!m_boxDistributionCacheValid)
        refreshBoxDistributionCache();
    return m_boxDistributionCache;
}

QVariantList Backend::deckSummaries() const {
    if (!m_deckSummariesCacheValid) {
        m_deckSummariesCache = m_planner.deckSummaries(m_currentDeck);
        m_deckSummariesCacheValid = true;
    }
    return m_deckSummariesCache;
}

int Backend::deckSuspended() const {
    const Deck *deck = m_deckRepo.deckByName(m_currentDeck);
    if (!deck)
        return 0;
    const QHash<QString, CardFlag> flags = m_store.cardFlags();
    int suspended = 0;
    for (const Card &card : deck->cards)
        suspended += flags.value(card.id).suspended ? 1 : 0;
    return suspended;
}

QVariantList Backend::cardList() const {
    if (!m_cardListCacheValid) {
        m_cardListCache = m_planner.cardList(m_currentDeck, m_cardFilter, tr("new"), tr("due now"));
        m_cardListCacheValid = true;
    }
    return m_cardListCache;
}

QVariantList Backend::deckSelector() const {
    if (!m_deckSelectorCacheValid) {
        const QVariantList summaries = deckSummaries();
        QVariantList result;
        for (const QVariant &entry : summaries) {
            if (entry.toMap().value("name").toString() == m_currentDeck)
                result << entry;
        }
        QVector<QPair<qint64, int>> studied;
        for (int i = 0; i < summaries.size(); ++i) {
            const QString name = summaries.at(i).toMap().value("name").toString();
            if (name != m_currentDeck && m_lastStudied.contains(name))
                studied << qMakePair(m_lastStudied.value(name), i);
        }
        std::stable_sort(studied.begin(), studied.end(),
                         [](const QPair<qint64, int> &a, const QPair<qint64, int> &b) { return a.first > b.first; });
        for (const auto &entry : studied)
            result << summaries.at(entry.second);
        for (int i = 0; i < summaries.size(); ++i) {
            const QString name = summaries.at(i).toMap().value("name").toString();
            if (name != m_currentDeck && !m_lastStudied.contains(name))
                result << summaries.at(i);
        }
        m_deckSelectorCache = result;
        m_deckSelectorCacheValid = true;
    }
    return m_deckSelectorCache;
}

void Backend::invalidateDerivedLists() {
    m_cardListCacheValid = false;
    m_deckSummariesCacheValid = false;
    m_deckSelectorCacheValid = false;
    m_boxDistributionCacheValid = false;
}

void Backend::refreshBoxDistributionCache() const {
    QVariantList counts;
    for (int count : m_session.boxDistribution())
        counts << count;
    m_boxDistributionCache = counts;
    m_boxDistributionCacheValid = true;
}

void Backend::setMode(const QString &mode) {
    if (m_allDueSession) {
        setAllDueSession(false);
        // Any other entry point returns to the Current Deck, even when the
        // requested mode is the one already active.
        m_session.startFresh(m_currentDeck);
    }
    // Compare the raw argument, not the parsed enum: noncanonical text still
    // reaches the session boundary and resets the Study session.
    if (mode == Domain::toString(m_mode))
        return;
    m_mode = Domain::modeFromString(mode);
    m_session.setMode(mode);
}

void Backend::reveal() {
    m_session.reveal();
}

void Backend::rate(int rating) {
    const Rating parsed = Domain::ratingFromInt(rating);
    if (parsed == Rating::Invalid)
        return;
    if (!m_session.rate(parsed, m_desiredRetention))
        return;
    invalidateDerivedLists();
    emit cardsChanged();
    emit decksChanged();
}

void Backend::showNext() {
    m_session.showNext();
}

bool Backend::newDeck(const QString &name) {
    QString error;
    if (!createDeck(name, &error)) {
        m_session.reportError(error);
        return false;
    }
    return true;
}

bool Backend::createDeck(const QString &name, QString *error, const QString &description) {
    setAllDueSession(false);
    if (!m_deckRepo.createDeck(name, &m_currentDeck, error, description))
        return false;
    refresh();
    selectDeck(m_currentDeck);
    return true;
}

bool Backend::setDeckDescription(const QString &deckName, const QString &description, QString *error) {
    const QString target = deckName.isEmpty() ? m_currentDeck : deckName;
    const Deck *deck = m_deckRepo.deckByName(target);
    if (deck && deck->description == description.trimmed())
        return true;
    if (!m_deckRepo.setDeckDescription(target, description, error))
        return false;
    refresh();
    return true;
}

bool Backend::createCards(const QString &deckName, const QVector<CardDraft> &drafts, const QString *description,
                          QStringList *createdIds, QString *error) {
    if (!m_deckRepo.createCards(deckName, &m_currentDeck, drafts, description, createdIds, error))
        return false;
    refresh();
    selectDeck(m_currentDeck);
    return true;
}

bool Backend::createCard(const QString &deckName, const QString &question, const QString &answer, const QString &type,
                         const QString &tags, QString *error) {
    if (!m_deckRepo.createCard(deckName, &m_currentDeck, question, answer, type, tags, error))
        return false;
    refresh();
    return true;
}

bool Backend::modifyCard(const QString &deckName, const QString &cardId, const QString &question, const QString &answer,
                         const QString &type, const QString &tags, QString *error, QString *finalId) {
    if (!m_deckRepo.modifyCard(deckName.isEmpty() ? m_currentDeck : deckName, cardId, question, answer, type, tags,
                               error, finalId))
        return false;
    refresh();
    return true;
}

bool Backend::deleteCard(const QString &deckName, const QString &cardId, QString *error) {
    if (!m_deckRepo.deleteCard(deckName.isEmpty() ? m_currentDeck : deckName, cardId, error))
        return false;
    refresh();
    return true;
}

bool Backend::removeDeck(const QString &name, QString *error) {
    if (!m_deckRepo.removeDeck(name, &m_currentDeck, error))
        return false;
    refresh();
    return true;
}

bool Backend::renameDeck(const QString &oldName, const QString &newName, DeckRename::Result *result, QString *error) {
    if (!m_deckRepo.renameDeck(oldName, newName, &m_currentDeck, result, error))
        return false;
    // The repository moved the stored settings; adopt them before refresh so
    // it does not misread the old name as a vanished Current deck and assign
    // the renamed Deck a fresh last-studied stamp.
    m_persistedDeck = m_store.currentDeck();
    m_lastStudied = m_store.deckLastStudied();
    refresh();
    return true;
}

void Backend::addCard(const QString &question, const QString &answer) {
    QString error;
    if (!createCard(m_currentDeck, question, answer, Domain::toString(CardType::Basic), {}, &error))
        m_session.reportError(error);
    else
        m_session.setStatus(tr("Card added"));
}

bool Backend::addCardDetails(const QString &question, const QString &answer, const QString &type, const QString &tags) {
    QString error;
    if (!createCard(m_currentDeck, question, answer, type, tags, &error)) {
        m_session.reportError(error);
        return false;
    }
    m_session.setStatus(tr("Card added"));
    return true;
}

bool Backend::updateCard(const QString &cardId, const QString &question, const QString &answer, const QString &type,
                         const QString &tags) {
    QString error;
    if (!modifyCard(m_currentDeck, cardId, question, answer, type, tags, &error)) {
        m_session.reportError(error);
        return false;
    }
    m_session.setStatus(tr("Card updated"));
    return true;
}

void Backend::removeCurrentCard() {
    const QString cardId = m_session.currentCardId();
    if (cardId.isEmpty())
        return;
    removeCard(cardId);
}

void Backend::removeCard(const QString &cardId) {
    QString error;
    if (!deleteCard(m_currentDeck, cardId, &error))
        m_session.reportError(error);
    else
        m_session.setStatus(tr("Card removed"));
}

void Backend::pauseCurrentCard() {
    const QString cardId = m_session.currentCardId();
    if (cardId.isEmpty())
        return;
    const QDateTime now = QDateTime::currentDateTime();
    const QDateTime nextDay(Config::studyDay(now.toMSecsSinceEpoch(), m_dayStartHour).addDays(1),
                            QTime(m_dayStartHour, 0));
    if (!m_store.setCardPausedUntil(cardId, nextDay.toMSecsSinceEpoch())) {
        m_session.reportError(tr("Cannot pause card: %1").arg(m_store.lastError()));
        return;
    }
    refresh();
    m_session.setStatus(tr("Card paused until the next study day"));
}

void Backend::suspendCurrentCard() {
    const QString cardId = m_session.currentCardId();
    if (cardId.isEmpty())
        return;
    if (!m_store.setCardSuspended(cardId, true)) {
        m_session.reportError(tr("Cannot suspend card: %1").arg(m_store.lastError()));
        return;
    }
    refresh();
    m_session.setStatus(tr("%1 suspended in %2").arg(deckSuspended()).arg(m_currentDeck));
}

void Backend::unsuspendAllCards() {
    const Deck *deck = m_deckRepo.deckByName(m_currentDeck);
    if (!deck)
        return;
    m_store.clearError();
    const QHash<QString, CardFlag> flags = m_store.cardFlags();
    int restored = 0;
    for (const Card &card : deck->cards) {
        if (!flags.value(card.id).suspended)
            continue;
        if (!m_store.setCardSuspended(card.id, false)) {
            m_session.reportError(tr("Cannot restore suspended cards: %1").arg(m_store.lastError()));
            return;
        }
        ++restored;
    }
    if (restored == 0)
        return;
    refresh();
    m_session.setStatus(tr("Unsuspended %1 cards").arg(restored));
}

void Backend::deleteDeck(const QString &name) {
    QString error;
    if (!removeDeck(name, &error))
        m_session.reportError(error);
    else
        m_session.setStatus(tr("Deck removed"));
}

void Backend::deleteCurrentDeck() {
    if (m_currentDeck.isEmpty())
        return;
    deleteDeck(m_currentDeck);
}

bool Backend::importFrom(const QString &path, const QString &deckName) {
    QString error;
    const QString target = deckName.isEmpty() ? m_currentDeck : deckName;
    DeckImport::Result report;
    const bool ok = importFile(path, target, &error, &report);

    QVariantMap summary;
    summary.insert(QStringLiteral("file"), QFileInfo(path).fileName());
    summary.insert(QStringLiteral("deck"), ok ? report.deckName : target);
    summary.insert(QStringLiteral("imported"), ok ? int(report.cards.size()) : 0);
    summary.insert(QStringLiteral("skipped"), report.skipped);
    summary.insert(QStringLiteral("failed"), ok ? 0 : 1);
    QVariantList problems;
    if (ok) {
        for (const QString &problem : report.problems)
            problems << problem;
    } else {
        problems << error;
    }
    summary.insert(QStringLiteral("problems"), problems);
    m_lastImport = summary;
    emit lastImportChanged();

    if (!ok) {
        m_session.reportError(error);
        return false;
    }
    m_session.setStatus(report.skipped > 0
                            ? tr("Imported %1 cards, skipped %2").arg(report.cards.size()).arg(report.skipped)
                            : tr("Imported %1 cards").arg(report.cards.size()));
    return true;
}

bool Backend::importCsv(const QString &path, const QString &deckName, QString *error) {
    if (!m_deckRepo.importCsv(path, deckName, &m_currentDeck, error))
        return false;
    refresh();
    selectDeck(m_currentDeck);
    return true;
}

bool Backend::importApkg(const QString &path, const QString &deckName, QString *error) {
    if (!m_deckRepo.importApkg(path, deckName, &m_currentDeck, error))
        return false;
    refresh();
    selectDeck(m_currentDeck);
    return true;
}

bool Backend::importFile(const QString &path, const QString &deckName, QString *error, DeckImport::Result *report) {
    if (!m_deckRepo.importFile(path, deckName, &m_currentDeck, error, report))
        return false;
    refresh();
    selectDeck(m_currentDeck);
    return true;
}

void Backend::editDeckFile() {
    const QString path = m_deckRepo.deckPath(m_currentDeck);
    if (!path.isEmpty())
        QDesktopServices::openUrl(QUrl::fromLocalFile(path));
}

void Backend::requestShow() {
    emit showWindowRequested();
}

QString Backend::statsText() const {
    return m_session.statsText();
}
