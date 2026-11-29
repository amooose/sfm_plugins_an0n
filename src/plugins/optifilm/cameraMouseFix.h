#pragma once

// stop the camera whipping around with high polling rate mice
bool InstallCameraMouseFix();
void RefreshCameraMouseHook(); // hooked only while Opt::cameraMouseFix is on
