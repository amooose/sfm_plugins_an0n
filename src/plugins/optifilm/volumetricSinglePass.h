#pragma once

// volumetric lights in one full screen pass per light instead of 64 blended slices, on/off = Opt::volumetricSinglePass
bool InstallVolumetricSinglePass();
bool FastVolumetrics(); // the faster, not quite the same ones for what SFM is drawing right now
void RefreshVolumetricSinglePassHooks(); // device hooks only in place while it's on
