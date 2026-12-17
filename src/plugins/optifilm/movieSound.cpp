#include <windows.h>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>
#include "plugin.h"
#include "safetyhook.hpp"
#include "hookLifetime.h"
#include "hookSwitch.h"
#include "liveOptions.h"
#include "movieSound.h"

// ------------------ Handle SFM opening the .wav for every exported frame (fastExport) ------------------
// the engine opens the .wav, adds one frame of sound and closes it again, every frame. opening a file takes ms with an
// antivirus looking at it. we collect the sound and let the engine write a lot of it at once

constexpr uintptr_t kWaveAppend = 0x4A6E0; // engine, cdecl (name, samples, bits, number of samples): adds to <name>.WAV
constexpr uintptr_t kWaveFixup = 0x4A7B0; // engine, cdecl (name): the sound is complete, fill in the sizes in the header
constexpr size_t kPiece = 1 << 20; // ~6 s

static SafetyHookInline g_appendHook, g_fixupHook;
static SRWLOCK g_lock = SRWLOCK_INIT; // the engine can mix on its own thread
static std::vector<char> g_sound;
static std::string g_name;

static void WriteOut() // g_lock held
{
    if (!g_sound.empty())
        g_appendHook.ccall<void>(g_name.c_str(), static_cast<const void*>(g_sound.data()), 8, int(g_sound.size()));
    g_sound.clear();
}

static void __cdecl hkWaveAppend(const char* name, const void* samples, int bits, int count)
{
    AcquireSRWLockExclusive(&g_lock);
    if (!name || g_name != name || !Opt::fastExport)
        WriteOut();
    if (!name || !Opt::fastExport)
        g_appendHook.ccall<void>(name, samples, bits, count);
    else
    {
        g_name = name;
        const auto* p = static_cast<const char*>(samples);
        g_sound.insert(g_sound.end(), p, p + bits * count / 8);
        if (g_sound.size() >= kPiece)
            WriteOut();
    }
    ReleaseSRWLockExclusive(&g_lock);
}

static void __cdecl hkWaveFixup(const char* name)
{
    AcquireSRWLockExclusive(&g_lock);
    WriteOut();
    ReleaseSRWLockExclusive(&g_lock);
    g_fixupHook.ccall<void>(name);
}

bool InstallMovieSound()
{
    const uintptr_t engine = reinterpret_cast<uintptr_t>(GetModuleHandleA("engine.dll"));
    // push ebp; mov ebp,esp; sub esp,10Xh | and where they add ".WAV" to the name
    static const BYTE kPrologue[] = {0x55, 0x8B, 0xEC, 0x81, 0xEC};
    if (!engine || memcmp(reinterpret_cast<void*>(engine + kWaveAppend), kPrologue, sizeof(kPrologue)) != 0 ||
        memcmp(reinterpret_cast<void*>(engine + kWaveFixup), kPrologue, sizeof(kPrologue)) != 0 ||
        memcmp(*reinterpret_cast<const char* const*>(engine + 0x4A719), ".WAV", 5) != 0)
    {
        LOG("movie sound: engine.dll doesn't match, not installed\n");
        return false;
    }
    // the one that writes the rest goes in first
    g_fixupHook = safetyhook::create_inline(reinterpret_cast<void*>(engine + kWaveFixup), reinterpret_cast<void*>(&hkWaveFixup));
    if (g_fixupHook)
        g_appendHook = safetyhook::create_inline(reinterpret_cast<void*>(engine + kWaveAppend), reinterpret_cast<void*>(&hkWaveAppend));
    atexit([] {
        ForgetIfTargetUnloaded(g_fixupHook);
        ForgetIfTargetUnloaded(g_appendHook);
    });
    LOG("movie sound %s\n", g_appendHook ? "installed" : "failed");
    return bool(g_appendHook);
}

void RefreshMovieSoundHooks()
{
    if (!Opt::fastExport)
    {
        AcquireSRWLockExclusive(&g_lock);
        WriteOut();
        ReleaseSRWLockExclusive(&g_lock);
    }
    Switch(g_fixupHook, Opt::fastExport);
    Switch(g_appendHook, Opt::fastExport);
}
// -----------------------------------------------------------------------------
