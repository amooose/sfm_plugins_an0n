#pragma once

// fewer window manager / GDI calls, on/off = Opt::cacheDisplayQueries
bool InstallWindowCallFixes();
void RefreshWindowCallHooks(); // hooked only while Opt::cacheDisplayQueries is on
