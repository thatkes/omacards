#pragma once

#include "config.h"
#include "deck.h"
#include "deckrepository.h"
#include "domain.h"
#include "filehistory.h"
#include "ratingrecording.h"
#include "store.h"
#include "studyplanner.h"
#include "studysession.h"

#include <QObject>
#include <QStringList>
#include <QVariantList>
#include <QVariantMap>
#include <QVector>

#include <memory>

class Backend : public QObject {
    Q_OBJECT
    Q_PROPERTY(QStringList decks READ decks NOTIFY decksChanged)
    Q_PROPERTY(QString currentDeck READ currentDeck WRITE selectDeck NOTIFY currentDeckChanged)
    Q_PROPERTY(QString mode READ mode NOTIFY modeChanged)
    Q_PROPERTY(bool allDueSession READ allDueSession NOTIFY allDueSessionChanged)
    Q_PROPERTY(QString question READ question NOTIFY cardChanged)
    Q_PROPERTY(QString answer READ answer NOTIFY cardChanged)
    Q_PROPERTY(bool showingAnswer READ showingAnswer NOTIFY cardChanged)
    Q_PROPERTY(bool hasCard READ hasCard NOTIFY cardChanged)
    Q_PROPERTY(int dueCount READ dueCount NOTIFY dueCountChanged)
    Q_PROPERTY(int newCount READ newCount NOTIFY dueCountChanged)
    Q_PROPERTY(bool canAddNew READ canAddNew NOTIFY reviewActionChanged)
    Q_PROPERTY(QString reviewButtonLabel READ reviewButtonLabel NOTIFY reviewActionChanged)
    Q_PROPERTY(int deckDue READ deckDue NOTIFY dueCountChanged)
    Q_PROPERTY(int deckNew READ deckNew NOTIFY dueCountChanged)
    // New cards are reported only by deckNew/newCount; these count scheduled
    // Review cards, for the Current Deck and for the live session's scope.
    Q_PROPERTY(int deckScheduledDue READ deckScheduledDue NOTIFY dueCountChanged)
    Q_PROPERTY(int sessionScheduledDue READ sessionScheduledDue NOTIFY dueCountChanged)
    Q_PROPERTY(int allScheduledDue READ allScheduledDue NOTIFY dueCountChanged)
    Q_PROPERTY(int deckScheduled READ deckScheduled NOTIFY decksChanged)
    Q_PROPERTY(int deckSuspended READ deckSuspended NOTIFY decksChanged)
    Q_PROPERTY(int streak READ streak NOTIFY dueCountChanged)
    Q_PROPERTY(QVariantList deckList READ deckSummaries NOTIFY decksChanged)
    Q_PROPERTY(QVariantList deckSelector READ deckSelector NOTIFY decksChanged)
    Q_PROPERTY(int reviewed READ reviewed NOTIFY statsChanged)
    Q_PROPERTY(int good READ good NOTIFY statsChanged)
    Q_PROPERTY(int currentLeitnerBox READ currentLeitnerBox NOTIFY statsChanged)
    Q_PROPERTY(QVariantList boxDistribution READ boxDistribution NOTIFY statsChanged)
    Q_PROPERTY(int cramNextInCards READ cramNextInCards NOTIFY statsChanged)
    Q_PROPERTY(QString status READ status NOTIFY statusChanged)
    Q_PROPERTY(QString mathEngine READ mathEngine CONSTANT)
    Q_PROPERTY(int totalCards READ totalCards NOTIFY decksChanged)
    Q_PROPERTY(QVariantList cardList READ cardList NOTIFY cardsChanged)
    // The Library can look at another Deck's Cards without switching to it.
    // An empty libraryDeck means the Current Deck; the list then equals the
    // Library's own cardList.
    Q_PROPERTY(QString libraryDeck READ libraryDeck WRITE setLibraryDeck NOTIFY libraryDeckChanged)
    Q_PROPERTY(QVariantList libraryCardList READ libraryCardList NOTIFY cardsChanged)
    Q_PROPERTY(QString cardFilter READ cardFilter WRITE setCardFilter NOTIFY cardFilterChanged)
    Q_PROPERTY(bool canUndo READ canUndo NOTIFY historyChanged)
    Q_PROPERTY(bool canRedo READ canRedo NOTIFY historyChanged)
    Q_PROPERTY(QVariantMap lastImport READ lastImport NOTIFY lastImportChanged)
    Q_PROPERTY(QString currentCardId READ currentCardId NOTIFY cardChanged)
    // Test-mode results. testMissed lists the Cards the learner marked Missed,
    // in the order they were missed.
    Q_PROPERTY(bool testFinished READ testFinished NOTIFY cardChanged)
    Q_PROPERTY(int testSize READ testSize NOTIFY cardChanged)
    Q_PROPERTY(int testCorrect READ testCorrect NOTIFY cardChanged)
    Q_PROPERTY(QVariantList testMissed READ testMissed NOTIFY cardChanged)
    Q_PROPERTY(int newCardAllowance READ newCardAllowance WRITE setNewCardAllowance NOTIFY settingsChanged)
    Q_PROPERTY(double desiredRetention READ desiredRetention WRITE setDesiredRetention NOTIFY settingsChanged)
    Q_PROPERTY(int dayStartHour READ dayStartHour WRITE setDayStartHour NOTIFY settingsChanged)
    Q_PROPERTY(int minNewCardAllowance READ minNewCardAllowance CONSTANT)
    Q_PROPERTY(int maxNewCardAllowance READ maxNewCardAllowance CONSTANT)
    Q_PROPERTY(int minDayStartHour READ minDayStartHour CONSTANT)
    Q_PROPERTY(int maxDayStartHour READ maxDayStartHour CONSTANT)
    Q_PROPERTY(double minDesiredRetention READ minDesiredRetention CONSTANT)
    Q_PROPERTY(double maxDesiredRetention READ maxDesiredRetention CONSTANT)
    Q_PROPERTY(QString decksDirectory READ decksDirectory CONSTANT)

public:
    // Forwarded to StudySession so window tests can pin the Cram order. The
    // default shuffles on every rebuild, exactly as production always has.
    using CramOrder = StudySession::CramOrder;

