#include <windows.h>
#include <cstdint>
#include <cstring>
#include <map>
#include "plugin.h"
#include "repaintFixes.h"
#include "safetyhook.hpp"
#include "hookLifetime.h"
#include "hookSwitch.h"
#include "liveOptions.h"
#include "playbackFps.h"

// ------------------ Handle the viewport editor repaint storm (opt12) ------------------
// every frame SFM refreshes the camera button then repaints the whole viewport editor (3D viewport included)
// it'll only repaint when the camera / work camera / button size actually changes, plus once a second just in case

extern uintptr_t ifm_base;

namespace {

constexpr uintptr_t kEditorUpdateCall = 0x1AFC2B;
constexpr uintptr_t kIsWorkCamera     = 0x1191F0; // __thiscall bool (void* cameraState)
constexpr uint32_t  kCameraState      = 0x30;     // editor+0x30
constexpr uint32_t  kCameraButton     = 0xBC;     // editor+0xBC: QAbstractButton*

using fnWidgetUpdate = void(__thiscall*)(void* widget);
using fnIsWork       = bool(__thiscall*)(void* state);
using fnGetCamera    = void*(__thiscall*)(void* holder);
fnWidgetUpdate QWidget_update = nullptr;

struct ButtonState
{
    bool   isWork  = false;
    void*  camera  = nullptr;
    int    width   = -1;
    DWORD  lastHit = 0;
};
std::map<void*, ButtonState> g_editors;
uint32_t g_skipped = 0, g_passed = 0;
CallPatch g_editorPatch;

void __fastcall EditorUpdate(char* editor)
{
    char* state = *reinterpret_cast<char**>(editor + kCameraState);
    char* btn   = *reinterpret_cast<char**>(editor + kCameraButton);
    if (!state || !btn || !Opt::editorRepaintFix)
    {
        QWidget_update(editor);
        return;
    }
    ButtonState now;
    now.isWork = reinterpret_cast<fnIsWork>(ifm_base + kIsWorkCamera)(state);
    if (!now.isWork)
    {
        void* holder = state + 24; // same getter SFM uses for the camera name
        now.camera   = (*reinterpret_cast<fnGetCamera**>(holder))[2](holder);
    }
    const int* geom = *reinterpret_cast<int**>(btn + 16); // QWidgetData: crect at +16 (x1,y1,x2,y2)
    now.width       = geom ? geom[6] - geom[4] : -1;

    ButtonState& last = g_editors[editor];
    const DWORD  tick = GetTickCount();
    if (now.isWork != last.isWork || now.camera != last.camera || now.width != last.width ||
        tick - last.lastHit >= 1000)
    {
        now.lastHit = tick;
        last        = now;
        ++g_passed;
        QWidget_update(editor);
        return;
    }
    ++g_skipped;
}

} // namespace

bool InstallViewportEditorRepaintFix()
{
    HMODULE qtGui = GetModuleHandleA("QtGui4.dll");
    QWidget_update = qtGui ? reinterpret_cast<fnWidgetUpdate>(GetProcAddress(qtGui, "?update@QWidget@@QAEXXZ")) : nullptr;
    if (!QWidget_update)
        return false;

    // make sure its exactly mov ecx, edi; call [QWidget::update]
    unsigned char* site = reinterpret_cast<unsigned char*>(ifm_base + kEditorUpdateCall);
    if (site[-2] != 0x8B || site[-1] != 0xCF || site[0] != 0xFF || site[1] != 0x15 ||
        **reinterpret_cast<void***>(site + 2) != reinterpret_cast<void*>(QWidget_update))
    {
        LOG("viewport editor repaint fix: ifm.dll doesn't match, not installed\n");
        return false;
    }
    g_editorPatch.Init(site, reinterpret_cast<void*>(&EditorUpdate)); // call EditorUpdate; nop, while the option is on
    LOG("viewport editor repaint fix installed\n");
    return true;
}
// -----------------------------------------------------------------------------

// ------------------ Handle duplicate viewport paints (opt13) ------------------
// on top of the repaint after each render, SFM spams update() on the viewport which paints + Presents the same frame again
// while renders are coming in we drop those, if renders stop the dropped update still gets sent

