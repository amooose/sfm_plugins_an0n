#include <windows.h>
#include <cstdint>
#include <cstring>
#include <vector>
#include <d3d9.h>
#include "plugin.h"
#include "safetyhook.hpp"
#include "screenFlushDefer.h"
#include "sfmDevice.h"
#include "hookLifetime.h"
#include "hookSwitch.h"
#include "liveOptions.h"
#include "playbackFps.h"

// ------------------ Handle deferring Qt screen flushes (deferScreenFlush) ------------------
// Qt blits the UI right after the viewport Present, which makes the CPU sit and wait on the GPU (~6ms a frame)
// so we hold the flushes and run them right before the next Present instead, GPU is done by then
// skipped if the widget died, timer runs anything still waiting after 20ms
// a widget that flushes again while one is waiting gets merged into it, one GetDC + BitBlt instead of several
// during playback the held flushes only go out uiPlaybackCapHz times a second, the viewport still presents every frame
// keepWindowDC: each copy also did GetDC + ReleaseDC, which takes windows' window manager lock that every app shares
// so we keep one DC per window for our flushes instead, checked with WindowFromDC before every reuse
// skipHiddenPresent: the frame you see is presented by the viewport's Qt paint (scene render target + overlays),
// the engine also presents at the end of every frame to its own window, which SFM keeps hidden, so we drop those
// flashGuard (win11 only, always with the deferral): on some win11 setups windows wipes a panel to white and asks for a repaint (expose / resize / DWM reset),
// holding that repaint's copy shows the white until the next frame. a window that hasnt been asked to repaint
// in the last 100ms = one of those, its copy goes out right away. steady per frame repaints still get held
// (skipping all of them was the old fix, cost ~10fps). a held copy whose surface got remade gets repainted, not dropped

