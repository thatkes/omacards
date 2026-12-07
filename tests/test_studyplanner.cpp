#include <QtTest>

#include <QDate>
#include <QDateTime>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QStringList>
#include <QTemporaryDir>
#include <QVariantList>
#include <QVariantMap>

#include "test_studyplanner.h"
#include "test_support.h"
#include "config.h"
#include "deck.h"
#include "domain.h"
#include "fsrs.h"
#include "store.h"
#include "studyplanner.h"

using namespace TestSupport;

namespace {

constexpr const char *kCreateCardsSql =
    "CREATE TABLE cards (id TEXT PRIMARY KEY, hash TEXT NOT NULL, stability REAL NOT NULL, "
    "difficulty REAL NOT NULL, due INTEGER NOT NULL, last_review INTEGER NOT NULL, "
    "reps INTEGER NOT NULL, lapses INTEGER NOT NULL)";

// Run DDL through a second connection so the Store's sticky error is the only
// signal the planner sees; the Store connection itself stays open.
bool runSql(const QString &database, const QString &connection, const QString &sql) {
    {
        QSqlDatabase db = QSqlDatabase::addDatabase("QSQLITE", connection);
        db.setDatabaseName(database);
        if (!db.open())
            return false;
        QSqlQuery query(db);
        if (!query.exec(sql))
            return false;
        query.finish();
        db.close();
    }
    QSqlDatabase::removeDatabase(connection);
    return true;
}

void saveState(Store &store, const Card &card, qint64 due, int reps) {
    FsrsState state;
    state.due = due;
    state.reps = reps;
    state.lapses = 0;
    state.lastReview = reps > 0 ? due - 86400000LL : 0;
    state.stability = reps > 0 ? 5.0 : 0.0;
    state.difficulty = reps > 0 ? 5.0 : 0.0;
    store.save(card.id, DeckIO::contentHash(card), state);
}

void verifyEmptyState(const FsrsState &state) {
    QCOMPARE(state.stability, 0.0);
    QCOMPARE(state.difficulty, 0.0);
    QCOMPARE(state.due, qint64(0));
    QCOMPARE(state.lastReview, qint64(0));
    QCOMPARE(state.reps, 0);
    QCOMPARE(state.lapses, 0);
}

QStringList idsOf(const QVector<Card> &cards) {
    QStringList ids;
    for (const Card &card : cards)
        ids << card.id;
    return ids;
}

// StudyPlanner holds its StoreAdapter by reference. This owns the real adapter
// beside the planner so a test only writes one setup line; the injectable stub
// in test_support.h stays the seam for failed-refresh tests.
struct PlannerAdapterOwner {
    explicit PlannerAdapterOwner(Store &store) : adapter(store) {}
    StorePlannerAdapter adapter;
};

class PlannerWithStore : private PlannerAdapterOwner, public StudyPlanner {
public:
    explicit PlannerWithStore(Store &store) : PlannerAdapterOwner(store), StudyPlanner(PlannerAdapterOwner::adapter) {}
};

// Counts the planner's Store reads so a combined scheduling read cannot silently
// fall back to the two full-table reads.
class CountingPlannerStore : public StudyPlanner::StoreAdapter {
public:
    QHash<QString, SchedulingRecord> records;
    mutable int combinedReads = 0;
    mutable int stateReads = 0;
    mutable int hashReads = 0;

    void clearError() override { m_error.clear(); }
    QHash<QString, FsrsState> states() const override {
        ++stateReads;
        return {};
    }
    QHash<QString, QString> hashes() const override {
        ++hashReads;
        return {};
    }
    QHash<QString, SchedulingRecord> schedulingRecords() const override {
        ++combinedReads;
        return records;
    }
    int newCardsOnStudyDay(int, const QString & = {}) const override { return 1; }
    QString lastError() const override { return m_error; }

private:
    mutable QString m_error;
};

} // namespace

void TestStudyPlanner::noDecksIsSafe() {
    QTemporaryDir dir;
    Store store(dir.filePath("state.db"));
    QString error;
    QVERIFY(store.open(&error));
    QVERIFY(error.isEmpty());

    PlannerWithStore planner(store);
    planner.configure(5, 3); // setDecks() is deliberately never called

    const StudyPlanner::Availability all = planner.availability();
    QVERIFY(all.due.isEmpty());
    QVERIFY(all.newCards.isEmpty());
    QVERIFY(all.duePerDeck.isEmpty());
    QVERIFY(all.newPerDeck.isEmpty());
    QVERIFY(all.dueIncludingNewPerDeck.isEmpty());
    const StudyPlanner::Availability filtered = planner.availability("Missing");
    QVERIFY(filtered.due.isEmpty());
    QVERIFY(filtered.newCards.isEmpty());

    QCOMPARE(planner.counts(CountScope::allDecks()).totalDue(), 0);
    QCOMPARE(planner.counts(CountScope::deck("Missing")).totalDue(), 0);
    QCOMPARE(planner.counts(CountScope::allDecks()).dueNow(), 0);
    QCOMPARE(planner.counts(CountScope::allDecks()).newAvailable, 0);
    // No Deck id resolves, so a scoped record is all zeros.
    QCOMPARE(planner.counts(CountScope::deck("Missing")).dueNow(), 0);
    QCOMPARE(planner.counts(CountScope::deck("Missing")).newAvailable, 0);
    QVERIFY(planner.dueCards().isEmpty());
    QVERIFY(planner.dueCards("Missing").isEmpty());

    Card card = makeCard("absent", "Q", "A", "Missing");
    verifyEmptyState(planner.stateFor(card));

    QStringList dueIds;
    QStringList newIds;
    planner.reviewIds("Missing", &dueIds, &newIds);
    QVERIFY(dueIds.isEmpty());
    QVERIFY(newIds.isEmpty());

    QVERIFY(planner.deckSummaries(QString()).isEmpty());
    QVERIFY(planner.cardList(QString(), "needle", "new", "due").isEmpty());

    const QVariantMap stats = planner.statsSummary({store.summary(0), 0, 0, 0, 0, 0, Config::kDefaultRetention});
    QCOMPARE(stats.value("accuracy").toInt(), 0);
    QCOMPARE(stats.value("newAvailable").toInt(), 0);
    QCOMPARE(stats.value("streak").toInt(), 0);
    QCOMPARE(stats.value("newCardAllowance").toInt(), 5);
    QCOMPARE(stats.value("dayStartHour").toInt(), 3);
}

