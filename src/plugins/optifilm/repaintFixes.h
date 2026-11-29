#pragma once

// cut redundant Qt repaints
bool InstallViewportEditorRepaintFix();
bool InstallViewportPaintDedupe();

// Element Viewer redraws capped to Opt::elementViewerCapHz during playback, on/off = Opt::elementViewerCap
bool InstallElementViewerCap();

// animation set editor sliders redraw at most Opt::controlSliderCapHz times a second during playback
// call after InstallElementViewerCap
bool InstallControlSliderCap();

// hooks / call patch of the ones above only in place while their option is on
void RefreshRepaintFixHooks();
