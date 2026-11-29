#pragma once

// volumetric lights in one full screen pass per light instead of 64 blended slices, on/off = Opt::volumetricSinglePass
bool InstallVolumetricSinglePass();
void RefreshVolumetricSinglePassHooks(); // device hooks only in place while it's on
