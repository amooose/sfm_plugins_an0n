#include <windows.h>
#include <cwchar>
#include "plugin.h"
#include "safetyhook.hpp"
#include "hookLifetime.h"
#include "hookSwitch.h"
#include "windowCalls.h"
#include "liveOptions.h"

// ------------------ Handle window manager / GDI calls that other apps slow down ------------------
// GDI and window manager calls go through one lock every app shares, so a busy app elsewhere stalls SFM's main thread
// these cut the ones SFM makes over and over for nothing:
// cacheDisplayQueries: Qt asks GetDeviceCaps for the screen dpi constantly, DXVK asks EnumDisplaySettings for the
//   current mode every frame, both answers only change when you change display settings, so we keep them for 1s

namespace {

constexpr DWORD kCacheMs = 1000;

SafetyHookInline g_getDeviceCapsHook, g_enumDisplayHook, g_enumDisplayExHook;
SRWLOCK          g_lock = SRWLOCK_INIT;

// ---- GetDeviceCaps: only the dpi, those are per display and dont change with what's selected into the DC ----
struct CapsEntry
{
    HDC   dc;
    int   index;
    int   value;
    DWORD tick;
};
CapsEntry g_caps[16];
int       g_capsNext = 0;

int WINAPI hkGetDeviceCaps(HDC dc, int index)
{
    if (!Opt::cacheDisplayQueries || (index != LOGPIXELSX && index != LOGPIXELSY))
        return g_getDeviceCapsHook.stdcall<int>(dc, index);
    const DWORD now = GetTickCount();
    AcquireSRWLockShared(&g_lock);
    for (const CapsEntry& e : g_caps)
        if (e.dc == dc && e.index == index && now - e.tick < kCacheMs)
        {
            const int v = e.value;
            ReleaseSRWLockShared(&g_lock);
            return v;
        }
    ReleaseSRWLockShared(&g_lock);
    const int v = g_getDeviceCapsHook.stdcall<int>(dc, index);
    AcquireSRWLockExclusive(&g_lock);
    g_caps[g_capsNext] = {dc, index, v, now};
    g_capsNext = (g_capsNext + 1) % 16;
    ReleaseSRWLockExclusive(&g_lock);
    return v;
}

// ---- EnumDisplaySettings(Ex)W for the current mode ----
struct ModeEntry
{
    wchar_t  device[CCHDEVICENAME + 1];
    DWORD    flags;
    DEVMODEW mode;
    BOOL     result;
    DWORD    tick;
};
ModeEntry g_modes[8];
int       g_modesNext = 0;

BOOL CachedMode(LPCWSTR device, DWORD flags, DEVMODEW* mode, BOOL (*real)(LPCWSTR, DEVMODEW*, DWORD))
{
    // only the current mode, and only callers that dont ask for driver extra bytes
    if (!Opt::cacheDisplayQueries || !mode || mode->dmSize != sizeof(DEVMODEW) || mode->dmDriverExtra)
        return real(device, mode, flags);
    const wchar_t* name = device ? device : L"";
    const DWORD    now  = GetTickCount();
    AcquireSRWLockShared(&g_lock);
    for (const ModeEntry& e : g_modes)
        if (e.tick && now - e.tick < kCacheMs && e.flags == flags && wcscmp(e.device, name) == 0)
        {
            *mode       = e.mode;
            BOOL result = e.result;
            ReleaseSRWLockShared(&g_lock);
            return result;
        }
    ReleaseSRWLockShared(&g_lock);
    const BOOL result = real(device, mode, flags);
    AcquireSRWLockExclusive(&g_lock);
    ModeEntry& e = g_modes[g_modesNext];
    g_modesNext  = (g_modesNext + 1) % 8;
    wcsncpy_s(e.device, name, _TRUNCATE);
    e.flags  = flags;
    e.mode   = *mode;
    e.result = result;
    e.tick   = now ? now : 1;
    ReleaseSRWLockExclusive(&g_lock);
    return result;
}

BOOL RealEnum(LPCWSTR device, DEVMODEW* mode, DWORD)
{
    return g_enumDisplayHook.stdcall<BOOL>(device, ENUM_CURRENT_SETTINGS, mode);
}

BOOL RealEnumEx(LPCWSTR device, DEVMODEW* mode, DWORD flags)
{
    return g_enumDisplayExHook.stdcall<BOOL>(device, ENUM_CURRENT_SETTINGS, mode, flags);
}

BOOL WINAPI hkEnumDisplaySettingsW(LPCWSTR device, DWORD modeNum, DEVMODEW* mode)
{
    if (modeNum != ENUM_CURRENT_SETTINGS)
        return g_enumDisplayHook.stdcall<BOOL>(device, modeNum, mode);
    return CachedMode(device, 0x80000000, mode, &RealEnum); // flags slot used to tell the two apart
}

BOOL WINAPI hkEnumDisplaySettingsExW(LPCWSTR device, DWORD modeNum, DEVMODEW* mode, DWORD flags)
{
    if (modeNum != ENUM_CURRENT_SETTINGS)
        return g_enumDisplayExHook.stdcall<BOOL>(device, modeNum, mode, flags);
    return CachedMode(device, flags, mode, &RealEnumEx);
}

} // namespace

bool InstallWindowCallFixes()
{
    HMODULE gdi32  = GetModuleHandleA("gdi32.dll");
    HMODULE user32 = GetModuleHandleA("user32.dll");
    if (gdi32)
        g_getDeviceCapsHook = safetyhook::create_inline(GetProcAddress(gdi32, "GetDeviceCaps"), reinterpret_cast<void*>(&hkGetDeviceCaps));
    if (user32)
    {
        g_enumDisplayHook   = safetyhook::create_inline(GetProcAddress(user32, "EnumDisplaySettingsW"), reinterpret_cast<void*>(&hkEnumDisplaySettingsW));
        g_enumDisplayExHook = safetyhook::create_inline(GetProcAddress(user32, "EnumDisplaySettingsExW"), reinterpret_cast<void*>(&hkEnumDisplaySettingsExW));
    }
    atexit([] {
        ForgetIfTargetUnloaded(g_getDeviceCapsHook);
        ForgetIfTargetUnloaded(g_enumDisplayHook);
        ForgetIfTargetUnloaded(g_enumDisplayExHook);
    });
    LOG("window call fixes installed (display query cache %s)\n", g_getDeviceCapsHook && g_enumDisplayHook ? "ok" : "partly failed");
    return true;
}

// cache entries go stale while it's off, they're only 1s anyway, start clean when it comes back
void RefreshWindowCallHooks()
{
    if (Opt::cacheDisplayQueries && g_getDeviceCapsHook && !g_getDeviceCapsHook.enabled())
    {
        AcquireSRWLockExclusive(&g_lock);
        memset(g_caps, 0, sizeof(g_caps));
        for (ModeEntry& e : g_modes)
            e.tick = 0;
        ReleaseSRWLockExclusive(&g_lock);
    }
    Switch(g_getDeviceCapsHook, Opt::cacheDisplayQueries);
    Switch(g_enumDisplayHook, Opt::cacheDisplayQueries);
    Switch(g_enumDisplayExHook, Opt::cacheDisplayQueries);
}
// -----------------------------------------------------------------------------