void TestStudyPlanner::refreshReadsStatesAndHashes() {
    QTemporaryDir dir;
    Store store(dir.filePath("state.db"));
    QString error;
    QVERIFY(store.open(&error));

    Deck deck;
    deck.name = "Sidecar";
    const Card stored = makeCard("stored", "Stored?", "Yes", "Sidecar");
    const Card stale = makeCard("stale", "Stale?", "No", "Sidecar");
    const Card absent = makeCard("absent", "Absent?", "No", "Sidecar");
    deck.cards << stored << stale << absent;
    const QVector<Deck> decks{deck};

    FsrsState saved;
    saved.reps = 2;
    saved.lapses = 1;
    saved.stability = 4.5;
    saved.difficulty = 6.5;
    saved.lastReview = QDateTime::currentMSecsSinceEpoch() - 2 * 86400000LL;
    saved.due = QDateTime::currentMSecsSinceEpoch() - 86400000LL;
    store.save(stored.id, DeckIO::contentHash(stored), saved);
    store.save(stale.id, QStringLiteral("wrong-hash"), saved); // state with a mismatched hash

    PlannerWithStore planner(store);
    planner.setDecks(decks);
    planner.configure(20, 0);

    QString storeError = QStringLiteral("sentinel");
    QVERIFY(planner.refresh(&storeError));
    // refresh() only writes storeError on failure; a pre-existing value is
    // left untouched when the refresh succeeds.
    QCOMPARE(storeError, QStringLiteral("sentinel"));

    const FsrsState found = planner.stateFor(stored);
    QCOMPARE(found.reps, saved.reps);
    QCOMPARE(found.lapses, saved.lapses);
    QCOMPARE(found.stability, saved.stability);
    QCOMPARE(found.difficulty, saved.difficulty);
    QCOMPARE(found.lastReview, saved.lastReview);
    QCOMPARE(found.due, saved.due);

    Card edited = stored;
    edited.answer = QStringLiteral("Changed"); // same id, different content hash
    verifyEmptyState(planner.stateFor(edited));
    verifyEmptyState(planner.stateFor(absent)); // id has no sidecar row

    QCOMPARE(planner.availability().due.size(), 1);
    QCOMPARE(planner.counts(CountScope::allDecks()).newAvailable, 2);
    QCOMPARE(planner.counts(CountScope::allDecks()).dueNow(), 3);
}

void TestStudyPlanner::refreshUsesOneCombinedSchedulingRead() {
    CountingPlannerStore store;
    const Card card = makeCard("combined", "Combined?", "Yes", "Combined");
    FsrsState state;
    state.reps = 2;
    state.lapses = 1;
    state.stability = 4.5;
    state.difficulty = 6.5;
    state.lastReview = QDateTime::currentMSecsSinceEpoch() - 2 * 86400000LL;
    state.due = QDateTime::currentMSecsSinceEpoch() - 86400000LL;
    store.records.insert(card.id, SchedulingRecord{state, DeckIO::contentHash(card)});

    Deck deck;
    deck.name = "Combined";
    deck.cards << card;
    const QVector<Deck> decks{deck};

    StudyPlanner planner(store);
    planner.setDecks(decks);
    planner.configure(5, 0);
    QString error;
    QVERIFY(planner.refresh(&error));
    QVERIFY(error.isEmpty());
    QCOMPARE(store.combinedReads, 1);
    QCOMPARE(store.stateReads, 0);
    QCOMPARE(store.hashReads, 0);

    const FsrsState found = planner.stateFor(card);
    QCOMPARE(found.reps, state.reps);
    QCOMPARE(found.lapses, state.lapses);
    QCOMPARE(found.stability, state.stability);
    QCOMPARE(found.difficulty, state.difficulty);
    QCOMPARE(found.lastReview, state.lastReview);
    QCOMPARE(found.due, state.due);

    Card edited = card;
    edited.answer = QStringLiteral("Changed");
    verifyEmptyState(planner.stateFor(edited));
    QCOMPARE(planner.availability().due.size(), 1);
    QCOMPARE(planner.counts(CountScope::allDecks()).newAvailable, 0);
    QCOMPARE(planner.counts(CountScope::allDecks()).dueNow(), 1);

    QVERIFY(planner.refresh(&error));
    QCOMPARE(store.combinedReads, 2);
    QCOMPARE(store.stateReads, 0);
    QCOMPARE(store.hashReads, 0);
}

void TestStudyPlanner::refreshReadFailureCanBeInjectedAtStoreAdapter() {
    TestSupport::PlannerStoreStub stub;
    stub.failReads(QStringLiteral("planner read boom"));
    StudyPlanner planner(stub);

    QString storeError;
    QVERIFY(!planner.refresh(&storeError));
    QCOMPARE(storeError, QStringLiteral("planner read boom"));
}

