#pragma once

// opt12 / opt13 cut redundant Qt repaints
bool InstallViewportEditorRepaintFix();
bool InstallViewportPaintDedupe();

// Element Viewer redraws capped to Opt::elementViewerCapHz during playback, on/off = Opt::elementViewerCap
bool InstallElementViewerCap();

// hooks / call patch of the three above only in place while their option is on
void RefreshRepaintFixHooks();
