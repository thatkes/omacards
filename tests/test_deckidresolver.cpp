#include <QtTest>

#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#include <QVector>

#include "deck.h"
#include "deckidresolver.h"
#include "test_deckidresolver.h"

namespace {

Deck deckWith(const QString &name, const QString &path) {
    Deck deck;
    deck.name = name;
    deck.path = path;
    return deck;
}

} // namespace

void TestDeckIdResolver::exactDeckNameWins() {
    const QVector<Deck> decks = {deckWith(QStringLiteral("Filename Deck"), QStringLiteral("/decks/Notes.txt")),
                                 deckWith(QStringLiteral("Notes"), QStringLiteral("/decks/Other.txt"))};

    const DeckIdResolver::Outcome outcome =
        DeckIdResolver::resolve(decks, QStringLiteral("/decks"), QStringLiteral("Notes"));

    QVERIFY(outcome.resolved());
    QVERIFY(!outcome.fileScoped());
    QCOMPARE(outcome.deckId(), QStringLiteral("Notes"));
    // The exact name wins over the file-name fallback, so the path belongs
    // to the chosen Deck, not to the file the request happened to name.
    QCOMPARE(outcome.deckPath(), QStringLiteral("/decks/Other.txt"));
}

void TestDeckIdResolver::fileNameFallbackReturnsWrittenName() {
    const QVector<Deck> decks = {deckWith(QStringLiteral("Written Name"), QStringLiteral("/decks/Study-Guide.txt"))};

    const DeckIdResolver::Outcome outcome =
        DeckIdResolver::resolve(decks, QStringLiteral("/decks"), QStringLiteral("Study Guide"));

    QVERIFY(outcome.resolved());
    QCOMPARE(outcome.deckId(), QStringLiteral("Written Name"));
    QCOMPARE(outcome.deckPath(), QStringLiteral("/decks/Study-Guide.txt"));
}

void TestDeckIdResolver::deckFileExtensionFallback() {
    const QVector<Deck> decks = {deckWith(QStringLiteral("Archived"), QStringLiteral("/decks/Old.deck"))};

    const DeckIdResolver::Outcome outcome =
        DeckIdResolver::resolve(decks, QStringLiteral("/decks"), QStringLiteral("Old"));

    QVERIFY(outcome.resolved());
    QCOMPARE(outcome.deckId(), QStringLiteral("Archived"));
}

void TestDeckIdResolver::textExtensionIsCheckedBeforeDeckExtension() {
    const QVector<Deck> decks = {deckWith(QStringLiteral("Text Deck"), QStringLiteral("/decks/Shared.txt")),
                                 deckWith(QStringLiteral("Deck File"), QStringLiteral("/decks/Shared.deck"))};

    const DeckIdResolver::Outcome outcome =
        DeckIdResolver::resolve(decks, QStringLiteral("/decks"), QStringLiteral("Shared"));

    QVERIFY(outcome.resolved());
    QCOMPARE(outcome.deckId(), QStringLiteral("Text Deck"));
}

void TestDeckIdResolver::emptyRequestReturnsNoId() {
    const QVector<Deck> decks = {deckWith(QStringLiteral("Deck"), QStringLiteral("/decks/Deck.txt"))};

    const DeckIdResolver::Outcome outcome = DeckIdResolver::resolve(decks, QStringLiteral("/decks"), QString());

    QVERIFY(!outcome.resolved());
    QVERIFY(!outcome.fileScoped());
    QVERIFY(outcome.deckPath().isEmpty());
}

void TestDeckIdResolver::unknownRequestIsUnresolved() {
    const QVector<Deck> decks = {deckWith(QStringLiteral("Deck"), QStringLiteral("/decks/Deck.txt"))};

    const DeckIdResolver::Outcome outcome =
        DeckIdResolver::resolve(decks, QStringLiteral("/decks"), QStringLiteral("None"));

    QVERIFY(!outcome.resolved());
    QVERIFY(!outcome.fileScoped());
    QVERIFY(outcome.deckPath().isEmpty());
}

void TestDeckIdResolver::unloadedDeckFileCarriesCandidatePath() {
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = QDir(dir.path()).filePath(QStringLiteral("Skipped.txt"));
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    file.close();

    const DeckIdResolver::Outcome outcome = DeckIdResolver::resolve({}, dir.path(), QStringLiteral("Skipped"));

    QVERIFY(!outcome.resolved());
    QVERIFY(outcome.fileScoped());
    QCOMPARE(outcome.deckPath(), path);
}

void TestDeckIdResolver::outcomeAnswersTheConsumerDecision() {
    // The two questions a CLI caller asks: may I act on a Deck id, and does the
    // failure name a Deck file to report? Nothing else needs a reason branch.
    const QVector<Deck> decks = {deckWith(QStringLiteral("Notes"), QStringLiteral("/decks/Notes.txt"))};

    const DeckIdResolver::Outcome chosen =
        DeckIdResolver::resolve(decks, QStringLiteral("/decks"), QStringLiteral("Notes"));
    QVERIFY(chosen.resolved());
    QVERIFY(!chosen.fileScoped());

    const DeckIdResolver::Outcome missing =
        DeckIdResolver::resolve(decks, QStringLiteral("/decks"), QStringLiteral("Missing"));
    QVERIFY(!missing.resolved());
    QVERIFY(!missing.fileScoped());
}