void TestStudyPlanner::refreshBrokenStoreInvalidatesSnapshot() {
    QTemporaryDir dir;
    const QString database = dir.filePath("state.db");
    Store store(database);
    QString error;
    QVERIFY(store.open(&error));

    Deck deck;
    deck.name = "Broken";
    const Card card = makeCard("card", "Q", "A", "Broken");
    deck.cards << card;
    const QVector<Deck> decks{deck};
    saveState(store, card, QDateTime::currentMSecsSinceEpoch() - 86400000LL, 2);

    PlannerWithStore planner(store);
    planner.setDecks(decks);
    planner.configure(5, 0);
    QString storeError;
    QVERIFY(planner.refresh(&storeError));
    QVERIFY(storeError.isEmpty());
    QCOMPARE(planner.counts(CountScope::allDecks()).dueNow(), 1);

    QVERIFY(runSql(database, QStringLiteral("planner-drop-cards"), QStringLiteral("DROP TABLE cards")));

    storeError.clear();
    QVERIFY(!planner.refresh(&storeError));
    QVERIFY(!storeError.isEmpty());
    const QString failedRefreshError = storeError;
    QVERIFY(!store.lastError().isEmpty()); // sticky until clearError()

    const StudyPlanner::Availability available = planner.availability();
    QVERIFY(available.due.isEmpty());
    QVERIFY(available.newCards.isEmpty());
    QCOMPARE(available.duePerDeck.size(), decks.size()); // sized before the validity check
    QCOMPARE(available.newPerDeck.size(), decks.size());
    QCOMPARE(available.dueIncludingNewPerDeck.size(), decks.size());
    QCOMPARE(available.duePerDeck.at(0), 0);
    QCOMPARE(available.newPerDeck.at(0), 0);
    QCOMPARE(planner.counts(CountScope::allDecks()).totalDue(), 0);
    QCOMPARE(planner.counts(CountScope::allDecks()).dueNow(), 0);
    QCOMPARE(planner.counts(CountScope::allDecks()).newAvailable, 0);
    QCOMPARE(planner.counts(CountScope::deck("Broken")).dueNow(), 0);
    QCOMPARE(planner.counts(CountScope::deck("Broken")).newAvailable, 0);
    QVERIFY(planner.dueCards().isEmpty());
    verifyEmptyState(planner.stateFor(card));

    store.clearError();
    QVERIFY(store.lastError().isEmpty());
    QCOMPARE(planner.counts(CountScope::allDecks()).newAvailable,
             0); // clearing the error does not restore the snapshot

    QVERIFY(runSql(database, QStringLiteral("planner-restore-cards"), QString::fromLatin1(kCreateCardsSql)));
    QVERIFY(planner.refresh(&storeError));
    QCOMPARE(storeError, failedRefreshError); // still not cleared on success
    QCOMPARE(planner.counts(CountScope::allDecks()).newAvailable,
             1); // the dropped sidecar row makes the card new again
}

void TestStudyPlanner::configureLimitsAndCounts() {
    QTemporaryDir dir;
    Store store(dir.filePath("state.db"));
    QString error;
    QVERIFY(store.open(&error));

    const qint64 base = QDateTime::currentMSecsSinceEpoch() - 3 * 86400000LL;
    const Card newA1 = makeCard("new-a1", "New A1", "a", "Alpha");
    const Card dueB = makeCard("due-b", "Due B", "b", "Alpha");
    const Card newA2 = makeCard("new-a2", "New A2", "a", "Alpha");
    const Card dueA = makeCard("due-a", "Due A", "a", "Alpha");
    const Card future = makeCard("future", "Future", "f", "Alpha");
    const Card newB1 = makeCard("new-b1", "New B1", "b", "Beta");
    const Card dueC = makeCard("due-c", "Due C", "c", "Beta");
    const Card newB2 = makeCard("new-b2", "New B2", "b", "Beta");

    Deck alpha;
    alpha.name = "Alpha";
    alpha.cards << newA1 << dueB << newA2 << dueA << future;
    Deck beta;
    beta.name = "Beta";
    beta.cards << newB1 << dueC << newB2;
    const QVector<Deck> decks{alpha, beta};

    saveState(store, dueC, base, 1);
    saveState(store, dueA, base + 1000, 2);
    saveState(store, dueB, base + 1000, 2); // same due as due-a: id breaks the tie
    saveState(store, future, QDateTime::currentMSecsSinceEpoch() + 3 * 86400000LL, 1);

    PlannerWithStore planner(store);
    planner.setDecks(decks);
    planner.configure(3, 0);
    QVERIFY(planner.refresh(&error));
    QVERIFY(error.isEmpty());

    const StudyPlanner::Availability all = planner.availability();
    QCOMPARE(idsOf(all.due), QStringList({"due-c", "due-a", "due-b"}));
    QCOMPARE(idsOf(all.newCards), QStringList({"new-a1", "new-a2", "new-b1", "new-b2"}));
    QCOMPARE(all.duePerDeck.size(), 2);
    QCOMPARE(all.duePerDeck.at(0), 2);
    QCOMPARE(all.duePerDeck.at(1), 1);
    QCOMPARE(all.newPerDeck.size(), 2);
    QCOMPARE(all.newPerDeck.at(0), 2);
    QCOMPARE(all.newPerDeck.at(1), 2);
    QCOMPARE(all.dueIncludingNewPerDeck.size(), 2);
    QCOMPARE(all.dueIncludingNewPerDeck.at(0), 4); // new cards count as due=0 too
    QCOMPARE(all.dueIncludingNewPerDeck.at(1), 3);

    // countDue() counts New cards up to each Deck's own allowance.
    QCOMPARE(planner.counts(CountScope::allDecks()).totalDue(), 7);
    QCOMPARE(planner.counts(CountScope::allDecks()).dueNow(), 7);
    QCOMPARE(planner.counts(CountScope::allDecks()).newAvailable, 4);

    QCOMPARE(planner.counts(CountScope::deck("Alpha")).dueNow(), 4);
    QCOMPARE(planner.counts(CountScope::deck("Beta")).dueNow(), 3);
    QCOMPARE(planner.counts(CountScope::deck("Alpha")).newAvailable, 2);
    QCOMPARE(planner.counts(CountScope::deck("Beta")).newAvailable, 2);
    // An unknown Deck id is an empty scope, not an index to guard.
    QCOMPARE(planner.counts(CountScope::deck("Missing")).dueNow(), 0);
    QCOMPARE(planner.counts(CountScope::deck("Missing")).newAvailable, 0);

    // A filter still reports one entry per deck, with only the selected deck
    // filled in. Every Deck has its own allowance, so the filtered and unfiltered
    // views agree on Beta's New cards.
    const StudyPlanner::Availability betaOnly = planner.availability("Beta");
    QCOMPARE(idsOf(betaOnly.due), QStringList({"due-c"}));
    QCOMPARE(idsOf(betaOnly.newCards), QStringList({"new-b1", "new-b2"}));
    QCOMPARE(betaOnly.duePerDeck.size(), 2);
    QCOMPARE(betaOnly.duePerDeck.at(0), 0);
    QCOMPARE(betaOnly.duePerDeck.at(1), 1);
    QCOMPARE(betaOnly.newPerDeck.size(), 2);
    QCOMPARE(betaOnly.newPerDeck.at(0), 0);
    QCOMPARE(betaOnly.newPerDeck.at(1), 2);
    QCOMPARE(betaOnly.dueIncludingNewPerDeck.size(), 2);
    QCOMPARE(betaOnly.dueIncludingNewPerDeck.at(0), 0);
    QCOMPARE(betaOnly.dueIncludingNewPerDeck.at(1), 3);
    QCOMPARE(planner.counts(CountScope::deck("Beta")).totalDue(), 3);
    QCOMPARE(planner.counts(CountScope::deck("Beta")).dueNow(), 3);

    QCOMPARE(idsOf(planner.dueCards()),
             QStringList({"due-c", "due-a", "due-b", "new-a1", "new-a2", "new-b1", "new-b2"}));
}

