#include <windows.h>
#include <cstdint>
#include <cstring>
#include "plugin.h"
#include <TrampolineHook.h>
#include "hookSwitch.h"
#include "cameraMouseFix.h"
#include "liveOptions.h"

// ------------------ Handle camera mouse look using raw mouse input (opt14) ------------------
// SFM's orbit/fly/look reads the cursor and warps it back to the center every move
// with 1000hz mice moves stack up and windows drops warps, so the camera gets huge deltas and whips around
// so we use the raw mouse movement (WM_INPUT) instead

extern uintptr_t ifm_base;

namespace {

constexpr uintptr_t kWarpDelta   = 0x1A1880;
constexpr DWORD     kNewDragMs   = 100; // no call for this long = new drag, drop old movement
constexpr DWORD     kStopRawMs   = 250; // no call for this long = drag over, stop listening to the mouse
constexpr UINT_PTR  kStopTimerId = 1;

struct QPointI
{
    int x, y;
};

using fnWarpDelta     = int(__thiscall*)(void* viewport, int x, int y, int* dx, int* dy);
using fnMapToGlobal   = QPointI*(__thiscall*)(void* widget, QPointI* ret, const QPointI* local);
using fnSetCursorPos  = void(__cdecl*)(int x, int y);

fnWarpDelta    oWarpDelta     = nullptr;
fnSetCursorPos QCursor_setPos = nullptr;
fnMapToGlobal  mapToGlobal    = nullptr;
TrampolineHook g_hook;

HWND  g_rawWnd    = nullptr;
LONG  g_rawX      = 0, g_rawY = 0; // raw movement since the last call
bool  g_absolute  = false;
bool  g_listening = false;
DWORD g_lastCall  = 0;

// raw mouse only while a camera drag is going, otherwise every mouse move (even in other apps) would hit SFM
bool ListenRaw(bool on)
{
    RAWINPUTDEVICE rid = {0x01, 0x02, DWORD(on ? RIDEV_INPUTSINK : RIDEV_REMOVE), on ? g_rawWnd : nullptr}; // generic desktop, mouse
    if (!RegisterRawInputDevices(&rid, 1, sizeof(rid)))
        return false;
    g_listening = on;
    return true;
}

LRESULT CALLBACK RawInputProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    if (msg == WM_TIMER && wParam == kStopTimerId)
    {
        if (GetTickCount() - g_lastCall > kStopRawMs)
        {
            KillTimer(hwnd, kStopTimerId);
            ListenRaw(false);
        }
        return 0;
    }
    if (msg == WM_INPUT)
    {
        RAWINPUT raw;
        UINT     size = sizeof(raw);
        if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lParam), RID_INPUT, &raw, &size, sizeof(RAWINPUTHEADER)) !=
                UINT(-1) &&
            raw.header.dwType == RIM_TYPEMOUSE)
        {
            if (raw.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE)
                g_absolute = true;
            else
            {
                g_rawX += raw.data.mouse.lLastX;
                g_rawY += raw.data.mouse.lLastY;
            }
        }
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

int __fastcall hkWarpDelta(void* viewport, void* edx, int x, int y, int* dx, int* dy)
{
    if (g_absolute || !Opt::cameraMouseFix)
        return oWarpDelta(viewport, x, y, dx, dy);
    if (!g_listening)
    {
        // drag just started, raw movement starts coming in from the next call
        if (!ListenRaw(true))
            return oWarpDelta(viewport, x, y, dx, dy);
        SetTimer(g_rawWnd, kStopTimerId, kStopRawMs, nullptr);
    }

    const DWORD now = GetTickCount();
    if (now - g_lastCall > kNewDragMs)
        g_rawX = g_rawY = 0; // from before this drag
    g_lastCall = now;

    int* self = static_cast<int*>(viewport);
    *dx       = g_rawX;
    *dy       = g_rawY;
    g_rawX = g_rawY = 0;
    self[55] += *dx;
    self[56] += *dy;

    // keep the hidden cursor over the viewport like SFM does
    const int* geom = reinterpret_cast<const int*>(self[4]); // QWidgetData: crect at +16 (x1,y1,x2,y2)
    QPointI    center{(geom[6] - geom[4]) / 2, (geom[7] - geom[5]) / 2};
    QPointI    global{};
    mapToGlobal(viewport, &global, &center);
    QCursor_setPos(global.x, global.y);
    self[53] = center.x;
    self[54] = center.y;
    return center.y;
}

} // namespace

bool InstallCameraMouseFix()
{
    HMODULE qtGui = GetModuleHandleA("QtGui4.dll");
    if (!qtGui)
        return false;
    QCursor_setPos = reinterpret_cast<fnSetCursorPos>(GetProcAddress(qtGui, "?setPos@QCursor@@SAXHH@Z"));
    mapToGlobal    = reinterpret_cast<fnMapToGlobal>(GetProcAddress(qtGui, "?mapToGlobal@QWidget@@QBE?AVQPoint@@ABV2@@Z"));
    if (!QCursor_setPos || !mapToGlobal)
        return false;

    static const unsigned char kPrologue[] = {0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x18}; // sub esp,18h
    if (std::memcmp(reinterpret_cast<void*>(ifm_base + kWarpDelta), kPrologue, sizeof(kPrologue)) != 0)
    {
        LOG("camera mouse fix: ifm.dll doesn't match, not installed\n");
        return false;
    }

    // raw mouse input goes to a message only window on the main thread
    // try it once here so we know it works, then it's only on during camera drags
    WNDCLASSW wc     = {};
    wc.lpfnWndProc   = &RawInputProc;
    wc.hInstance     = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"OptifilmRawMouse";
    RegisterClassW(&wc);
    g_rawWnd = CreateWindowExW(0, wc.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, wc.hInstance, nullptr);
    if (!g_rawWnd || !ListenRaw(true))
    {
        LOG("camera mouse fix: raw mouse input unavailable, not installed\n");
        return false;
    }
    ListenRaw(false);

    if (!g_hook.Install(ifm_base + kWarpDelta, (void*)&hkWarpDelta, sizeof(kPrologue)))
        return false;
    oWarpDelta = g_hook.GetOriginal<fnWarpDelta>();
    LOG("camera mouse fix installed (raw mouse input)\n");
    return true;
}

void RefreshCameraMouseHook()
{
    if (!Opt::cameraMouseFix && g_listening)
    {
        KillTimer(g_rawWnd, kStopTimerId);
        ListenRaw(false);
    }
    Switch(g_hook, Opt::cameraMouseFix);
}
// -----------------------------------------------------------------------------
