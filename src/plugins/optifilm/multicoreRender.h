#pragma once

// the viewport drawn on a second core, on/off = Opt::multicoreViewport, exports = Opt::multicoreExport
// to take it out again: delete multicoreRender.cpp / .h, multicoreMaterials.cpp / .h
// and every line that says multicore in optifilm.cpp, liveOptions.h and optifilm.vcxproj
// not in the Settings menu yet, still being tested
void InstallMulticoreRender();
void RefreshMulticoreRender(); // Settings / F6, main thread
void MulticoreTakeOver(); // main thread: the second thread finishes, this frame is drawn on the main thread
