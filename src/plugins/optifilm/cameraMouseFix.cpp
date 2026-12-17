#include <windows.h>
#include <cstdint>
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include "plugin.h"
#include <TrampolineHook.h>
#include "hookSwitch.h"
#include "hookLifetime.h"
#include "cameraMouseFix.h"
#include "liveOptions.h"

// ------------------ Handle camera mouse look using raw mouse input (cameraMouseFix) ------------------
// SFM's orbit/fly/look reads the cursor and warps it back to the center every move
// with 1000hz mice moves stack up and windows drops warps, so the camera gets huge deltas and whips around
// so we use the raw mouse movement (WM_INPUT) instead

extern uintptr_t ifm_base;

constexpr uintptr_t kWarpDelta = 0x1A1880;
constexpr uintptr_t kLook = 0x258F60; // fly / look, sfm_rotatespeed
constexpr uintptr_t kOrbit = 0x25BFF0; // orbit / pan / zoom, sfm_orbitspeed + sfm_panspeed
constexpr int kMode = 44; // viewport+0xB0, what the mouse is doing
constexpr int kModeOrbit = 2, kModeLook = 3;
constexpr DWORD kStopRawMs = 250; // no call for this long and no button held = drag over, stop listening to the mouse
constexpr USHORT kAnyButtonDown = RI_MOUSE_LEFT_BUTTON_DOWN | RI_MOUSE_RIGHT_BUTTON_DOWN | RI_MOUSE_MIDDLE_BUTTON_DOWN |
                                  RI_MOUSE_BUTTON_4_DOWN | RI_MOUSE_BUTTON_5_DOWN;
constexpr UINT_PTR kStopTimerId = 1;

struct QPointI
{
    int x, y;
};

using fnWarpDelta = int(__thiscall*)(void* viewport, int x, int y, int* dx, int* dy);
using fnMapToGlobal = QPointI*(__thiscall*)(void* widget, QPointI* ret, const QPointI* local);
using fnSetCursorPos = void(__cdecl*)(int x, int y);

static fnWarpDelta oWarpDelta = nullptr;
static fnSetCursorPos QCursor_setPos = nullptr;
static fnMapToGlobal mapToGlobal = nullptr;
static TrampolineHook g_hook;
static SafetyHookInline g_lookHook, g_orbitHook;

static HWND g_rawWnd = nullptr;
static LONG g_rawX = 0, g_rawY = 0; // raw movement since the last call
static float g_restX = 0, g_restY = 0; // part of a pixel left over
static float g_gain = 1.0f; // camera pixels per mouse count
static float g_turnScale = 1.0f; // what the next look / orbit still has to multiply by
// smoothing (cameraMouseSmoothMs): turning that's still owed, handed out a bit every call (fly mode calls every frame)
// look / orbit only take whole numbers, so the turn goes out in 1/256 steps and the speed gets divided by 256
constexpr float kSmoothSteps = 256.0f;
static float g_owedX = 0, g_owedY = 0, g_smoothRestX = 0, g_smoothRestY = 0;
static LARGE_INTEGER g_lastSmooth = {};
static bool g_absolute = false;
static bool g_listening = false;
static DWORD g_lastCall = 0;

// raw mouse only while a camera drag is going, otherwise every mouse move (even in other apps) would hit SFM
static bool ListenRaw(bool on)
{
    RAWINPUTDEVICE rid = {0x01, 0x02, DWORD(on ? RIDEV_INPUTSINK : RIDEV_REMOVE), on ? g_rawWnd : nullptr}; // generic desktop, mouse
    if (!RegisterRawInputDevices(&rid, 1, sizeof(rid)))
        return false;
    g_listening = on;
    return true;
}

// held = a drag can go on after a pause
static bool AnyButtonHeld()
{
    for (int key : {VK_LBUTTON, VK_RBUTTON, VK_MBUTTON, VK_XBUTTON1, VK_XBUTTON2})
        if (GetAsyncKeyState(key) & 0x8000)
            return true;
    return false;
}

