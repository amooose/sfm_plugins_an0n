#pragma once

// batch the motion path drawing
bool InstallMotionPathBatching();

// cap the motion path pulse repaint to Opt::pathPulseHz
bool InstallMotionPathPulseLimit();

// both of the above only hooked while Opt::batchMotionPath / Opt::pathPulseLimit are on
void RefreshPathBatchHooks();