namespace {

SafetyHookInline g_vpUpdateHook, g_vpRepaintRectHook, g_vpRepaintRegionHook;

constexpr DWORD kRendersFlowingMs = 100; // repaint this recent = renders are coming in
constexpr UINT  kFallbackMs       = 50;

struct ViewportState
{
    DWORD lastRepaint = 0;
    bool  pending     = false; // dropped an update since the last repaint
};
std::map<void*, bool>          g_isViewport; // widget -> is a CQViewportArea
std::map<void*, ViewportState> g_viewports;
UINT_PTR                       g_fallbackTimer = 0;

bool IsViewport(void* widget)
{
    auto it = g_isViewport.find(widget);
    if (it != g_isViewport.end())
        return it->second;
    using fnMeta     = const void*(__thiscall*)(void*);
    const void* meta = (*reinterpret_cast<fnMeta**>(widget))[0](widget);
    const char* name = meta ? *reinterpret_cast<const char* const*>(static_cast<const char*>(meta) + 4) : nullptr;
    const bool  is   = name && std::strcmp(name, "CQViewportArea") == 0;
    g_isViewport[widget] = is;
    return is;
}

void CALLBACK FallbackTimer(HWND, UINT, UINT_PTR, DWORD)
{
    KillTimer(nullptr, g_fallbackTimer);
    g_fallbackTimer = 0;
    for (auto& [widget, vp] : g_viewports)
    {
        if (!vp.pending)
            continue;
        vp.pending     = false;
        vp.lastRepaint = 0; // renders stopped, let it through
        QWidget_update(widget);
    }
}

void __fastcall hkViewportUpdate(void* widget, void* /*edx*/, const void* rect)
{
    if (Opt::viewportPaintDedupe && widget && IsViewport(widget))
    {
        ViewportState& vp = g_viewports[widget];
        if (GetTickCount() - vp.lastRepaint < kRendersFlowingMs)
        {
            vp.pending = true;
            if (!g_fallbackTimer)
                g_fallbackTimer = SetTimer(nullptr, 0, kFallbackMs, &FallbackTimer);
            return;
        }
    }
    g_vpUpdateHook.thiscall<void>(widget, rect);
}

void NoteRepaint(void* widget)
{
    if (widget && IsViewport(widget))
    {
        ViewportState& vp = g_viewports[widget];
        vp.lastRepaint    = GetTickCount();
        vp.pending        = false;
    }
}

void __fastcall hkViewportRepaintRect(void* widget, void* /*edx*/, const void* rect)
{
    NoteRepaint(widget);
    g_vpRepaintRectHook.thiscall<void>(widget, rect);
}

void __fastcall hkViewportRepaintRegion(void* widget, void* /*edx*/, const void* region)
{
    NoteRepaint(widget);
    g_vpRepaintRegionHook.thiscall<void>(widget, region);
}

} // namespace

bool InstallViewportPaintDedupe()
{
    HMODULE qtGui = GetModuleHandleA("QtGui4.dll");
    if (!qtGui)
        return false;
    if (!QWidget_update)
        QWidget_update = reinterpret_cast<fnWidgetUpdate>(GetProcAddress(qtGui, "?update@QWidget@@QAEXXZ"));
    void* updateRect    = GetProcAddress(qtGui, "?update@QWidget@@QAEXABVQRect@@@Z");
    void* repaintRect   = GetProcAddress(qtGui, "?repaint@QWidget@@QAEXABVQRect@@@Z");
    void* repaintRegion = GetProcAddress(qtGui, "?repaint@QWidget@@QAEXABVQRegion@@@Z");
    if (!QWidget_update || !updateRect || !repaintRect || !repaintRegion)
    {
        LOG("viewport paint dedupe: Qt exports not found, not installed\n");
        return false;
    }
    // repaint hooks first so nothing gets dropped before repaints are tracked
    g_vpRepaintRectHook   = safetyhook::create_inline(repaintRect, reinterpret_cast<void*>(&hkViewportRepaintRect));
    g_vpRepaintRegionHook = safetyhook::create_inline(repaintRegion, reinterpret_cast<void*>(&hkViewportRepaintRegion));
    g_vpUpdateHook        = safetyhook::create_inline(updateRect, reinterpret_cast<void*>(&hkViewportUpdate));
    if (!g_vpRepaintRectHook || !g_vpRepaintRegionHook || !g_vpUpdateHook)
    {
        g_vpUpdateHook = {};
        LOG("viewport paint dedupe: hooking Qt failed, not installed\n");
        return false;
    }
    atexit([] {
        ForgetIfTargetUnloaded(g_vpUpdateHook);
        ForgetIfTargetUnloaded(g_vpRepaintRectHook);
        ForgetIfTargetUnloaded(g_vpRepaintRegionHook);
    });
    LOG("viewport paint dedupe installed\n");
    return true;
}
// -----------------------------------------------------------------------------

// ------------------ Handle the Element Viewer redrawing every frame (elementViewerCap) ------------------
// the Element Viewer (attribute tree) repaints every frame during playback, and each visible row fills a hidden
// label / line edit with the value and renders it (CQPropertyEditorDelegate paint), ~30% of a frame with animated rows
// so right after it paints during playback we turn updates off on its viewport, a timer turns them back on
// elementViewerCapHz times a second, which repaints it once (same trick as timelineFPSBoost on the timestrips)