// how far windows moves the cursor per mouse count, so 100% feels like SFM without this
// = pointer speed setting * display scaling (mouse acceleration cant be matched, thats the speed without it)
static float CursorGain(void* viewport)
{
    static const float kSpeed[] = {1 / 32.f, 1 / 16.f, 1 / 8.f, 2 / 8.f, 3 / 8.f, 4 / 8.f, 5 / 8.f, 6 / 8.f, 7 / 8.f, 1.f,
                                   1.25f, 1.5f, 1.75f, 2.f, 2.25f, 2.5f, 2.75f, 3.f, 3.25f, 3.5f}; // pointer speed 1 - 20
    int speed = 10;
    SystemParametersInfoW(SPI_GETMOUSESPEED, 0, &speed, 0);

    QPointI corner{0, 0}, global{};
    mapToGlobal(viewport, &global, &corner);
    UINT dpiX = 96, dpiY = 96;
    using fnMonitorDpi = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*); // windows 8.1+
    static const fnMonitorDpi monitorDpi = [] {
        HMODULE shcore = LoadLibraryW(L"shcore.dll");
        return shcore ? reinterpret_cast<fnMonitorDpi>(GetProcAddress(shcore, "GetDpiForMonitor")) : nullptr;
    }();
    if (monitorDpi)
        monitorDpi(MonitorFromPoint({global.x, global.y}, MONITOR_DEFAULTTONEAREST), 0, &dpiX, &dpiY);
    return kSpeed[(std::clamp)(speed, 1, 20) - 1] * float(dpiX) / 96.0f;
}

static LRESULT CALLBACK RawInputProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    if (msg == WM_TIMER && wParam == kStopTimerId)
    {
        if (GetTickCount() - g_lastCall > kStopRawMs && !AnyButtonHeld())
        {
            KillTimer(hwnd, kStopTimerId);
            ListenRaw(false);
        }
        return 0;
    }
    if (msg == WM_INPUT)
    {
        RAWINPUT raw;
        UINT size = sizeof(raw);
        if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lParam), RID_INPUT, &raw, &size, sizeof(RAWINPUTHEADER)) !=
                UINT(-1) &&
            raw.header.dwType == RIM_TYPEMOUSE)
        {
            if (raw.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE)
                g_absolute = true;
            else if (raw.data.mouse.usButtonFlags & kAnyButtonDown)
                g_rawX = g_rawY = 0; // new drag, whatever came before isnt part of it
            else
            {
                g_rawX += raw.data.mouse.lLastX;
                g_rawY += raw.data.mouse.lLastY;
            }
        }
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

// whole pixels for everything that isnt turning the camera, the leftover part goes to the next move
static int Scaled(LONG raw, float& rest)
{
    const float v = float(raw) * g_gain + rest;
    const int whole = int(v);
    rest = v - float(whole);
    return whole;
}

static int CameraDelta(void* viewport, int x, int y, int* dx, int* dy)
{
    if (g_absolute || !Opt::cameraMouseFix)
        return oWarpDelta(viewport, x, y, dx, dy);
    if (!g_listening)
    {
        // first move of a drag (or after a pause) is SFM's own, raw movement comes in from the next call
        if (ListenRaw(true))
        {
            SetTimer(g_rawWnd, kStopTimerId, kStopRawMs, nullptr);
            g_rawX = g_rawY = 0;
            g_restX = g_restY = 0;
            g_owedX = g_owedY = g_smoothRestX = g_smoothRestY = 0;
            QueryPerformanceCounter(&g_lastSmooth);
            g_gain = CursorGain(viewport) * float(Opt::cameraMouseSpeed) / 100.0f;
            g_lastCall = GetTickCount();
        }
        return oWarpDelta(viewport, x, y, dx, dy);
    }
    g_lastCall = GetTickCount();

    int* self = static_cast<int*>(viewport);
    *dx = Scaled(g_rawX, g_restX);
    *dy = Scaled(g_rawY, g_restY);
    self[55] += *dx;
    self[56] += *dy;
    // turning the camera gets the mouse counts as they are and the speed goes on the angle (hkLook / hkOrbit)
    // rounded to whole pixels, slow movement came out as uneven steps
    if (g_lookHook && g_orbitHook && (self[kMode] == kModeLook || self[kMode] == kModeOrbit))
    {
        *dx = g_rawX;
        *dy = g_rawY;
        g_turnScale = g_gain;
        LARGE_INTEGER now, freq;
        QueryPerformanceCounter(&now);
        QueryPerformanceFrequency(&freq);
        const float ms = float(double(now.QuadPart - g_lastSmooth.QuadPart) * 1000.0 / double(freq.QuadPart));
        g_lastSmooth = now;
        if (Opt::cameraMouseSmoothMs > 0)
        {
            // hand out the part of what's owed that this much time covers (exponential, like a spring catching up)
            g_owedX += float(g_rawX);
            g_owedY += float(g_rawY);
            const float part = 1.0f - std::exp(-ms / float(Opt::cameraMouseSmoothMs));
            const float outX = g_owedX * part * kSmoothSteps + g_smoothRestX, outY = g_owedY * part * kSmoothSteps + g_smoothRestY;
            *dx = int(std::lround(outX));
            *dy = int(std::lround(outY));
            g_smoothRestX = outX - float(*dx);
            g_smoothRestY = outY - float(*dy);
            g_owedX -= float(*dx) / kSmoothSteps;
            g_owedY -= float(*dy) / kSmoothSteps;
            g_turnScale = g_gain / kSmoothSteps;
        }
    }
    g_rawX = g_rawY = 0;

    // keep the hidden cursor over the viewport, only when it got far from the center
    // (SFM warps it on every move, and each warp is another mouse move to handle)
    const int* geom = reinterpret_cast<const int*>(self[4]); // QWidgetData: crect at +16 (x1,y1,x2,y2)
    const int w = geom[6] - geom[4], h = geom[7] - geom[5];
    QPointI cursor{x, y};
    if (std::abs(x - w / 2) > w / 4 || std::abs(y - h / 2) > h / 4)
    {
        cursor = {w / 2, h / 2};
        QPointI global{};
        mapToGlobal(viewport, &global, &cursor);
        QCursor_setPos(global.x, global.y);
    }
    self[53] = cursor.x;
    self[54] = cursor.y;
    return cursor.y;
}

