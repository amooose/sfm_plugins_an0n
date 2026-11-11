#include <windows.h>
#include <cstdint>
#include "safetyhook.hpp"
#include "graphEditor_Stability.h"
#include "hookLifetime.h"
#include "hookSwitch.h"
#include "liveOptions.h"


extern uintptr_t ifm_base;

// the frame tick hook that ran RequestPythonString's queue is gone, nothing queues python anymore (F5 key removed)

static bool g_upperTimestripMouseIsDown = false;

SafetyHookMid g_upperTimestripMouseDown_hook{};
SafetyHookMid g_upperTimestripMouseUp_hook{};

void onUpperTimestripMouseDown(safetyhook::Context& ctx)
{
    g_upperTimestripMouseIsDown = true;
}

void onUpperTimestripMouseUp(safetyhook::Context& ctx)
{
    g_upperTimestripMouseIsDown = false;
}

// ------------------ Handle Ctrl+Z while dragging on the upper timestrip ------------------
// keyboard hook on SFM's main thread only, so other apps' keys never go through us
// and a busy SFM (exports, loading) can't lag typing anywhere else
static HHOOK g_keyboardHook = nullptr;

static LRESULT CALLBACK KeyboardProc(int nCode, WPARAM wParam, LPARAM lParam)
{
    // wParam = virtual key, eats both the press and release
    if (nCode >= 0 && Opt::graphEditorStability && g_upperTimestripMouseIsDown && wParam == 'Z' && (GetKeyState(VK_CONTROL) & 0x8000))
        return 1;
    return CallNextHookEx(g_keyboardHook, nCode, wParam, lParam);
}

static void Install_CtrlZSuppression()
{
    g_keyboardHook = SetWindowsHookExW(WH_KEYBOARD, KeyboardProc, nullptr, GetCurrentThreadId());
    if (g_keyboardHook)
        OutputDebugStringA("[SFM] Installed Ctrl+Z suppression (active during upper timestrip drag)\n");
    else
        OutputDebugStringA("[SFM] Failed to install Ctrl+Z suppression hook\n");
}

void Uninstall_CtrlZSuppression()
{
    if (g_keyboardHook)
    {
        UnhookWindowsHookEx(g_keyboardHook);
        g_keyboardHook = nullptr;
    }
}
// -----------------------------------------------------------------------------

// has to run on SFM's main thread (Load), the keyboard hook belongs to the thread that makes it
void Install_KeypressTimelineDisable()
{
    g_upperTimestripMouseDown_hook = safetyhook::create_mid(
        reinterpret_cast<void*>(ifm_base + 0x19D180),
        onUpperTimestripMouseDown);

    g_upperTimestripMouseUp_hook = safetyhook::create_mid(
        reinterpret_cast<void*>(ifm_base + 0x19AC80),
        onUpperTimestripMouseUp);

    Install_CtrlZSuppression();
    atexit([] {
        Uninstall_CtrlZSuppression();
        ForgetIfTargetUnloaded(g_upperTimestripMouseDown_hook);
        ForgetIfTargetUnloaded(g_upperTimestripMouseUp_hook);
    });

    OutputDebugStringA("[SFM] Installed keypress-based timeline disable\n");
}

// main thread (the keyboard hook belongs to the thread that makes it)
void RefreshGraphEditorStabilityHooks()
{
    const bool on = Opt::graphEditorStability;
    if (on && !g_upperTimestripMouseDown_hook.enabled())
        g_upperTimestripMouseIsDown = false; // might have missed a release while it was off
    Switch(g_upperTimestripMouseDown_hook, on);
    Switch(g_upperTimestripMouseUp_hook, on);
    if (on && !g_keyboardHook)
        Install_CtrlZSuppression();
    else if (!on && g_keyboardHook)
        Uninstall_CtrlZSuppression();
}