void TestStudyPlanner::futureReviewsAreNotAvailable() {
    QTemporaryDir dir;
    Store store(dir.filePath("state.db"));
    QString error;
    QVERIFY(store.open(&error));

    const Card past = makeCard("past", "Past", "p", "Timing");
    const Card future = makeCard("future", "Future", "f", "Timing");
    const Card zero = makeCard("zero", "Zero", "z", "Timing");
    Deck deck;
    deck.name = "Timing";
    deck.cards << past << future << zero;
    const QVector<Deck> decks{deck};

    const QDate today = QDate::currentDate();
    const qint64 pastDue = QDateTime(today.addDays(-3), QTime(12, 0)).toMSecsSinceEpoch();
    const qint64 futureDue = QDateTime(today.addDays(3), QTime(12, 0)).toMSecsSinceEpoch();
    saveState(store, past, pastDue, 1);
    saveState(store, future, futureDue, 1);
    saveState(store, zero, 0, 1); // a reviewed card pinned to the epoch

    PlannerWithStore planner(store);
    planner.setDecks(decks);
    planner.configure(10, 3);
    QVERIFY(planner.refresh(&error));

    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    QVERIFY(Config::isDueByDay(pastDue, now, 3));
    QVERIFY(!Config::isDueByDay(futureDue, now, 3));
    QVERIFY(Config::isDueByDay(0, now, 3));

    QCOMPARE(idsOf(planner.availability().due), QStringList({"zero", "past"}));
    QCOMPARE(planner.counts(CountScope::allDecks()).totalDue(), 2);
    QCOMPARE(planner.counts(CountScope::allDecks()).dueNow(), 2);
    QCOMPARE(planner.counts(CountScope::allDecks()).newAvailable, 0);

    const QVariantList cards = planner.cardList("Timing", QString(), "new", "due");
    QCOMPARE(cards.size(), 3);
    for (const QVariant &entry : cards) {
        const QVariantMap map = entry.toMap();
        const QString id = map.value("id").toString();
        const bool due = Config::isDueByDay(map.value("due").toLongLong(), now, 3);
        QCOMPARE(map.value("isDue").toBool(), due);
        if (id == "future")
            QVERIFY(!map.value("isDue").toBool());
        else
            QVERIFY(map.value("isDue").toBool());
    }
}

void TestStudyPlanner::refreshRecomputesNewAllowanceFromReviewHistory() {
    QTemporaryDir dir;
    Store store(dir.filePath("state.db"));
    QString error;
    QVERIFY(store.open(&error));

    Deck deck;
    deck.name = "Allowance";
    const Card first = makeCard("first", "First", "f", "Allowance");
    const Card second = makeCard("second", "Second", "s", "Allowance");
    const Card third = makeCard("third", "Third", "t", "Allowance");
    deck.cards << first << second << third;
    const QVector<Deck> decks{deck};

    PlannerWithStore planner(store);
    planner.setDecks(decks);
    planner.configure(3, 0);
    QVERIFY(planner.refresh(&error));
    QCOMPARE(planner.counts(CountScope::allDecks()).newAvailable, 3);

    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    const FsrsState reviewed = Fsrs::review(Fsrs::initial(), 3, now).state;
    store.recordRating(first.id, 3, now, reviewed, 3, true, deck.name);
    QVERIFY(planner.refresh(&error));
    QCOMPARE(planner.counts(CountScope::allDecks()).newAvailable, 2);

    store.recordRating(second.id, 3, now, reviewed, 3, true, deck.name);
    QVERIFY(planner.refresh(&error));
    QCOMPARE(planner.counts(CountScope::allDecks()).newAvailable, 1);

    // A later review of an already rated Card does not spend the allowance.
    store.recordRating(first.id, 3, now + 1000, reviewed, 3, false, deck.name);
    QVERIFY(planner.refresh(&error));
    QCOMPARE(planner.counts(CountScope::allDecks()).newAvailable, 1);
}

void TestStudyPlanner::updateNewAllowancesTracksRecordedRatings() {
    QTemporaryDir dir;
    const QString database = dir.filePath("state.db");
    Store store(database);
    QString error;
    QVERIFY(store.open(&error));

    Deck deck;
    deck.name = "Budget";
    deck.cards << makeCard("new-a", "A", "a", "Budget") << makeCard("new-b", "B", "b", "Budget")
               << makeCard("new-c", "C", "c", "Budget");
    const QVector<Deck> decks{deck};

    PlannerWithStore planner(store);
    planner.setDecks(decks);
    planner.configure(3, 0);
    QVERIFY(planner.refresh(&error));
    QCOMPARE(planner.counts(CountScope::allDecks()).newAvailable, 3);

    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    const FsrsState state = Fsrs::review(Fsrs::initial(), 3, now).state;
    store.recordRating("new-a", 3, now, state, 1, true, deck.name);
    store.recordRating("new-a", 3, now + 1, state, 1, true, deck.name); // DISTINCT: same card twice
    planner.updateNewAllowances(&error);
    QVERIFY(error.isEmpty());
    QCOMPARE(planner.counts(CountScope::allDecks()).newAvailable, 2);

    store.recordRating("new-b", 3, now, state, 1, true, deck.name);
    planner.updateNewAllowances(&error);
    QVERIFY(error.isEmpty());
    QCOMPARE(planner.counts(CountScope::allDecks()).newAvailable, 1);

    // A failed refresh invalidates the snapshot; updateNewAllowances must stay a no-op.
    QVERIFY(runSql(database, QStringLiteral("planner-drop-for-budget"), QStringLiteral("DROP TABLE cards")));
    error.clear();
    QVERIFY(!planner.refresh(&error));
    QCOMPARE(planner.counts(CountScope::allDecks()).newAvailable, 0);
    QVERIFY(!store.lastError().isEmpty());

    QVERIFY(runSql(database, QStringLiteral("planner-restore-for-budget"), QString::fromLatin1(kCreateCardsSql)));
    error.clear();
    planner.updateNewAllowances(&error);
    QVERIFY(error.isEmpty()); // no store call while the snapshot is invalid
    QVERIFY(!store.lastError().isEmpty());
    QCOMPARE(planner.counts(CountScope::allDecks()).newAvailable, 0);

    QVERIFY(planner.refresh(&error));
    QVERIFY(error.isEmpty());
    QCOMPARE(planner.counts(CountScope::allDecks()).newAvailable, 1); // budget recomputed from the two logged new cards
}

