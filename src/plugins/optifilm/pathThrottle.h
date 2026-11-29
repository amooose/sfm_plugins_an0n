#pragma once

// reduceFKLag: reduce FK lag on IK rigs
bool InstallPathResampleThrottle();
void RefreshPathThrottleHook(); // hooked only while Opt::reduceFKLag is on
