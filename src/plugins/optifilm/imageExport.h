#pragma once

// png / jpg export frames compressed off SFM's main thread, on/off = Opt::asyncImageExport
// (+ Opt::fastPngCompression, Opt::externalPngEncoder = optifilm_resources/optifilm_encoder.exe for PNGs)
bool InstallImageExport();
bool ExportInProgress(); // movie, image sequence, poster or final encoder drain
void RefreshImageExportHooks(); // changes during an export take effect after EndLayoff