    // Paths are required so callers cannot accidentally fall back to implicit
    // environment-driven locations. Use fromEnvironment() for that case.
    // The debounce argument is forwarded to DeckRepository for window tests;
    // production callers omit it and keep the 120 ms watcher interval.
    explicit Backend(const QString &decksDirectory, const QString &databasePath, CramOrder cramOrder = {},
                     QObject *parent = nullptr, int watcherDebounceMs = DeckRepository::kProductionReloadDebounceMs);
    static std::unique_ptr<Backend> fromEnvironment(QObject *parent = nullptr);

    bool initialize(QString *error = nullptr);

    // Keeps equations in the same ink as the surrounding QML labels.
    void setMathColors(const QString &questionColor, const QString &answerColor) {
        m_session.setMathColors(questionColor, answerColor);
    }

    QStringList decks() const { return m_deckRepo.deckNames(); }
    QString currentDeck() const { return m_currentDeck; }
    QString mode() const { return Domain::toString(m_mode); }
    // True while the live Study session was drawn from every Deck, not one.
    bool allDueSession() const { return m_allDueSession; }
    QString question() const { return m_session.question(); }
    QString answer() const { return m_session.answer(); }
    bool showingAnswer() const { return m_session.showingAnswer(); }
    bool hasCard() const { return m_session.hasCard(); }
    int dueCount() const { return m_session.dueCount(); }
    int newCount() const { return m_planner.counts(CountScope::deck(m_currentDeck)).newAvailable; }
    // Empty deck ids mean the Current Deck, matching the Home and CLI views.
    int newCardsOnStudyDay(const QString &deckId = {}) const;
    int newRemaining(const QString &deckId = {}) const;
    bool canAddNew() const {
        return m_mode == StudyMode::Review && !m_session.hasCard() && m_session.canAddAdditionalNew();
    }
    QString reviewButtonLabel() const;
    int deckDue() const { return m_planner.counts(CountScope::deck(m_currentDeck)).dueNow(); }
    int deckNew() const { return m_planner.counts(CountScope::deck(m_currentDeck)).newAvailable; }
    int deckScheduledDue() const { return m_planner.counts(CountScope::deck(m_currentDeck)).scheduledDue; }
    int sessionScheduledDue() const { return m_session.scheduledDueCount(); }
    int allScheduledDue() const { return m_planner.counts(CountScope::allDecks()).scheduledDue; }
    // Whole-Deck count of cards already in review (reps > 0), not due now and
    // not the search-filtered list.
    int deckScheduled() const { return m_planner.counts(CountScope::deck(m_currentDeck)).scheduledTotal; }
    int deckSuspended() const;
    int streak() const { return m_store.summary(m_dayStartHour).streak; }
    int reviewed() const { return m_session.reviewed(); }
    int good() const { return m_session.good(); }
    int currentLeitnerBox() const { return m_session.currentLeitnerBox(); }
    QVariantList boxDistribution() const;
    int cramNextInCards() const { return m_session.cramNextInCards(); }
    QString status() const { return m_session.status(); }
    QString mathEngine() const;
    int totalCards() const { return m_deckRepo.totalCards(); }
    QString decksDirectory() const { return m_deckRepo.decksDirectory(); }
    QString databasePath() const { return m_store.path(); }
    // Headless commands share the already-open Store instead of opening a
    // second connection to the same database file.
    Store &store() { return m_store; }
    QString cardFilter() const { return m_cardFilter; }
    QString currentCardId() const { return m_session.currentCardId(); }
    bool testFinished() const { return m_session.testFinished(); }
    int testSize() const { return m_session.testSize(); }
    int testCorrect() const { return m_session.testCorrect(); }
    // Non-const: it resolves Card ids through the repository's live index.
    QVariantList testMissed();
    QString libraryDeck() const { return m_libraryDeck; }
    void setLibraryDeck(const QString &name);
    QVariantList libraryCardList() const;
    bool canUndo() const { return m_history.canUndo(); }
    QVariantMap lastImport() const { return m_lastImport; }
    bool canRedo() const { return m_history.canRedo(); }
    int newCardAllowance() const { return m_newCardAllowance; }
    double desiredRetention() const { return m_desiredRetention; }
    int dayStartHour() const { return m_dayStartHour; }
    // Settings bounds live in Config; QML reads these instead of copying them.
    static constexpr int minNewCardAllowance() { return Config::kMinNewPerDay; }
    static constexpr int maxNewCardAllowance() { return Config::kMaxNewPerDay; }
    static constexpr int minDayStartHour() { return Config::kMinDayStartHour; }
    static constexpr int maxDayStartHour() { return Config::kMaxDayStartHour; }
    static constexpr double minDesiredRetention() { return Config::kMinRetention; }
    static constexpr double maxDesiredRetention() { return Config::kMaxRetention; }
    // The read surface the adapters share: one record per requested scope.
    DeckCounts counts(const CountScope &scope) const { return m_planner.counts(scope); }
    // Temporary migration shims, removed once every caller names its scope.
    [[deprecated("use counts(CountScope)")]] int availableCount(const QString &deckName = {}) const {
        return m_planner.counts(deckName.isEmpty() ? CountScope::allDecks() : CountScope::deck(deckName)).dueNow();
    }
    QVariantList deckSummaries() const;
    // Same summaries as deckSummaries(), ordered for the deck selector:
    // Current deck first, then last-studied order, then file order.
    QVariantList deckSelector() const;
    QVariantList cardList() const;
    ReviewSummary reviewSummary() const { return m_store.summary(m_dayStartHour); }