static int __fastcall hkWarpDelta(void* viewport, void* edx, int x, int y, int* dx, int* dy)
{
    g_turnScale = 1.0f;
    return CameraDelta(viewport, x, y, dx, dy);
}

static float TakeTurnScale()
{
    const float scale = g_turnScale;
    g_turnScale = 1.0f;
    return scale;
}

static void __fastcall hkLook(void* camera, void* edx, int dx, int dy, float speed, int roll)
{
    g_lookHook.thiscall<void>(camera, dx, dy, speed * TakeTurnScale(), roll);
}

static void __fastcall hkOrbit(void* camera, void* edx, int dx, int dy, float orbitSpeed, float panSpeed, int buttons)
{
    const float scale = TakeTurnScale();
    g_orbitHook.thiscall<void>(camera, dx, dy, orbitSpeed * scale, panSpeed * scale, buttons);
}

bool InstallCameraMouseFix()
{
    HMODULE qtGui = GetModuleHandleA("QtGui4.dll");
    if (!qtGui)
        return false;
    QCursor_setPos = reinterpret_cast<fnSetCursorPos>(GetProcAddress(qtGui, "?setPos@QCursor@@SAXHH@Z"));
    mapToGlobal = reinterpret_cast<fnMapToGlobal>(GetProcAddress(qtGui, "?mapToGlobal@QWidget@@QBE?AVQPoint@@ABV2@@Z"));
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
    WNDCLASSW wc = {};
    wc.lpfnWndProc = &RawInputProc;
    wc.hInstance = GetModuleHandleW(nullptr);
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

    static const unsigned char kLookStart[] = {0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x18, 0x80, 0x7D, 0x14, 0x00};
    static const unsigned char kOrbitStart[] = {0x55, 0x8B, 0xEC, 0x8B, 0x45, 0x18, 0x83, 0xEC, 0x30, 0x48};
    if (std::memcmp(reinterpret_cast<void*>(ifm_base + kLook), kLookStart, sizeof(kLookStart)) == 0 &&
        std::memcmp(reinterpret_cast<void*>(ifm_base + kOrbit), kOrbitStart, sizeof(kOrbitStart)) == 0)
    {
        g_lookHook = safetyhook::create_inline(reinterpret_cast<void*>(ifm_base + kLook), reinterpret_cast<void*>(&hkLook));
        g_orbitHook = safetyhook::create_inline(reinterpret_cast<void*>(ifm_base + kOrbit), reinterpret_cast<void*>(&hkOrbit));
        atexit([] {
            ForgetIfTargetUnloaded(g_lookHook);
            ForgetIfTargetUnloaded(g_orbitHook);
        });
    }
    if (!g_lookHook || !g_orbitHook)
        LOG("camera mouse fix: look / orbit not hooked, turning goes in whole pixels\n");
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
    Switch(g_lookHook, Opt::cameraMouseFix);
    Switch(g_orbitHook, Opt::cameraMouseFix);
    g_turnScale = 1.0f;
}
// -----------------------------------------------------------------------------
