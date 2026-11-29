#pragma once

// timeline overlay repaints only the old + new playhead strips when the time moves, on/off = Opt::playheadRepaintTrim
bool InstallPlayheadRepaintTrim();

// hooks only in place while the option is on
void RefreshPlayheadRepaintHooks();
