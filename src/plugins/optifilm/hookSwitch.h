#pragma once
#include <windows.h>
#include <cstring>
#include "safetyhook.hpp"
#include <TrampolineHook.h>
#include "patch.h"

// ------------------ Handle switching hooks on / off live ------------------
// a hook only sits in SFM's code while a setting that needs it is on, off = SFM's original bytes are back
// the hook objects (and their trampolines) stay around, so calling the original through them keeps working
// every Refresh*Hooks runs on SFM's main thread: boot, Settings changes (Optifilm_ApplyConfig), F6
// -----------------------------------------------------------------------------

inline void Switch(SafetyHookInline& h, bool on)
{
    if (h && h.enabled() != on)
        (void)(on ? h.enable() : h.disable());
}

inline void Switch(SafetyHookMid& h, bool on)
{
    if (h && h.enabled() != on)
        (void)(on ? h.enable() : h.disable());
}

inline void Switch(TrampolineHook& h, bool on)
{
    if (on)
        h.Enable();
    else
        h.Disable();
}

// a 6 byte call site in ifm.dll we point at our own function, Set puts ours or SFM's bytes there
struct CallPatch
{
    unsigned char* site = nullptr;
    unsigned char  orig[6] = {}, ours[6] = {};
    bool           on = false;

    void Init(unsigned char* where, void* fn)
    {
        site = where;
        std::memcpy(orig, where, sizeof(orig));
        ours[0]           = 0xE8; // call fn; nop
        const int32_t rel = int32_t(reinterpret_cast<uintptr_t>(fn) - (reinterpret_cast<uintptr_t>(where) + 5));
        std::memcpy(ours + 1, &rel, 4);
        ours[5] = 0x90;
    }

    void Set(bool want)
    {
        if (!site || want == on)
            return;
        Patch::WriteBytes(site, want ? ours : orig, sizeof(orig));
        FlushInstructionCache(GetCurrentProcess(), site, sizeof(orig));
        on = want;
    }
};
