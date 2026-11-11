#pragma once

// ambient occlusion at half resolution, Opt::aoHalfRes = temporal (moving noise averaged over frames), Opt::aoHalfResRaw = plain
bool InstallAOHalfRes();
void RefreshAOHalfResHooks(); // device hooks only in place while one of the two is on
