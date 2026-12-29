#pragma once
#include "encoderProtocol.h"

// ------------------ Handle live option toggles ------------------
// every hook gets installed at boot no matter what, each one checks its flag here
// Settings menu saves the cfg then calls Optifilm_ApplyConfig, which rereads these, no restart needed
namespace Opt {
inline bool memclear, smartKeyDrag, reduceFKLag, timelineFPSBoost, stopMDLCrash,
    batchMotionPath, deferScreenFlush, pathPulseLimit, editorRepaintFix, viewportPaintDedupe, cameraMouseFix,
    aoHalfRes, aoHalfResRaw, attrNameCache, fastExprParse, timerResolution1ms, uiPlaybackCap, sfmPriority,
    keepWindowDC, cacheDisplayQueries, skipHiddenPresent, unfocusedFullSpeed, elementViewerCap, controlSliderCap,
    cameraFovSync, fastModelPicker, f6AllToggle, asyncImageExport, fastExport, fastPngCompression, externalPngEncoder, warnOverlay, avgFpsCounter,
    flashGuard, // not a setting: on with deferScreenFlush on windows 11
    flushAfterGpuSync, // hidden key, cfg only, stays: part of deferScreenFlush, where it lets the held flushes go
    volumetricSinglePass, playheadRepaintTrim, volumetricCutFix, lockColumnRepaintFix, fastMotionCurves,
    multicoreViewport, // off by default
    multicoreExport, // off by default
    volumetricFast, // the viewport, needs volumetricSinglePass, off by default
    volumetricFastExport, // same for movie / image sequence exports, the checkbox in the Export Movie window
    videoExport, // PNG exports become one H.265 .mp4, set by Export: Movie, Format: MP4 in the Export Movie window
    exportPreview; // the export progress window's Show preview box, off by default
inline int videoQuality = EncoderProtocol::kDefaultVideoQuality; // MP4 only, 0..100
inline int smartKeyDrag_minMs = 14, pathPulseHz = 30, uiPlaybackCapHz = 60, aoResolution = 0, elementViewerCapHz = 30,
    controlSliderCapHz = 30, cameraMouseSpeed = 100, // cameraMouseSpeed: % of the windows cursor speed
    cameraMouseSmoothMs = 6; // spreads each mouse count over this many ms of frames, 0 = off
inline float aoTemporalPercent = 2.0f; // decimals allowed (0.5 - 100)
}