void TestStudyPlanner::reviewIdsFollowAvailabilityOrder() {
    QTemporaryDir dir;
    Store store(dir.filePath("state.db"));
    QString error;
    QVERIFY(store.open(&error));

    Deck deck;
    deck.name = "Order";
    deck.cards << makeCard("f1", "F1", "f", "Order") << makeCard("d2", "D2", "d", "Order")
               << makeCard("f2", "F2", "f", "Order") << makeCard("d1", "D1", "d", "Order")
               << makeCard("f3", "F3", "f", "Order");
    const QVector<Deck> decks{deck};
    const qint64 base = QDateTime::currentMSecsSinceEpoch() - 86400000LL;
    saveState(store, deck.cards.at(1), base, 1);
    saveState(store, deck.cards.at(3), base, 1); // same due, lower id comes first

    PlannerWithStore planner(store);
    planner.setDecks(decks);
    planner.configure(2, 0);
    QVERIFY(planner.refresh(&error));

    QStringList dueIds;
    QStringList newIds;
    planner.reviewIds("Order", &dueIds, &newIds);
    QCOMPARE(dueIds, QStringList({"d1", "d2"}));
    QCOMPARE(newIds, QStringList({"f1", "f2"}));

    dueIds.clear();
    newIds.clear();
    planner.reviewIds(QString(), &dueIds, &newIds);
    QCOMPARE(dueIds, QStringList({"d1", "d2"}));
    QCOMPARE(newIds, QStringList({"f1", "f2"}));

    dueIds.clear();
    newIds.clear();
    planner.reviewIds("NoSuchDeck", &dueIds, &newIds);
    QVERIFY(dueIds.isEmpty());
    QVERIFY(newIds.isEmpty());
}

void TestStudyPlanner::cardListFiltersAndFormats() {
    QTemporaryDir dir;
    Store store(dir.filePath("state.db"));
    QString error;
    QVERIFY(store.open(&error));

    Card alpha = makeCard("alpha", "alpha question", "Beta answer", "List");
    alpha.type = Domain::parseCardType("cloze");
    alpha.tags << "Geometry";
    Card gamma = makeCard("gamma", "gamma question", "delta answer", "List");
    gamma.tags << "blue";
    const Card reviewed = makeCard("reviewed", "Reviewed", "r", "List");
    const Card future = makeCard("future", "Future", "f", "List");
    const Card other = makeCard("other", "ALPHA in other deck", "o", "Other");

    Deck list;
    list.name = "List";
    list.cards << alpha << gamma << reviewed << future;
    Deck otherDeck;
    otherDeck.name = "Other";
    otherDeck.cards << other;
    const QVector<Deck> decks{list, otherDeck};

    const qint64 dueMs = QDateTime::currentMSecsSinceEpoch() - 86400000LL;
    const qint64 futureDue = QDateTime::currentMSecsSinceEpoch() + 3 * 86400000LL;
    saveState(store, reviewed, dueMs, 1);
    saveState(store, future, futureDue, 1);

    PlannerWithStore planner(store);
    planner.setDecks(decks);
    planner.configure(20, 0);
    QVERIFY(planner.refresh(&error));

    const QVariantList cards = planner.cardList("List", QString(), "NEW", "DUE");
    QCOMPARE(cards.size(), 4);
    QStringList expectedKeys{"answer", "deck",  "displayAnswer", "displayQuestion", "due",  "dueText",
                             "id",     "isDue", "new",           "question",        "reps", "tags",
                             "type"};
    expectedKeys.sort();
    for (const QVariant &entry : cards) {
        QStringList keys = entry.toMap().keys();
        keys.sort();
        QCOMPARE(keys, expectedKeys);
    }

    QCOMPARE(cards.at(0).toMap().value("dueText").toString(), QString("NEW"));
    QCOMPARE(cards.at(0).toMap().value("type").toString(), QString("cloze"));
    QCOMPARE(cards.at(1).toMap().value("type").toString(), QString("basic"));
    QCOMPARE(cards.at(0).toMap().value("tags").toString(), QString("Geometry"));
    QCOMPARE(cards.at(1).toMap().value("tags").toString(), QString("blue"));
    // Display text keeps a malformed Cloze card readable and never shows raw
    // markers; a well-formed Cloze Answer is the hidden text alone.
    QCOMPARE(cards.at(0).toMap().value("displayQuestion").toString(), QString("alpha question"));
    QCOMPARE(cards.at(0).toMap().value("displayAnswer").toString(), QString());
    QCOMPARE(cards.at(1).toMap().value("displayAnswer").toString(), QString("delta answer"));
    QCOMPARE(cards.at(2).toMap().value("dueText").toString(), QString("DUE"));
    QVERIFY(cards.at(2).toMap().value("isDue").toBool());
    QCOMPARE(cards.at(2).toMap().value("reps").toInt(), 1);
    QVERIFY(!cards.at(2).toMap().value("new").toBool());
    QCOMPARE(cards.at(3).toMap().value("dueText").toString(),
             QDateTime::fromMSecsSinceEpoch(futureDue).toString("yyyy-MM-dd"));
    QVERIFY(!cards.at(3).toMap().value("isDue").toBool());

    // Filter is trimmed and case-insensitive across Q, A and tags.
    QCOMPARE(planner.cardList("List", "  ALPHA  ", "n", "d").size(), 1);
    QCOMPARE(planner.cardList("List", "beta", "n", "d").first().toMap().value("id").toString(), QString("alpha"));
    QCOMPARE(planner.cardList("List", "GEOMETRY", "n", "d").first().toMap().value("id").toString(), QString("alpha"));
    QCOMPARE(planner.cardList("List", "blue", "n", "d").first().toMap().value("id").toString(), QString("gamma"));
    QCOMPARE(planner.cardList("List", "missing", "n", "d").size(), 0);

    // Without a deck filter the same text also matches in the other deck.
    QCOMPARE(planner.cardList(QString(), "alpha", "n", "d").size(), 2);
    QCOMPARE(planner.cardList("Other", "alpha", "n", "d").size(), 1);
    QCOMPARE(planner.cardList("Other", "alpha", "n", "d").first().toMap().value("deck").toString(), QString("Other"));
}