namespace {

using fnRegionCopy = void*(__thiscall*)(void* self, const void* other);
using fnRegionDtor = void(__thiscall*)(void* self);
using fnRegionAdd  = void*(__thiscall*)(void* self, const void* other);
using fnGuard      = void(__cdecl*)(void** ptr);
using fnWidgetGet  = void*(__thiscall*)(const void* widget);
fnRegionCopy QRegion_copy = nullptr;
fnRegionDtor QRegion_dtor = nullptr;
fnRegionAdd  QRegion_add  = nullptr;
fnGuard      QMetaObject_addGuard = nullptr, QMetaObject_removeGuard = nullptr;
fnWidgetGet  QWidget_window = nullptr, QWidget_windowSurface = nullptr;

SafetyHookInline g_flushHook, g_devicePresentHook, g_swapChainPresentHook, g_getDCHook, g_releaseDCHook;
SafetyHookInline g_beginPaintHook, g_endPaintHook;

using fnWidgetUpdate = void(__thiscall*)(void* widget);
fnWidgetUpdate QWidget_update = nullptr;

using fnWinId = HWND(__thiscall*)(const void* widget);
fnWinId QWidget_winId = nullptr;

struct KeptDC
{
    HWND wnd;
    HDC  dc;
};
KeptDC g_keptDCs[32];
int    g_keptCount = 0;
bool   g_inFlush   = false;

void ReleaseKeptDCs()
{
    for (int i = 0; i < g_keptCount; ++i)
        if (WindowFromDC(g_keptDCs[i].dc) == g_keptDCs[i].wnd)
            ReleaseDC(g_keptDCs[i].wnd, g_keptDCs[i].dc);
    g_keptCount = 0;
}

// getDC/releaseDC are QPaintDevice virtuals, so "this" is the QPaintDevice part of the widget (widget + 8)
HDC __fastcall hkGetDC(const void* paintDevice, void* /*edx*/)
{
    if (!g_inFlush || !Opt::keepWindowDC)
        return g_getDCHook.thiscall<HDC>(paintDevice);
    const HWND wnd = QWidget_winId(static_cast<const char*>(paintDevice) - 8);
    for (int i = 0; i < g_keptCount; ++i)
    {
        if (g_keptDCs[i].wnd != wnd)
            continue;
        if (WindowFromDC(g_keptDCs[i].dc) == wnd)
            return g_keptDCs[i].dc;
        g_keptDCs[i] = g_keptDCs[--g_keptCount]; // window got destroyed/recreated, windows already took the DC back
        break;
    }
    HDC dc = g_getDCHook.thiscall<HDC>(paintDevice);
    if (dc && g_keptCount < 32 && WindowFromDC(dc) == wnd)
        g_keptDCs[g_keptCount++] = {wnd, dc};
    return dc;
}

void __fastcall hkReleaseDC(const void* paintDevice, void* /*edx*/, HDC dc)
{
    if (g_inFlush)
        for (int i = 0; i < g_keptCount; ++i)
            if (g_keptDCs[i].dc == dc)
                return; // kept for the next flush
    g_releaseDCHook.thiscall<void>(paintDevice, dc);
}

struct PendingFlush
{
    void*         surface;
    void*         widget; // guarded, Qt nulls it if the widget gets destroyed
    unsigned char region[16];
    int           offset[2];
    double        since;
};
std::vector<PendingFlush*> g_pending;
bool          g_runningPending = false;
int           g_urgentPaint    = 0; // inside a rare (expose / resize) WM_PAINT on the main thread
DWORD         g_mainThread   = 0;
double        g_lastPresent  = -1.0;
double        g_lastUiFlush  = -1.0;
HWND          g_deferTimerWnd = nullptr;
bool          g_deferTimerArmed = false;
LARGE_INTEGER g_freq = {};

double Now()
{
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return double(t.QuadPart) / double(g_freq.QuadPart);
}

void Flush(void* surface, void* widget, const void* region, const void* offset)
{
    if (!Opt::keepWindowDC && g_keptCount)
        ReleaseKeptDCs(); // option got turned off
    g_inFlush = true;
    g_flushHook.thiscall<void>(surface, widget, region, offset);
    g_inFlush = false;
}

void RunPending()
{
    if (g_pending.empty() || g_runningPending)
        return;
    g_runningPending = true;
    g_lastUiFlush    = Now();
    std::vector<PendingFlush*> list;
    list.swap(g_pending);
    for (PendingFlush* p : list)
    {
        void* surface = p->widget ? QWidget_windowSurface(p->widget) : nullptr;
        if (!surface && p->widget)
            surface = QWidget_windowSurface(QWidget_window(p->widget));
        if (p->widget && surface == p->surface)
            Flush(p->surface, p->widget, p->region, p->offset);
        else if (Opt::flashGuard && p->widget && QWidget_update)
            QWidget_update(p->widget); // surface got remade, dropping the copy leaves white, have Qt paint it again
        QRegion_dtor(p->region);
        QMetaObject_removeGuard(&p->widget);
        delete p;
    }
    g_runningPending = false;
}

// playing back with the cap on = how long held flushes wait, 0 = no cap
double CapInterval()
{
    if (!Opt::uiPlaybackCap || Opt::uiPlaybackCapHz <= 0 || !SfmPlaying())
        return 0.0;
    return 1.0 / Opt::uiPlaybackCapHz;
}

LRESULT CALLBACK DeferTimerProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    if (msg == WM_TIMER)
    {
        const double cap = CapInterval();
        if (g_pending.empty())
        {
            KillTimer(hwnd, 1);
            g_deferTimerArmed = false;
        }
        else if (Now() - g_pending.front()->since > (cap > 0.020 ? cap : 0.020))
            RunPending();
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void ArmDeferTimer()
{
    if (!g_deferTimerWnd)
    {
        WNDCLASSW wc     = {};
        wc.lpfnWndProc   = DeferTimerProc;
        wc.hInstance     = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"optifilm_deferFlush";
        RegisterClassW(&wc);
        g_deferTimerWnd = CreateWindowExW(0, wc.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr,
                                          wc.hInstance, nullptr);
    }
    // its a repeating 10ms timer, setting it again every flush was just extra window manager calls
    if (g_deferTimerWnd && !g_deferTimerArmed)
        g_deferTimerArmed = SetTimer(g_deferTimerWnd, 1, 10, nullptr) != 0;
}

bool DeferFlush(void* surface, void* widget, const void* region, const void* offset)
{
    if (!Opt::deferScreenFlush || g_runningPending || (g_urgentPaint & 0xFFFF) || !widget || !region || !offset ||
        GetCurrentThreadId() != g_mainThread || Now() - g_lastPresent > 0.1)
        return false;
    ArmDeferTimer();
    if (!g_deferTimerWnd)
        return false; // no timer, dont defer
    // same widget already waiting, add this region to it
    for (PendingFlush* w : g_pending)
    {
        if (w->widget == widget && w->surface == surface && std::memcmp(w->offset, offset, sizeof(w->offset)) == 0)
        {
            QRegion_add(w->region, region);
            return true;
        }
    }
    PendingFlush* p = new PendingFlush{surface, widget, {}, {}, Now()};
    QMetaObject_addGuard(&p->widget);
    QRegion_copy(p->region, region);
    std::memcpy(p->offset, offset, sizeof(p->offset));
    g_pending.push_back(p);
    return true;
}

void __fastcall hkFlush(void* surface, void* /*edx*/, void* widget, const void* region, const void* offset)
{
    if (!DeferFlush(surface, widget, region, offset))
        Flush(surface, widget, region, offset);
}

// per window: when windows last asked it to repaint
struct PaintSeen
{
    HWND   wnd;
    double last;
};
PaintSeen g_paintSeen[64];
int       g_paintSeenCount = 0;

// low 16 bits = rare paints in progress, high bits = steady ones, so EndPaint can undo the right one
HDC __stdcall hkBeginPaint(HWND wnd, PAINTSTRUCT* ps)
{
    if (GetCurrentThreadId() == g_mainThread)
    {
        const double now = Now();
        int i = 0;
        while (i < g_paintSeenCount && g_paintSeen[i].wnd != wnd)
            ++i;
        const bool rare = i == g_paintSeenCount || now - g_paintSeen[i].last > 0.1;
        if (i == g_paintSeenCount)
        {
            if (g_paintSeenCount < 64)
                ++g_paintSeenCount;
            else
                i = int((reinterpret_cast<uintptr_t>(wnd) >> 4) % 64); // full, reuse a slot
        }
        g_paintSeen[i] = {wnd, now};
        if (rare)
        {
            RunPending(); // anything already held goes out now, not after this repaint
            g_urgentPaint += 1;
        }
        else
            g_urgentPaint += 0x10000;
    }
    return g_beginPaintHook.stdcall<HDC>(wnd, ps);
}

BOOL __stdcall hkEndPaint(HWND wnd, const PAINTSTRUCT* ps)
{
    const BOOL r = g_endPaintHook.stdcall<BOOL>(wnd, ps);
    if (GetCurrentThreadId() == g_mainThread)
    {
        // paints barely ever nest, undo whichever kind is open
        if (g_urgentPaint & 0xFFFF)
            g_urgentPaint -= 1;
        else if (g_urgentPaint)
            g_urgentPaint -= 0x10000;
    }
    return r;
}

// run held flushes before each Present
void BeforePresent()
{
    if (GetCurrentThreadId() != g_mainThread)
        return;
    const double cap = CapInterval();
    if (cap <= 0.0 || Now() - g_lastUiFlush >= cap)
        RunPending();
    g_lastPresent = Now();
}

HWND g_deviceWnd = nullptr; // swap chain 0's window, where a Present without a window override goes

HWND ChainWindow(IDirect3DSwapChain9* chain)
{
    D3DPRESENT_PARAMETERS pp = {};
    return chain && SUCCEEDED(chain->GetPresentParameters(&pp)) ? pp.hDeviceWindow : nullptr;
}

// drops the presents nobody can see
bool SkipPresent(HWND target)
{
    //static HWND seen[8] = {};
    //static int  seenCount = 0;
    if (!target)
        return false;
    const bool visible = IsWindowVisible(target) != FALSE;
    //bool       known   = false;
    //for (int i = 0; i < seenCount; ++i)
    //    known |= seen[i] == target;
    //if (!known && seenCount < 8)
    //{
    //    seen[seenCount++] = target;
    //    char cls[128]     = "?";
    //    GetClassNameA(target, cls, sizeof(cls));
    //    RECT rc = {};
    //    GetClientRect(target, &rc);
    //    LOG("presents go to window %p (%s) %s %dx%d\n", target, cls, visible ? "visible" : "hidden",
    //        int(rc.right - rc.left), int(rc.bottom - rc.top));
    //}
    return Opt::skipHiddenPresent && !visible;
}

HRESULT __stdcall hkDevicePresent(void* device, const RECT* src, const RECT* dst, HWND wnd, const void* dirty)
{
    BeforePresent();
    if (SkipPresent(wnd ? wnd : g_deviceWnd))
        return D3D_OK;
    return g_devicePresentHook.stdcall<HRESULT>(device, src, dst, wnd, dirty);
}

HRESULT __stdcall hkSwapChainPresent(void* chain, const RECT* src, const RECT* dst, HWND wnd, const void* dirty,
                                     DWORD flags)
{
    BeforePresent();
    if (SkipPresent(wnd ? wnd : ChainWindow(static_cast<IDirect3DSwapChain9*>(chain))))
        return D3D_OK;
    return g_swapChainPresentHook.stdcall<HRESULT>(chain, src, dst, wnd, dirty, flags);
}

// hook D3D9 Present (device + swap chain) on SFM's own device
// nothing gets deferred until a Present comes through, so its fine if this runs a bit later
void HookPresent(IDirect3DDevice9* dev)
{
    void* devicePresent = (*reinterpret_cast<void***>(dev))[17];
    void* chainPresent  = nullptr;
    IDirect3DSwapChain9* chain = nullptr;
    if (SUCCEEDED(dev->GetSwapChain(0, &chain)))
    {
        chainPresent = (*reinterpret_cast<void***>(chain))[3];
        g_deviceWnd  = ChainWindow(chain);
        chain->Release();
    }
    if (!g_deviceWnd)
    {
        D3DDEVICE_CREATION_PARAMETERS cp = {};
        if (SUCCEEDED(dev->GetCreationParameters(&cp)))
            g_deviceWnd = cp.hFocusWindow;
    }
    g_devicePresentHook = safetyhook::create_inline(devicePresent, reinterpret_cast<void*>(&hkDevicePresent));
    if (chainPresent)
        g_swapChainPresentHook = safetyhook::create_inline(chainPresent, reinterpret_cast<void*>(&hkSwapChainPresent));
    // the device usually shows up after boot's refresh, match the options here
    if (!Opt::deferScreenFlush && !Opt::skipHiddenPresent)
    {
        Switch(g_devicePresentHook, false);
        Switch(g_swapChainPresentHook, false);
    }
    LOG("screen flush deferral: Present hook %s\n", g_devicePresentHook ? "installed" : "failed");
}

} // namespace

bool InstallScreenFlushDeferral()
{
    g_mainThread = GetCurrentThreadId();
    QueryPerformanceFrequency(&g_freq);
    HMODULE qtGui  = GetModuleHandleA("QtGui4.dll");
    HMODULE qtCore = GetModuleHandleA("QtCore4.dll");
    if (!qtGui || !qtCore)
        return false;
    QRegion_copy          = reinterpret_cast<fnRegionCopy>(GetProcAddress(qtGui, "??0QRegion@@QAE@ABV0@@Z"));
    QRegion_dtor          = reinterpret_cast<fnRegionDtor>(GetProcAddress(qtGui, "??1QRegion@@QAE@XZ"));
    QRegion_add           = reinterpret_cast<fnRegionAdd>(GetProcAddress(qtGui, "??YQRegion@@QAEAAV0@ABV0@@Z"));
    QWidget_window        = reinterpret_cast<fnWidgetGet>(GetProcAddress(qtGui, "?window@QWidget@@QBEPAV1@XZ"));
    QWidget_windowSurface = reinterpret_cast<fnWidgetGet>(
        GetProcAddress(qtGui, "?windowSurface@QWidget@@QBEPAVQWindowSurface@@XZ"));
    QMetaObject_addGuard =
        reinterpret_cast<fnGuard>(GetProcAddress(qtCore, "?addGuard@QMetaObject@@SAXPAPAVQObject@@@Z"));
    QMetaObject_removeGuard =
        reinterpret_cast<fnGuard>(GetProcAddress(qtCore, "?removeGuard@QMetaObject@@SAXPAPAVQObject@@@Z"));
    void* flush = GetProcAddress(qtGui, "?flush@QRasterWindowSurface@@UAEXPAVQWidget@@ABVQRegion@@ABVQPoint@@@Z");
    if (!QRegion_copy || !QRegion_dtor || !QRegion_add || !QWidget_window || !QWidget_windowSurface || !QMetaObject_addGuard ||
        !QMetaObject_removeGuard || !flush)
    {
        LOG("screen flush deferral: Qt exports not found, not installed\n");
        return false;
    }
    g_flushHook = safetyhook::create_inline(flush, reinterpret_cast<void*>(&hkFlush));
    if (!g_flushHook)
    {
        LOG("screen flush deferral: hooks failed, not installed\n");
        return false;
    }
    // Present hooks may get made later, empty ones are skipped
    // kept DCs, Qt's own getDC/releaseDC, only touched while one of our flushes runs
    QWidget_winId = reinterpret_cast<fnWinId>(GetProcAddress(qtGui, "?winId@QWidget@@QBEPAUHWND__@@XZ"));
    void* getDC     = GetProcAddress(qtGui, "?getDC@QWidget@@UBEPAUHDC__@@XZ");
    void* releaseDC = GetProcAddress(qtGui, "?releaseDC@QWidget@@UBEXPAUHDC__@@@Z");
    if (QWidget_winId && getDC && releaseDC)
    {
        g_getDCHook     = safetyhook::create_inline(getDC, reinterpret_cast<void*>(&hkGetDC));
        g_releaseDCHook = safetyhook::create_inline(releaseDC, reinterpret_cast<void*>(&hkReleaseDC));
    }
    // flashGuard: windows' repaint requests (BeginPaint/EndPaint), need both or the count never comes back down
    QWidget_update = reinterpret_cast<fnWidgetUpdate>(GetProcAddress(qtGui, "?update@QWidget@@QAEXXZ"));
    if (HMODULE user32 = GetModuleHandleA("user32.dll"))
    {
        g_beginPaintHook = safetyhook::create_inline(GetProcAddress(user32, "BeginPaint"), reinterpret_cast<void*>(&hkBeginPaint));
        g_endPaintHook   = safetyhook::create_inline(GetProcAddress(user32, "EndPaint"), reinterpret_cast<void*>(&hkEndPaint));
        if (!g_beginPaintHook || !g_endPaintHook)
        {
            g_beginPaintHook = {};
            g_endPaintHook   = {};
        }
    }
    atexit([] {
        ForgetIfTargetUnloaded(g_beginPaintHook);
        ForgetIfTargetUnloaded(g_endPaintHook);
        ForgetIfTargetUnloaded(g_getDCHook);
        ForgetIfTargetUnloaded(g_releaseDCHook);
        ForgetIfTargetUnloaded(g_flushHook);
        ForgetIfTargetUnloaded(g_devicePresentHook);
        ForgetIfTargetUnloaded(g_swapChainPresentHook);
    });
    WhenSfmDeviceReady(&HookPresent);
    LOG("screen flush deferral installed (now %s)\n", Opt::deferScreenFlush ? "ON" : "OFF");
    return true;
}

// flush hook: deferScreenFlush or keepWindowDC, Present: deferScreenFlush (+ uiPlaybackCap) or skipHiddenPresent,
// getDC/releaseDC: keepWindowDC. whatever's held goes out first, kept DCs go back to windows before their hooks come out
void RefreshScreenFlushHooks()
{
    if (!Opt::deferScreenFlush)
        RunPending();
    if (!Opt::keepWindowDC)
        ReleaseKeptDCs();
    Switch(g_getDCHook, Opt::keepWindowDC);
    Switch(g_releaseDCHook, Opt::keepWindowDC);
    Switch(g_flushHook, Opt::deferScreenFlush || Opt::keepWindowDC);
    // paint hooks only while they can matter, a paint open when they come out would leave the count set, so reset it
    const bool guard = Opt::deferScreenFlush && Opt::flashGuard;
    if (!guard)
        g_urgentPaint = 0;
    Switch(g_beginPaintHook, guard);
    Switch(g_endPaintHook, guard);
    const bool present = Opt::deferScreenFlush || Opt::skipHiddenPresent;
    Switch(g_devicePresentHook, present);
    Switch(g_swapChainPresentHook, present);
}
// -----------------------------------------------------------------------------
