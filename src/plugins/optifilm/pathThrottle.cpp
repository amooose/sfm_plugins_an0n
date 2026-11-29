#include <windows.h>
#include <cstdint>
#include <cstring>
#include <intrin.h>
#include "plugin.h"
#include <TrampolineHook.h>
#include "hookSwitch.h"
#include "pathThrottle.h"
#include "liveOptions.h"

// ------------------ Handle FK lag on IK rigs ------------------
// moving a control makes SFM rebuild its whole motion path every update, which re-solves the full rig for every sample
// (~1200 rig solves, ~85ms per mouse move), thats why FK fingers on IK rigs lag so bad
// so we hold the path rebuild while youre still dragging and rebuild once 150ms after you stop
// rig itself always gets fully solved, only the dotted path waits

extern uintptr_t ifm_base;

constexpr uintptr_t kResampleLogs = 0x3064E0; // __thiscall void (path, float* settings, char keep)  ret 8
constexpr uintptr_t kDoPaintResampleRet = 0x30729F; // DoPaint's call
constexpr uintptr_t kPositionResampleRet = 0x306E22; // OnDataModelChanged asking for the path position
constexpr UINT kQuietMs = 150; // no changes for this long = rebuild

using fnResample = void(__thiscall*)(void* path, void* settings, int keep);
static fnResample oResample = nullptr;
static TrampolineHook g_hook;

static bool g_allowNext = false; // been quiet since the last change, paint requests can rebuild
static HWND g_timerWnd = nullptr;
static bool g_timerArmed = false;

// viewport is a native window titled "QViewportArea"
static BOOL CALLBACK FindViewport(HWND wnd, LPARAM out)
{
    char title[32] = {};
    GetWindowTextA(wnd, title, sizeof(title));
    if (strcmp(title, "QViewportArea") == 0) {
        InvalidateRect(wnd, nullptr, FALSE); // repaint -> DoPaint -> does the pending rebuild
        *reinterpret_cast<bool*>(out) = true;
    }
    return TRUE;
}

static BOOL CALLBACK FindViewportTop(HWND top, LPARAM out)
{
    DWORD pid = 0;
    GetWindowThreadProcessId(top, &pid);
    if (pid == GetCurrentProcessId()) {
        EnumChildWindows(top, FindViewport, out);
    }
    return TRUE;
}

static LRESULT CALLBACK TimerProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    if (msg == WM_TIMER){
        KillTimer(hwnd, 1);
        g_timerArmed = false;
        g_allowNext = true;
        bool found = false;
        EnumWindows(FindViewportTop, reinterpret_cast<LPARAM>(&found));
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

// restart = a change came in so start the quiet period over
static void ArmQuietTimer(bool restart)
{
    if (g_timerArmed && !restart)
        return;
    if (!g_timerWnd){
        WNDCLASSW wc = {};
        wc.lpfnWndProc = TimerProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"optifilm_pathThrottle";
        RegisterClassW(&wc);
        g_timerWnd = CreateWindowExW(0, wc.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, wc.hInstance,
                                     nullptr);
    }
    if (g_timerWnd && SetTimer(g_timerWnd, 1, kQuietMs, nullptr)) { // restarts it if already running
        g_timerArmed = true;
    }
    else {
        g_allowNext = true; // no timer, dont leave the path stale
    }
}

static void __fastcall hkResample(void* path, void* /*edx*/, void* settings, int keep)
{
    const uintptr_t ret = reinterpret_cast<uintptr_t>(_ReturnAddress()) - ifm_base;
    const bool ours = Opt::reduceFKLag && (ret == kDoPaintResampleRet || ret == kPositionResampleRet);
    if (ours){
        // position request = data just changed, paint requests rebuild once its quiet
        const bool change = ret == kPositionResampleRet;
        if (change) {
            g_allowNext = false;
        }
        if (!g_allowNext){
            // leave it dirty and just draw the old path
            ArmQuietTimer(change);
            return;
        }
    }
    oResample(path, settings, keep);
}

bool InstallPathResampleThrottle()
{
    static const unsigned char kPrologue[] = {0x55, 0x8B, 0xEC, 0x81, 0xEC, 0x00, 0x01, 0x00, 0x00}; // sub esp,100h
    if (std::memcmp(reinterpret_cast<void*>(ifm_base + kResampleLogs), kPrologue, sizeof(kPrologue)) != 0){
        LOG("motion path throttle: ifm.dll doesn't match, not installed\n");
        return false;
    }
    if (!g_hook.Install(ifm_base + kResampleLogs, (void*)&hkResample, sizeof(kPrologue))) {
        return false;
    }
    oResample = g_hook.GetOriginal<fnResample>();
    LOG("motion path rebuild throttle installed\n");
    return true;
}

// a held path still rebuilds: the quiet timer repaints the viewport, which goes straight to SFM's rebuild now
void RefreshPathThrottleHook()
{
    Switch(g_hook, Opt::reduceFKLag);
}
// -----------------------------------------------------------------------------