void TestStudyPlanner::deckSummariesReportCounts() {
    QTemporaryDir dir;
    Store store(dir.filePath("state.db"));
    QString error;
    QVERIFY(store.open(&error));

    Deck alpha;
    alpha.name = "Alpha";
    alpha.description = "First deck";
    alpha.cards << makeCard("a-new1", "A1", "a", "Alpha") << makeCard("a-due", "AD", "a", "Alpha")
                << makeCard("a-new2", "A2", "a", "Alpha");
    Deck beta;
    beta.name = "Beta";
    beta.description = "Second deck";
    beta.cards << makeCard("b-new", "B1", "b", "Beta");
    const QVector<Deck> decks{alpha, beta};
    saveState(store, alpha.cards.at(1), QDateTime::currentMSecsSinceEpoch() - 86400000LL, 1);

    PlannerWithStore planner(store);
    planner.setDecks(decks);
    planner.configure(1, 0);
    QVERIFY(planner.refresh(&error));

    const QVariantList summaries = planner.deckSummaries("Alpha");
    QCOMPARE(summaries.size(), 2);
    const QVariantMap first = summaries.at(0).toMap();
    QCOMPARE(first.value("name").toString(), QString("Alpha"));
    QCOMPARE(first.value("description").toString(), QString("First deck"));
    QCOMPARE(first.value("cards").toInt(), 3);
    QCOMPARE(first.value("due").toInt(), 1);
    QCOMPARE(first.value("new").toInt(), 1);
    QCOMPARE(first.value("scheduled").toInt(), 1); // only a-due has reps > 0
    QVERIFY(first.value("isCurrent").toBool());

    const QVariantMap second = summaries.at(1).toMap();
    QCOMPARE(second.value("name").toString(), QString("Beta"));
    QCOMPARE(second.value("description").toString(), QString("Second deck"));
    QCOMPARE(second.value("cards").toInt(), 1);
    QCOMPARE(second.value("due").toInt(), 0);
    QCOMPARE(second.value("new").toInt(), 1); // Beta has its own allowance
    QCOMPARE(second.value("scheduled").toInt(), 0);
    QVERIFY(!second.value("isCurrent").toBool());

    QStringList expectedKeys{"cards", "description", "due", "isCurrent", "name", "new", "scheduled"};
    expectedKeys.sort();
    QStringList keys = first.keys();
    keys.sort();
    QCOMPARE(keys, expectedKeys);

    const QVariantList selected = planner.deckSummaries("Beta");
    QVERIFY(!selected.at(0).toMap().value("isCurrent").toBool());
    QVERIFY(selected.at(1).toMap().value("isCurrent").toBool());
    const QVariantList none = planner.deckSummaries("Missing");
    QVERIFY(!none.at(0).toMap().value("isCurrent").toBool());
    QVERIFY(!none.at(1).toMap().value("isCurrent").toBool());
}

void TestStudyPlanner::statsSummaryNumericContract() {
    QTemporaryDir dir;
    Store store(dir.filePath("state.db"));
    QString error;
    QVERIFY(store.open(&error));

    Deck deck;
    deck.name = "Stats";
    deck.cards << makeCard("a", "A", "a", "Stats") << makeCard("b", "B", "b", "Stats")
               << makeCard("c", "C", "c", "Stats");
    const QVector<Deck> decks{deck};

    const qint64 todayStart = QDateTime(QDate::currentDate(), QTime(0, 0)).toMSecsSinceEpoch() + 3600000;
    const FsrsState state = Fsrs::review(Fsrs::initial(), 3, todayStart).state;
    store.recordRating("today-good", 3, todayStart, state, 3, false, deck.name);
    store.recordRating("today-wrong", 1, todayStart + 1000, state, 1, false, deck.name);
    store.recordRating("yesterday", 3, todayStart - 86400000LL, state, 3, false, deck.name);
    store.recordRating("logged-new", 3, todayStart + 2000, state, 1, true, deck.name);

    PlannerWithStore planner(store);
    planner.setDecks(decks);
    planner.configure(2, 0);
    QVERIFY(planner.refresh(&error));

    const QVariantMap summary = planner.statsSummary({store.summary(0), 7, 3, 1, 4, 3, 0.85});
    QStringList keys = summary.keys();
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
    keys.sort();
    expected.sort();
    QCOMPARE(keys, expected);

    QCOMPARE(summary.value("totalRatings").toInt(), 4);
    QCOMPARE(summary.value("studyDayRatings").toInt(), 3);
    QCOMPARE(summary.value("studyDayGood").toInt(), 2);
    QCOMPARE(summary.value("streak").toInt(), 2);
    QCOMPARE(summary.value("accuracy").toInt(), 67); // round(2/3 * 100)
    QCOMPARE(summary.value("due").toInt(), 7);
    QCOMPARE(summary.value("cards").toInt(), 3);
    QCOMPARE(summary.value("decks").toInt(), 1);
    QCOMPARE(summary.value("newCardsOnStudyDay").toInt(), 1);
    QCOMPARE(summary.value("newAvailable").toInt(), 1); // 2 per day minus the one logged new card
    QCOMPARE(summary.value("newCardAllowance").toInt(), 2);
    QCOMPARE(summary.value("retention").toInt(), 85);
    QCOMPARE(summary.value("dayStartHour").toInt(), 0);
    QCOMPARE(summary.value("sessionReviewed").toInt(), 4);
    QCOMPARE(summary.value("sessionGood").toInt(), 3);

    // No reviews at all: accuracy falls back to zero instead of dividing by zero.
    QTemporaryDir emptyDir;
    Store emptyStore(emptyDir.filePath("state.db"));
    QVERIFY(emptyStore.open(&error));
    PlannerWithStore emptyPlanner(emptyStore);
    emptyPlanner.configure(2, 0);
    const QVariantMap empty = emptyPlanner.statsSummary({emptyStore.summary(0), 0, 0, 0, 0, 0, 0.9});
    QCOMPARE(empty.value("accuracy").toInt(), 0);
    QCOMPARE(empty.value("streak").toInt(), 0);
    QCOMPARE(empty.value("totalRatings").toInt(), 0);
    QCOMPARE(empty.value("retention").toInt(), 90);
}

