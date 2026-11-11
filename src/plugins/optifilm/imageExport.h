#pragma once

// png / jpg export frames compressed off SFM's main thread, on/off = Opt::asyncImageExport
// (+ Opt::fastPngCompression, Opt::externalPngEncoder = optifilm_resources/optifilm_encoder.exe for PNGs)
bool InstallImageExport();
void RefreshImageExportHooks(); // hooked only while Opt::asyncImageExport is on (or frames are still being written)
