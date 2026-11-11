#pragma once

// screen flush deferral, on/off = Opt::deferScreenFlush
bool InstallScreenFlushDeferral();
void RefreshScreenFlushHooks(); // Qt flush / DC / Present hooks only in place while an option needs them
