#pragma once

// opt14 stop the camera whipping around with high polling rate mice
bool InstallCameraMouseFix();
void RefreshCameraMouseHook(); // hooked only while Opt::cameraMouseFix is on
