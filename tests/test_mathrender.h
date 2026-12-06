#pragma once

#include <QObject>

class TestMathRender : public QObject {
    Q_OBJECT

private slots:
    void mathFallsBackToUnicode();
    void tectonicRendererWritesExpectedTexPreamble();
    void tectonicRendererUsesSupportedFlags();
    void cacheOnlyEnvironmentSkipsTheDownloadPass();
    void cachedSvgKeepsNeutralInkAndThemesDataUri();
    void svgScaleUsesCachedMasterSize();
    void renderEscapesPlainTextAndRendersMath();
    void renderExpressionUnicodeFallbackIsStable();
    void unicodeMathCharacterization();
    void warningsDeduplicateAndFilterCommands();
    void depthlessSvgIsCroppedToItsBaseline();
    void formulasWithDepthKeepMiddleAlignment();
    void dviToolchainUsesNoShellEscapeAndNoFonts();
    void failedLatexRenderFallsBackToUnicode();
    void pdftocairoPixelUnitsScaleImageAndSvg();
    void cachedSvgSkipsSecondToolchainRun();
    void invalidInkNormalizesToBlack();
    void warmRendersMissingExpressionsAndSkipsHits();
    void placeholderRenderKeepsSvgAspectRatio();
    void liveRenderAndPrefetchShareOneCacheEntry();
    void failedQueuedRendersDoNotBlockLaterPrefetches();
};