    QVector<Deck> allDecks() const { return m_deckRepo.decks(); }
    [[deprecated("use counts(CountScope)")]] int countDue(const QString &deckName = {}) const {
        return m_planner.counts(deckName.isEmpty() ? CountScope::allDecks() : CountScope::deck(deckName)).totalDue();
    }
    QVector<Card> dueCards(const QString &deckName = {}) const { return m_planner.dueCards(deckName); }
    QVector<Card> searchCards(const QString &text, const QString &deckName = {}) const {
        return m_deckRepo.searchCards(text, deckName);
    }

    // Headless helpers used by the agent CLI.
    bool createDeck(const QString &name, QString *error = nullptr, const QString &description = {});
    bool setDeckDescription(const QString &deckName, const QString &description, QString *error = nullptr);
    bool createCards(const QString &deckName, const QVector<CardDraft> &drafts, const QString *description,
                     QStringList *createdIds, QString *error = nullptr);
    bool createCard(const QString &deckName, const QString &question, const QString &answer,
                    const QString &type = "basic", const QString &tags = {}, QString *error = nullptr);
    bool modifyCard(const QString &deckName, const QString &cardId, const QString &question, const QString &answer,
                    const QString &type, const QString &tags, QString *error = nullptr, QString *finalId = nullptr);
    bool deleteCard(const QString &deckName, const QString &cardId, QString *error = nullptr);
    bool removeDeck(const QString &name, QString *error = nullptr);
    bool renameDeck(const QString &oldName, const QString &newName, DeckRename::Result *result,
                    QString *error = nullptr);
    bool importFile(const QString &path, const QString &deckName, QString *error = nullptr,
                    DeckImport::Result *report = nullptr);
    bool importCsv(const QString &path, const QString &deckName, QString *error = nullptr);
    bool importApkg(const QString &path, const QString &deckName, QString *error = nullptr);

public slots:
    Q_INVOKABLE void refresh();
    Q_INVOKABLE void selectDeck(const QString &name);
    Q_INVOKABLE void setMode(const QString &mode);
    Q_INVOKABLE void reveal();
    // Named `rate` rather than `answer` because `answer` is also the Q_PROPERTY
    // holding the revealed answer text; QML resolves the property first.
    Q_INVOKABLE void rate(int rating);
    Q_INVOKABLE void showNext();
    Q_INVOKABLE void reviewWhenEmpty(int count);
    // Home's All-decks Review action. Leaves Current Deck alone.
    Q_INVOKABLE void startAllDue();
    // A Test runs through the Current Deck without scheduling anything.
    Q_INVOKABLE void startTest();
    // The Test summary actions: cram only the missed Cards, or copy them into
    // a new Deck.
    Q_INVOKABLE void studyTestMissed();
    Q_INVOKABLE bool createDeckFromTestMissed(const QString &name);
    // Dialog actions return true when the write was accepted, so QML can keep
    // the dialog open with its input intact when the backend rejects it.
    Q_INVOKABLE bool newDeck(const QString &name);
    Q_INVOKABLE void addCard(const QString &question, const QString &answer);
    Q_INVOKABLE bool addCardDetails(const QString &question, const QString &answer, const QString &type,
                                    const QString &tags);
    Q_INVOKABLE void removeCurrentCard();
    Q_INVOKABLE void removeCard(const QString &cardId);
    // Pause skips the Card for the rest of this Study day; Suspend keeps it
    // out of Review and Cram until the Deck's suspended Cards are restored.
    Q_INVOKABLE void pauseCurrentCard();
    Q_INVOKABLE void suspendCurrentCard();
    Q_INVOKABLE void unsuspendAllCards();
    Q_INVOKABLE void deleteDeck(const QString &name);
    Q_INVOKABLE void deleteCurrentDeck();
    Q_INVOKABLE bool updateCard(const QString &cardId, const QString &question, const QString &answer,
                                const QString &type, const QString &tags);
    Q_INVOKABLE bool importFrom(const QString &path, const QString &deckName = {});
    Q_INVOKABLE void setCardFilter(const QString &filter);
    Q_INVOKABLE void setNewCardAllowance(int count);
    Q_INVOKABLE void setDesiredRetention(double retention);
    Q_INVOKABLE void setDayStartHour(int hour);
    Q_INVOKABLE void undo();
    Q_INVOKABLE void redo();
    Q_INVOKABLE void editDeckFile();
    Q_INVOKABLE void requestShow();
    Q_INVOKABLE QString statsText() const;
    Q_INVOKABLE QVariantMap statsSummary() const {
        return m_planner.statsSummary({m_store.summary(m_dayStartHour), dueCount(), totalCards(),
                                       static_cast<int>(m_deckRepo.deckNames().size()), reviewed(), good(),
                                       m_desiredRetention},
                                      m_currentDeck);
    }
    // Forecast is a read-only view of Scheduling state; QML passes an empty
    // name for all Decks, matching the Headless command's default.
    Q_INVOKABLE QVariantMap forecast(const QString &deckName = {}) const { return m_planner.forecast(deckName); }

signals:
    void decksChanged();
    void currentDeckChanged();
    void modeChanged();
    void allDueSessionChanged();
    void cardChanged();
    void dueCountChanged();
    void reviewActionChanged();
    void statsChanged();
    void statusChanged();
    void cardsChanged();
    void cardFilterChanged();
    void libraryDeckChanged();
    void historyChanged();
    void lastImportChanged();
    void settingsChanged();
    void showWindowRequested();
    void errorOccurred(const QString &message);

private:
    void recordDeckSelection(const QString &name);
    void setAllDueSession(bool on);
    void invalidateDerivedLists();
    void refreshBoxDistributionCache() const;

