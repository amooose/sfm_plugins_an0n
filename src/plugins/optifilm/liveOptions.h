#pragma once

// ------------------ Handle live option toggles ------------------
// every hook gets installed at boot no matter what, each one checks its flag here
// Settings menu saves the cfg then calls Optifilm_ApplyConfig, which rereads these, no restart needed
// -----------------------------------------------------------------------------
namespace Opt {
inline bool memclear, smartKeyDrag, reduceFKLag, timelineFPSBoost, stopMDLCrash, graphEditorStability,
    batchMotionPath, deferScreenFlush, pathPulseLimit, editorRepaintFix, viewportPaintDedupe, cameraMouseFix,
    aoHalfRes, aoHalfResRaw, attrNameCache, fastExprParse, timerResolution1ms, uiPlaybackCap, sfmPriority,
    keepWindowDC, cacheDisplayQueries, skipHiddenPresent, unfocusedFullSpeed, elementViewerCap,
    cameraFovSync, f6AllToggle, asyncImageExport, fastPngCompression, externalPngEncoder, warnOverlay, avgFpsCounter,
    flashGuard; // not a setting: on with deferScreenFlush on windows 11
inline int smartKeyDrag_minMs = 16, pathPulseHz = 30, uiPlaybackCapHz = 60, aoResolution = 0, elementViewerCapHz = 10;
inline float aoTemporalPercent = 10.0f; // decimals allowed (0.5 - 100)
}