void TestStudyPlanner::availabilityMemoisesPerDeckNameAndGeneration() {
    QTemporaryDir dir;
    Store store(dir.filePath("state.db"));
    QString error;
    QVERIFY(store.open(&error));

    const Card alpha1 = makeCard("alpha-1", "First", "a", "Alpha");
    const Card alpha2 = makeCard("alpha-2", "Second", "a", "Alpha");
    const Card beta1 = makeCard("beta-1", "Third", "b", "Beta");
    const Card beta2 = makeCard("beta-2", "Fourth", "b", "Beta");
    Deck alpha;
    alpha.name = "Alpha";
    alpha.cards << alpha1 << alpha2;
    Deck beta;
    beta.name = "Beta";
    beta.cards << beta1 << beta2;
    QVector<Deck> decks{alpha, beta};

    PlannerWithStore planner(store);
    planner.setDecks(decks);
    planner.configure(2, 0);
    QVERIFY(planner.refresh(&error));

    // Each Deck has its own allowance, so alternating the filtered and unfiltered
    // keys cannot spend another Deck's allowance.
    QCOMPARE(idsOf(planner.availability().newCards), QStringList({"alpha-1", "alpha-2", "beta-1", "beta-2"}));
    QCOMPARE(idsOf(planner.availability("Beta").newCards), QStringList({"beta-1", "beta-2"}));
    QCOMPARE(idsOf(planner.availability().newCards), QStringList({"alpha-1", "alpha-2", "beta-1", "beta-2"}));
    QCOMPARE(planner.counts(CountScope::allDecks()).newAvailable, 4);
    QCOMPARE(planner.counts(CountScope::deck("Alpha")).newAvailable, 2);
    QCOMPARE(planner.counts(CountScope::deck("Beta")).newAvailable, 2);
    QCOMPARE(planner.counts(CountScope::deck("Beta")).totalDue(), 2);
    QCOMPARE(planner.counts(CountScope::deck("Beta")).dueNow(), 2);

    // Editing the supplied vector is not a setDecks() call. The memo survives
    // until the decks generation changes.
    decks[0].cards.clear();
    decks[1].cards.clear();
    QCOMPARE(planner.counts(CountScope::allDecks()).newAvailable, 4);
    QCOMPARE(planner.counts(CountScope::deck("Beta")).dueNow(), 2);

    planner.setDecks(decks);
    QCOMPARE(planner.counts(CountScope::allDecks()).newAvailable, 0);
    QCOMPARE(planner.counts(CountScope::deck("Beta")).dueNow(), 0);

    decks = QVector<Deck>{alpha, beta};
    planner.setDecks(decks);
    QCOMPARE(planner.counts(CountScope::allDecks()).newAvailable, 4); // two New cards in each Deck

    // configure() changes the interpretation of the snapshot and
    // updateNewAllowances() recomputes the allowance; both drop the memo.
    planner.configure(4, 0);
    planner.updateNewAllowances(&error);
    QVERIFY(error.isEmpty());
    QCOMPARE(planner.counts(CountScope::allDecks()).newAvailable, 4);

    // Return to two per Deck: one New rating in Alpha must leave Beta's two
    // cards available while Alpha drops to a single New card.
    planner.configure(2, 0);
    planner.updateNewAllowances(&error);
    QVERIFY(error.isEmpty());
    QCOMPARE(planner.counts(CountScope::allDecks()).newAvailable, 4);

    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    const FsrsState state = Fsrs::review(Fsrs::initial(), 3, now).state;
    store.recordRating(alpha1.id, 3, now, state, 1, true, alpha.name);
    planner.updateNewAllowances(&error);
    QVERIFY(error.isEmpty());
    QCOMPARE(planner.counts(CountScope::allDecks()).newAvailable, 3); // Alpha has one left, Beta still has two
    QCOMPARE(planner.counts(CountScope::deck("Beta")).dueNow(), 2);

    QVERIFY(planner.refresh(&error));
    QCOMPARE(planner.counts(CountScope::allDecks()).newAvailable, 3);
}

