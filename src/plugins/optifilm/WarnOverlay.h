#pragma once
#include <windows.h>

// red "will crash" note on SFM's MDL picker while the previewed model's animation faults (stopMDLCrash caught it)
class WarnOverlay
{
public:
    static WarnOverlay& Get();

    void Start();       // main thread, from Load
    void NotifyFault(); // any thread, every caught fault

private:
    WarnOverlay() = default;
};
