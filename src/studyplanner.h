#pragma once

#include "deck.h"
#include "fsrs.h"
#include "store.h"

#include <QHash>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QVariantList>
#include <QVariantMap>
#include <QVector>

// The Decks a count covers. The Current Deck is an adapter concept: Backend
// resolves it before asking, so the planner never has to guess a scope from an
// empty name.
class CountScope {
public:
    static CountScope deck(const QString &deckId) { return CountScope(deckId); }
    static CountScope allDecks() { return CountScope(QString()); }

    bool isAllDecks() const { return m_deckId.isEmpty(); }
    QString deckId() const { return m_deckId; }

private:
    explicit CountScope(const QString &deckId) : m_deckId(deckId) {}

    QString m_deckId;
};

// Every count the app shows, derived in one pass per snapshot. dueNow() and
// totalDue() are computed so a stored copy cannot drift from the two numbers
// that define them.
struct DeckCounts {
    int scheduledDue = 0;   // rated Cards due by Study day
    int newAvailable = 0;   // New Cards on offer within the allowance
    int newRemaining = 0;   // allowance left today; a per-Deck sum for allDecks()
    int newTotal = 0;       // every non-excluded New Card, allowance ignored
    int scheduledTotal = 0; // rated Cards, ignoring due date and Study day
    int newUsedToday = 0;   // New Cards started today in scope

    int dueNow() const { return scheduledDue + newAvailable; }
    // The unclamped count the CLI reports as totalDue.
    int totalDue() const { return scheduledDue + newTotal; }
};

// Reads the scheduling sidecar once into a snapshot and answers every
// availability/count question from it. Backend supplies the decks, limits and
// translated labels; this class never talks to QML.
class StudyPlanner {
public:
    // The only Store operations refresh needs. A stub can fail a read here
    // without degrading the real database.
    class StoreAdapter {
    public:
        virtual ~StoreAdapter() = default;

        virtual void clearError() = 0;
        virtual QHash<QString, FsrsState> states() const = 0;
        virtual QHash<QString, QString> hashes() const = 0;
        // Older stubs still answer the two reads separately; the real adapter
        // overrides this with one cards query.
        virtual QHash<QString, SchedulingRecord> schedulingRecords() const {
            QHash<QString, SchedulingRecord> combined;
            const QHash<QString, FsrsState> allStates = states();
            const QHash<QString, QString> allHashes = hashes();
            for (auto it = allStates.cbegin(); it != allStates.cend(); ++it)
                combined.insert(it.key(), SchedulingRecord{it.value(), allHashes.value(it.key())});
            return combined;
        }
        virtual int newCardsOnStudyDay(int dayStartHour, const QString &deckId = {}) const = 0;
        // Optional so existing stubs keep compiling; the real Store supplies
        // the Pause/Suspend flags.
        virtual QHash<QString, CardFlag> cardFlags() const { return {}; }
        virtual QString lastError() const = 0;
    };

    struct Availability {
        QVector<Card> due;      // ordered by due date, then id
        QVector<Card> newCards; // deck-file order, up to the daily cap
        QVector<int> duePerDeck;
        QVector<int> newPerDeck;
        QVector<int> dueIncludingNewPerDeck; // totalDue in CLI stats includes new cards
    };

    explicit StudyPlanner(StoreAdapter &store);

    void setDecks(const QVector<Deck> &decks) {
        m_decks = &decks;
        ++m_decksGeneration;
    }
    void configure(int newCardAllowance, int dayStartHour);

    bool refresh(QString *storeError = nullptr);
    void updateNewAllowances(QString *storeError = nullptr);

