#pragma once

// a previous shot's leftover light no longer draws its volumetric over the new shot's (Opt::volumetricCutFix)
void InstallVolumetricCutFix();
void RefreshVolumetricCutFixHooks(); // hooks only in place while it's on
