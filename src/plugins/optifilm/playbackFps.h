#pragma once

// playback Avg FPS counter (label lives in the status bar, added by the menu script)
bool InstallPlaybackFps();
void ResetPlaybackFpsAverage();
void RefreshPlaybackFpsHook(); // counts frames only while Opt::avgFpsCounter is on

// SFM is playing back (Toggle Play), not paused
bool SfmPlaying();

// SFM is exporting a movie / image sequence / poster
bool SfmExporting();
bool SfmExportingMovie(); // not for posters
bool SfmExportingPoster();