void TestStudyPlanner::countsCoverEveryScopeAndField() {
    QTemporaryDir dir;
    Store store(dir.filePath("state.db"));
    QString error;
    QVERIFY(store.open(&error));

    // Alpha: two rated Cards (one due, one future) and three New Cards with an
    // allowance of two. Beta: one due rated Card and one New Card.
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    const Card alphaDue = makeCard("alpha-due", "Alpha due", "a", "Alpha");
    const Card alphaFuture = makeCard("alpha-future", "Alpha future", "a", "Alpha");
    const Card alphaNew1 = makeCard("alpha-new-1", "Alpha new 1", "a", "Alpha");
    const Card alphaNew2 = makeCard("alpha-new-2", "Alpha new 2", "a", "Alpha");
    const Card alphaNew3 = makeCard("alpha-new-3", "Alpha new 3", "a", "Alpha");
    const Card betaDue = makeCard("beta-due", "Beta due", "b", "Beta");
    const Card betaNew = makeCard("beta-new", "Beta new", "b", "Beta");

    Deck alpha;
    alpha.name = "Alpha";
    alpha.cards << alphaDue << alphaFuture << alphaNew1 << alphaNew2 << alphaNew3;
    Deck beta;
    beta.name = "Beta";
    beta.cards << betaDue << betaNew;
    const QVector<Deck> decks{alpha, beta};

    saveState(store, alphaDue, now - 86400000LL, 2);
    saveState(store, alphaFuture, now + 3 * 86400000LL, 2);
    saveState(store, betaDue, now - 86400000LL, 2);

    PlannerWithStore planner(store);
    planner.setDecks(decks);
    planner.configure(2, 0);
    QVERIFY(planner.refresh(&error));

    const DeckCounts alphaCounts = planner.counts(CountScope::deck("Alpha"));
    QCOMPARE(alphaCounts.scheduledDue, 1);
    QCOMPARE(alphaCounts.scheduledTotal, 2);
    QCOMPARE(alphaCounts.newTotal, 3);
    QCOMPARE(alphaCounts.newAvailable, 2);
    QCOMPARE(alphaCounts.newRemaining, 2);
    QCOMPARE(alphaCounts.newUsedToday, 0);
    QCOMPARE(alphaCounts.dueNow(), 3);
    QCOMPARE(alphaCounts.totalDue(), 4); // every New Card, allowance ignored

    const DeckCounts betaCounts = planner.counts(CountScope::deck("Beta"));
    QCOMPARE(betaCounts.scheduledDue, 1);
    QCOMPARE(betaCounts.newTotal, 1);
    QCOMPARE(betaCounts.newAvailable, 1);
    QCOMPARE(betaCounts.dueNow(), 2);
    QCOMPARE(betaCounts.totalDue(), 2);

    const DeckCounts all = planner.counts(CountScope::allDecks());
    QCOMPARE(all.scheduledDue, 2);
    QCOMPARE(all.scheduledTotal, 3);
    QCOMPARE(all.newTotal, 4);
    QCOMPARE(all.newAvailable, 3);
    QCOMPARE(all.newRemaining, 4); // the per-Deck budgets add up
    QCOMPARE(all.newUsedToday, 0);
    QCOMPARE(all.dueNow(), 5);
    QCOMPARE(all.totalDue(), 6);

    // dueNow is the number the session can actually offer.
    QCOMPARE(all.dueNow(), planner.dueCards().size());
    QCOMPARE(alphaCounts.dueNow(), planner.dueCards("Alpha").size());
    QCOMPARE(all.totalDue(), all.scheduledDue + all.newTotal);

    const DeckCounts missing = planner.counts(CountScope::deck("Missing"));
    QCOMPARE(missing.dueNow(), 0);
    QCOMPARE(missing.totalDue(), 0);

    // Starting one New Card spends that Deck's allowance without touching
    // Beta's, and the record reports the spend.
    const FsrsState rated = Fsrs::review(Fsrs::initial(), 3, now).state;
    store.save(alphaNew1.id, DeckIO::contentHash(alphaNew1), rated);
    store.recordRating(alphaNew1.id, 3, now, rated, 1, true, alpha.name);
    QVERIFY(planner.refresh(&error));
    const DeckCounts afterRating = planner.counts(CountScope::deck("Alpha"));
    QCOMPARE(afterRating.newUsedToday, 1);
    QCOMPARE(afterRating.newRemaining, 1);
    QCOMPARE(afterRating.newAvailable, 1);
    QCOMPARE(afterRating.newTotal, 2);
    QCOMPARE(afterRating.scheduledTotal, 3);
    QCOMPARE(planner.counts(CountScope::deck("Beta")).newRemaining, 2);
}

void TestStudyPlanner::countsAreMemoisedAndSharedAcrossScopes() {
    CountingPlannerStore store;
    const Card card = makeCard("counted", "Counted?", "Yes", "Counted");
    FsrsState state;
    state.reps = 2;
    state.due = QDateTime::currentMSecsSinceEpoch() - 86400000LL;
    store.records.insert(card.id, SchedulingRecord{state, DeckIO::contentHash(card)});

    Deck alpha;
    alpha.name = "Alpha";
    alpha.cards << card;
    Deck beta;
    beta.name = "Beta";
    beta.cards << makeCard("beta", "Beta?", "No", "Beta");
    QVector<Deck> decks{alpha, beta};

    StudyPlanner planner(store);
    planner.setDecks(decks);
    planner.configure(5, 0);
    QString error;
    QVERIFY(planner.refresh(&error));
    QCOMPARE(store.combinedReads, 1);

    QCOMPARE(planner.counts(CountScope::deck("Alpha")).scheduledDue, 1);
    QCOMPARE(planner.counts(CountScope::deck("Beta")).newTotal, 1);
    QCOMPARE(planner.counts(CountScope::allDecks()).dueNow(), 2);
    QCOMPARE(planner.countsByDeck().size(), 2);
    planner.deckSummaries("Alpha");

    // Every count above is answered from the snapshot and the memo: no extra
    // Store read, however many scopes and summaries are asked for.
    QCOMPARE(store.combinedReads, 1);
    QCOMPARE(store.stateReads, 0);
    QCOMPARE(store.hashReads, 0);

    // Mutating the supplied vector is not a setDecks() call; the memo survives
    // until the Decks generation changes, exactly like availability().
    decks[0].cards.clear();
    decks[1].cards.clear();
    QCOMPARE(planner.counts(CountScope::deck("Alpha")).scheduledDue, 1);
    QCOMPARE(planner.counts(CountScope::allDecks()).newTotal, 1);

    planner.setDecks(decks);
    QCOMPARE(planner.counts(CountScope::deck("Alpha")).scheduledDue, 0);
    QCOMPARE(planner.counts(CountScope::allDecks()).newTotal, 0);
}

void TestStudyPlanner::stateForKeepsStaleHashGuardWithCachedHashes() {
    QTemporaryDir dir;
    Store store(dir.filePath("state.db"));
    QString error;
    QVERIFY(store.open(&error));

    const Card stored = makeCard("stored", "Same", "content", "Guard");
    const Card twin = makeCard("twin", "Same", "content", "Guard");
    const Card absent = makeCard("absent", "Other", "content", "Guard");
    Deck deck;
    deck.name = "Guard";
    deck.cards << stored << twin << absent;
    const QVector<Deck> decks{deck};

    FsrsState saved;
    saved.reps = 2;
    saved.due = QDateTime::currentMSecsSinceEpoch() - 86400000LL;
    saved.lastReview = saved.due - 86400000LL;
    saved.stability = 5.0;
    saved.difficulty = 5.0;
    store.save(stored.id, DeckIO::contentHash(stored), saved);

    PlannerWithStore planner(store);
    planner.setDecks(decks);
    planner.configure(1, 0);
    QVERIFY(planner.refresh(&error));

    QCOMPARE(planner.stateFor(stored).reps, saved.reps);
    QCOMPARE(planner.stateFor(stored).reps, saved.reps); // cached hash still guards
    verifyEmptyState(planner.stateFor(twin));            // content matches, id has no hash
    verifyEmptyState(planner.stateFor(absent));          // no stored hash at all

    Card edited = stored;
    edited.answer = QStringLiteral("Changed");
    verifyEmptyState(planner.stateFor(edited));
    QCOMPARE(planner.stateFor(stored).reps, saved.reps); // the edited card did not poison the cache
    QCOMPARE(planner.counts(CountScope::allDecks()).newAvailable, 1);
}