namespace {

constexpr uintptr_t kTreePaintEvent = 0x12FB90; // CQPropertyEditorTreeView::paintEvent, __thiscall (view, QPaintEvent*)

using fnViewport   = void*(__thiscall*)(const void* scrollArea);
using fnSetUpdates = void(__thiscall*)(void* widget, bool enable);
using fnGuard      = void(__cdecl*)(void** ptr);
fnViewport   QAbstractScrollArea_viewport = nullptr;
fnSetUpdates QWidget_setUpdatesEnabled    = nullptr;
fnGuard      addGuard = nullptr, removeGuard = nullptr;

SafetyHookInline g_treePaintHook;
void*            g_heldViewports[8] = {}; // guarded, Qt nulls them if the widget dies
UINT_PTR         g_capTimer         = 0;

void CALLBACK CapTimer(HWND, UINT, UINT_PTR, DWORD)
{
    KillTimer(nullptr, g_capTimer);
    g_capTimer = 0;
    for (void*& vp : g_heldViewports)
    {
        if (!vp)
            continue;
        void* w = vp;
        removeGuard(&vp);
        vp = nullptr;
        QWidget_setUpdatesEnabled(w, true); // also repaints it, the paint hook holds it again if still playing
    }
}

void __fastcall hkTreePaintEvent(void* view, void* /*edx*/, void* event)
{
    g_treePaintHook.thiscall<void>(view, event);
    if (!Opt::elementViewerCap || !SfmPlaying())
        return;
    void* vp = QAbstractScrollArea_viewport(view);
    if (!vp)
        return;
    void** slot = nullptr;
    for (void*& held : g_heldViewports)
    {
        if (held == vp)
            return; // already held
        if (!held && !slot)
            slot = &held;
    }
    if (!slot)
        return;
    if (!g_capTimer)
        g_capTimer = SetTimer(nullptr, 0, 1000 / (Opt::elementViewerCapHz > 0 ? Opt::elementViewerCapHz : 10), &CapTimer);
    if (!g_capTimer)
        return; // no timer = never hold, it would stay frozen
    *slot = vp;
    addGuard(slot);
    QWidget_setUpdatesEnabled(vp, false);
}

} // namespace

bool InstallElementViewerCap()
{
    HMODULE qtGui  = GetModuleHandleA("QtGui4.dll");
    HMODULE qtCore = GetModuleHandleA("QtCore4.dll");
    if (!qtGui || !qtCore)
        return false;
    QAbstractScrollArea_viewport =
        reinterpret_cast<fnViewport>(GetProcAddress(qtGui, "?viewport@QAbstractScrollArea@@QBEPAVQWidget@@XZ"));
    QWidget_setUpdatesEnabled = reinterpret_cast<fnSetUpdates>(GetProcAddress(qtGui, "?setUpdatesEnabled@QWidget@@QAEX_N@Z"));
    addGuard    = reinterpret_cast<fnGuard>(GetProcAddress(qtCore, "?addGuard@QMetaObject@@SAXPAPAVQObject@@@Z"));
    removeGuard = reinterpret_cast<fnGuard>(GetProcAddress(qtCore, "?removeGuard@QMetaObject@@SAXPAPAVQObject@@@Z"));
    // push ebp; mov ebp,esp; sub esp,58h
    static const unsigned char kPrologue[] = {0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x58};
    if (!QAbstractScrollArea_viewport || !QWidget_setUpdatesEnabled || !addGuard || !removeGuard ||
        std::memcmp(reinterpret_cast<void*>(ifm_base + kTreePaintEvent), kPrologue, sizeof(kPrologue)) != 0)
    {
        LOG("element viewer redraw cap: ifm.dll / Qt doesn't match, not installed\n");
        return false;
    }
    g_treePaintHook = safetyhook::create_inline(reinterpret_cast<void*>(ifm_base + kTreePaintEvent),
                                                reinterpret_cast<void*>(&hkTreePaintEvent));
    if (!g_treePaintHook)
        return false;
    atexit([] { ForgetIfTargetUnloaded(g_treePaintHook); });
    LOG("element viewer redraw cap installed\n");
    return true;
}
// -----------------------------------------------------------------------------

// held viewports / dropped updates still go out on their timers after a hook is off
void RefreshRepaintFixHooks()
{
    g_editorPatch.Set(Opt::editorRepaintFix);
    if (Opt::viewportPaintDedupe && !g_vpUpdateHook.enabled())
        g_isViewport.clear(); // widgets died while it was off, their addresses get reused
    Switch(g_vpRepaintRectHook, Opt::viewportPaintDedupe);
    Switch(g_vpRepaintRegionHook, Opt::viewportPaintDedupe);
    Switch(g_vpUpdateHook, Opt::viewportPaintDedupe);
    Switch(g_treePaintHook, Opt::elementViewerCap);
}