    FsrsState stateFor(const Card &card) const;
    // True when the learner paused the Card until a later Study day or
    // suspended it. Availability, Cram and session-only New cards share this
    // one test so they cannot disagree.
    bool isCardExcluded(const Card &card) const;
    Availability availability(const QString &deckName = {}) const;
    // One pass per snapshot backs every count below; a scope only selects which
    // entries are read. allDecks() sums the per-Deck records.
    QHash<QString, DeckCounts> countsByDeck() const;
    DeckCounts counts(const CountScope &scope) const;
    // Temporary migration shims, removed once every caller names its scope.
    // They exist for one commit so the old call sites keep building while the
    // adapters move onto counts().
    [[deprecated("use counts(CountScope)")]] int countDue(const QString &deckName = {}) const;
    [[deprecated("use counts(CountScope)")]] int availableCount(const QString &deckName = {}) const;
    [[deprecated("use counts(CountScope)")]] int newCount(const QString &deckName = {}) const;
    [[deprecated("use counts(CountScope)")]] int deckDue(int deckIndex) const;
    [[deprecated("use counts(CountScope)")]] int deckNew(int deckIndex) const;
    // Scheduled Review cards only: the due count without New cards. Home and
    // Study label these separately from New so one card cannot read as both.
    [[deprecated("use counts(CountScope)")]] int scheduledDueCount(const QString &deckName = {}) const;
    [[deprecated("use counts(CountScope)")]] int deckScheduledDue(int deckIndex) const;
    // Cards in the Deck whose Scheduling state has reps > 0, whether or not
    // they are due today. Independent of the search-filtered card list.
    [[deprecated("use counts(CountScope)")]] int deckScheduled(int deckIndex) const;
    QVector<Card> dueCards(const QString &deckName = {}) const;
    void reviewIds(const QString &deckName, QStringList *dueIds, QStringList *newIds) const;
    QVariantList deckSummaries(const QString &currentDeck) const;
    QVariantList cardList(const QString &currentDeck, const QString &filter, const QString &newText,
                          const QString &dueText) const;
    // Inputs to the stats summary: the review history plus the counts and
    // settings measured when the summary is requested.
    struct StatsSummaryInputs {
        ReviewSummary summary;
        int dueCount;
        int totalCards;
        int deckCount;
        int sessionReviewed;
        int sessionGood;
        double desiredRetention;
    };
    QVariantMap statsSummary(const StatsSummaryInputs &inputs, const QString &deckName = {}) const;
    // Read-only distribution of Cards by next scheduled return. An empty deck
    // name means all Decks, matching availability() and the Stats panel.
    QVariantMap forecast(const QString &deckName = {}) const;

private:
    struct StudySnapshot {
        QHash<QString, FsrsState> states;
        QHash<QString, QString> hashes;
        QHash<QString, CardFlag> flags;
        // Content hashes are computed once at refresh(); cards are kept so an
        // edited Card with the same id still fails the stale-hash guard.
        QHash<QString, Card> hashedCards;
        QSet<QString> validIds;
        // One allowance per Deck id. A future per-Deck setting only has to
        // replace the value each entry is seeded with.
        QHash<QString, int> newAllowanceByDeck;
        // New Cards rated today per Deck, so a count can report usage without
        // another Store read.
        QHash<QString, int> newUsedByDeck;
        qint64 now = 0;
    };

    struct CachedAvailability {
        quint64 snapshotGeneration = 0;
        quint64 decksGeneration = 0;
        QHash<QString, Availability> byDeckName;
    };

    struct CachedCounts {
        quint64 snapshotGeneration = 0;
        quint64 decksGeneration = 0;
        QHash<QString, DeckCounts> byDeck;
    };

    const QVector<Deck> &decks() const;
    CountScope scopeFor(const QString &deckName) const;

    StoreAdapter &m_store;
    const QVector<Deck> *m_decks = nullptr;
    StudySnapshot m_snapshot;
    bool m_snapshotValid = false;
    int m_newCardAllowance = 0;
    int m_dayStartHour = 0;
    quint64 m_snapshotGeneration = 0;
    quint64 m_decksGeneration = 0;
    mutable CachedAvailability m_availabilityCache;
    mutable CachedCounts m_countsCache;
};

// Binds the planner to the existing Store API without changing that API.
class StorePlannerAdapter : public StudyPlanner::StoreAdapter {
public:
    explicit StorePlannerAdapter(Store &store);

    void clearError() override;
    QHash<QString, FsrsState> states() const override;
    QHash<QString, QString> hashes() const override;
    QHash<QString, SchedulingRecord> schedulingRecords() const override;
    QHash<QString, CardFlag> cardFlags() const override;
    int newCardsOnStudyDay(int dayStartHour, const QString &deckId = {}) const override;
    QString lastError() const override;

private:
    Store &m_store;
};
