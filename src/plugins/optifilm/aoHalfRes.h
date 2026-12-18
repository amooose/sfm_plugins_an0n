#pragma once

// ambient occlusion at half resolution, Opt::aoHalfRes = temporal (moving noise averaged over frames), Opt::aoHalfResSmooth = one frame only (4x4 noise blurred away), Opt::aoHalfResRaw = plain
bool InstallAOHalfRes();
void RefreshAOHalfResHooks(); // device hooks only in place while one of the two is on