    Store m_store;
    FileHistory m_history;
    QVariantMap m_lastImport;
    StoreRatingAdapter m_ratingStore;
    RatingRecording m_ratings;
    DeckRepository m_deckRepo;
    StorePlannerAdapter m_plannerStore;
    StudyPlanner m_planner;
    StudySession m_session;
    int m_newCardAllowance = Config::kDefaultNewPerDay;
    double m_desiredRetention = Config::kDefaultRetention;
    int m_dayStartHour = Config::kDefaultDayStartHour;
    QString m_currentDeck;
    QString m_persistedDeck;
    QHash<QString, qint64> m_lastStudied;
    StudyMode m_mode = StudyMode::Review;
    // The Home button widens only the live Study session. Watcher refreshes must keep
    // that scope; any other study entry point drops it.
    bool m_allDueSession = false;
    QString m_cardFilter;
    QString m_libraryDeck;
    mutable QVariantList m_cardListCache;
    mutable QVariantList m_deckSummariesCache;
    mutable QVariantList m_deckSelectorCache;
    mutable QVariantList m_boxDistributionCache;
    mutable bool m_cardListCacheValid = false;
    mutable bool m_deckSummariesCacheValid = false;
    mutable bool m_deckSelectorCacheValid = false;
    mutable bool m_boxDistributionCacheValid = false;
};
