#pragma once

#include <QObject>

class TestDeck : public QObject {
    Q_OBJECT

private slots:
    void deckParsesAndSerializes();
    void multilineFieldsRoundTrip();
    void separatorLineInsideFieldRoundTrips();
    void clozeCardsHideAndReveal();
    void deckCardIdIsStableAndIgnoresType();
    void deckContentHashPinsHashBytes();
    void deckLoadPreservesUnknownTypeText();
    void deckLoadAcceptsCaseInsensitiveKeysAndContinuations();
    void deckLoadReportsBrokenCardsAndSkipsThem();
    void deckLoadAllFiltersSortsAndReportsErrors();
    void deckSafeFileNameSanitizes();
    void deckSaveRoundTripsAndRejectsEmptyPath();
    void deckLintReportsDeckIssues();
    void deckLintRejectsClozeWithoutMarker();
    void deckLintNamesTheUnbalancedClozeBrace();
    void deckLintDedupesMathWarningsPerCard();
    void clozeMarkersAllowNestedBraces();
    void deckLintFileMatchesDirectoryLint();
    void deckLintFlagsMalformedContinuationAsError();
    void deckLintBytesMatchesLintFileWithoutReading();
    void deckSaveReportsCommittedBytes();
    void deckClozeEdgeCases();
};
