#pragma once

#include <QObject>

class TestStudyPlanner : public QObject {
    Q_OBJECT

private slots:
    void noDecksIsSafe();
    void refreshReadsStatesAndHashes();
    void refreshUsesOneCombinedSchedulingRead();
    void refreshReadFailureCanBeInjectedAtStoreAdapter();
    void refreshBrokenStoreInvalidatesSnapshot();
    void configureLimitsAndCounts();
    void futureReviewsAreNotAvailable();
    void refreshRecomputesNewAllowanceFromReviewHistory();
    void updateNewAllowancesTracksRecordedRatings();
    void reviewIdsFollowAvailabilityOrder();
    void cardListFiltersAndFormats();
    void deckSummariesReportCounts();
    void statsSummaryNumericContract();
    void availabilityMemoisesPerDeckNameAndGeneration();
    void countsCoverEveryScopeAndField();
    void countsAreMemoisedAndSharedAcrossScopes();
    void stateForKeepsStaleHashGuardWithCachedHashes();
};
