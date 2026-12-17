#pragma once

// motion editor curves drawn by us instead of Qt, on/off = Opt::fastMotionCurves
bool InstallMotionCurves();
void RefreshMotionCurvesHooks(); // hooked only while it's on
