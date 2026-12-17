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

// ------------------ Handle the viewport editor repaint storm (editorRepaintFix) ------------------
// every frame SFM refreshes the camera button then repaints the whole viewport editor (3D viewport included)
// it'll only repaint when the camera / work camera / button size actually changes, plus once a second just in case

extern uintptr_t ifm_base;

constexpr uintptr_t kEditorUpdateCall = 0x1AFC2B;
constexpr uintptr_t kIsWorkCamera = 0x1191F0; // __thiscall bool (void* cameraState)
constexpr uint32_t kCameraState = 0x30; // editor+0x30
constexpr uint32_t kCameraButton = 0xBC; // editor+0xBC: QAbstractButton*

using fnWidgetUpdate = void(__thiscall*)(void* widget);
using fnIsWork = bool(__thiscall*)(void* state);
using fnGetCamera = void*(__thiscall*)(void* holder);
static fnWidgetUpdate QWidget_update = nullptr;

struct ButtonState
{
    bool isWork = false;
    void* camera = nullptr;
    int width = -1;
    DWORD lastHit = 0;
};
static std::map<void*, ButtonState> g_editors;
static CallPatch g_editorPatch;

static void __fastcall EditorUpdate(char* editor)
{
    char* state = *reinterpret_cast<char**>(editor + kCameraState);
    char* btn = *reinterpret_cast<char**>(editor + kCameraButton);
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
        now.camera = (*reinterpret_cast<fnGetCamera**>(holder))[2](holder);
    }
    const int* geom = *reinterpret_cast<int**>(btn + 16); // QWidgetData: crect at +16 (x1,y1,x2,y2)
    now.width = geom ? geom[6] - geom[4] : -1;

    ButtonState& last = g_editors[editor];
    const DWORD tick = GetTickCount();
    if (now.isWork != last.isWork || now.camera != last.camera || now.width != last.width ||
        tick - last.lastHit >= 1000)
    {
        now.lastHit = tick;
        last = now;
        QWidget_update(editor);
    }
}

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

// ------------------ Handle duplicate viewport paints (viewportPaintDedupe) ------------------
// on top of the repaint after each render, SFM spams update() on the viewport which paints + Presents the same frame again
// while renders are coming in we drop those, if renders stop the dropped update still gets sent

static SafetyHookInline g_vpUpdateHook, g_vpRepaintRectHook, g_vpRepaintRegionHook;

constexpr DWORD kRendersFlowingMs = 100; // repaint this recent = renders are coming in
constexpr UINT kFallbackMs = 50;

constexpr int kMaxViewports = 16;

struct ViewportState
{
    void* widget = nullptr; // guarded, Qt nulls it if the widget dies (the fallback timer can come after it's gone)
    DWORD lastRepaint = 0;
    bool pending = false; // dropped an update since the last repaint
};
static ViewportState g_viewports[kMaxViewports];
static const void* g_viewportMeta = nullptr; // CQViewportArea's meta object, one per class
static void(__cdecl* g_guardViewport)(void** ptr) = nullptr; // QMetaObject::addGuard
static UINT_PTR g_fallbackTimer = 0;

// the widget's slot, nullptr = not a CQViewportArea (or more viewports than slots, those just dont get deduped)
static ViewportState* Viewport(void* widget)
{
    ViewportState* free = nullptr;
    for (ViewportState& vp : g_viewports)
    {
        if (vp.widget == widget)
            return &vp;
        if (!vp.widget && !free)
            free = &vp;
    }
    using fnMeta = const void*(__thiscall*)(void*);
    const void* meta = (*reinterpret_cast<fnMeta**>(widget))[0](widget);
    if (!meta || (g_viewportMeta && meta != g_viewportMeta))
        return nullptr;
    if (!g_viewportMeta)
    {
        const char* name = *reinterpret_cast<const char* const*>(static_cast<const char*>(meta) + 4);
        if (!name || std::strcmp(name, "CQViewportArea") != 0)
            return nullptr;
        g_viewportMeta = meta;
    }
    if (!free)
        return nullptr;
    *free = {};
    free->widget = widget;
    g_guardViewport(&free->widget);
    return free;
}

static void CALLBACK FallbackTimer(HWND, UINT, UINT_PTR, DWORD)
{
    KillTimer(nullptr, g_fallbackTimer);
    g_fallbackTimer = 0;
    const DWORD now = GetTickCount();
    bool waiting = false;
    for (ViewportState& vp : g_viewports)
    {
        if (!vp.widget || !vp.pending)
            continue;
        // renders still coming in, the next one paints it anyway
        if (now - vp.lastRepaint < kRendersFlowingMs)
        {
            waiting = true;
            continue;
        }
        vp.pending = false;
        vp.lastRepaint = 0; // renders stopped, let it through
        QWidget_update(vp.widget);
    }
    if (waiting)
        g_fallbackTimer = SetTimer(nullptr, 0, kFallbackMs, &FallbackTimer);
}

static void __fastcall hkViewportUpdate(void* widget, void* /*edx*/, const void* rect)
{
    ViewportState* vp = Opt::viewportPaintDedupe && widget ? Viewport(widget) : nullptr;
    if (vp)
    {
        if (GetTickCount() - vp->lastRepaint < kRendersFlowingMs)
        {
            vp->pending = true;
            if (!g_fallbackTimer)
                g_fallbackTimer = SetTimer(nullptr, 0, kFallbackMs, &FallbackTimer);
            return;
        }
    }
    g_vpUpdateHook.thiscall<void>(widget, rect);
}

static void NoteRepaint(void* widget)
{
    if (ViewportState* vp = widget ? Viewport(widget) : nullptr)
    {
        vp->lastRepaint = GetTickCount();
        vp->pending = false;
    }
}

static void __fastcall hkViewportRepaintRect(void* widget, void* /*edx*/, const void* rect)
{
    NoteRepaint(widget);
    g_vpRepaintRectHook.thiscall<void>(widget, rect);
}

static void __fastcall hkViewportRepaintRegion(void* widget, void* /*edx*/, const void* region)
{
    NoteRepaint(widget);
    g_vpRepaintRegionHook.thiscall<void>(widget, region);
}

bool InstallViewportPaintDedupe()
{
    HMODULE qtGui = GetModuleHandleA("QtGui4.dll");
    if (!qtGui)
        return false;
    if (!QWidget_update)
        QWidget_update = reinterpret_cast<fnWidgetUpdate>(GetProcAddress(qtGui, "?update@QWidget@@QAEXXZ"));
    void* updateRect = GetProcAddress(qtGui, "?update@QWidget@@QAEXABVQRect@@@Z");
    void* repaintRect = GetProcAddress(qtGui, "?repaint@QWidget@@QAEXABVQRect@@@Z");
    void* repaintRegion = GetProcAddress(qtGui, "?repaint@QWidget@@QAEXABVQRegion@@@Z");
    HMODULE qtCoreDll = GetModuleHandleA("QtCore4.dll");
    g_guardViewport = qtCoreDll ? reinterpret_cast<void(__cdecl*)(void**)>(
                                      GetProcAddress(qtCoreDll, "?addGuard@QMetaObject@@SAXPAPAVQObject@@@Z"))
                                : nullptr;
    if (!QWidget_update || !updateRect || !repaintRect || !repaintRegion || !g_guardViewport)
    {
        LOG("viewport paint dedupe: Qt exports not found, not installed\n");
        return false;
    }
    // repaint hooks first so nothing gets dropped before repaints are tracked
    g_vpRepaintRectHook = safetyhook::create_inline(repaintRect, reinterpret_cast<void*>(&hkViewportRepaintRect));
    g_vpRepaintRegionHook = safetyhook::create_inline(repaintRegion, reinterpret_cast<void*>(&hkViewportRepaintRegion));
    g_vpUpdateHook = safetyhook::create_inline(updateRect, reinterpret_cast<void*>(&hkViewportUpdate));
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
// so right after it paints during playback its viewport gets held: paints skip SFM's drawing until a timer lets one
// through elementViewerCapHz times a second
// held = WA_OpaquePaintEvent on the viewport, so Qt doesnt clear it before the (skipped) paint and the last frame
// stays on screen (turning its updates off instead makes Qt paint the empty background there whenever something
// else redraws over it = flashes)

constexpr uintptr_t kTreePaintEvent = 0x12FB90; // CQPropertyEditorTreeView::paintEvent, __thiscall (view, QPaintEvent*)
constexpr int kOpaquePaint = 4; // Qt::WA_OpaquePaintEvent
constexpr int kMaxHeld = 8;

using fnViewport = void*(__thiscall*)(const void* scrollArea);
using fnSetAttribute = void(__thiscall*)(void* widget, int attribute, bool on);
using fnGuard = void(__cdecl*)(void** ptr);
static fnViewport QAbstractScrollArea_viewport = nullptr;
static fnSetAttribute QWidget_setAttribute = nullptr;
static fnGuard addGuard = nullptr, removeGuard = nullptr;

static SafetyHookInline g_treePaintHook;
struct Held
{
    void* viewport = nullptr; // guarded, Qt nulls it if the widget dies
    bool wasOpaque = false;
};
static Held g_held[kMaxHeld];
static UINT_PTR g_capTimer = 0;

static bool HasAttribute(void* widget, int attribute)
{
    const int* data = *reinterpret_cast<int**>(static_cast<char*>(widget) + 16); // QWidgetData, +4 = widget_attributes
    return data && (data[1] & (1 << attribute));
}

static Held* FindHeld(void* vp)
{
    for (Held& h : g_held)
        if (h.viewport && h.viewport == vp)
            return &h;
    return nullptr;
}

// back to normal + one full repaint with the current values
static void Release(Held& h)
{
    void* w = h.viewport;
    removeGuard(&h.viewport);
    h.viewport = nullptr;
    if (!w)
        return;
    if (!h.wasOpaque)
        QWidget_setAttribute(w, kOpaquePaint, false);
    QWidget_update(w);
}

static void ReleaseAll()
{
    for (Held& h : g_held)
        if (h.viewport)
            Release(h);
}

static void CALLBACK CapTimer(HWND, UINT, UINT_PTR, DWORD)
{
    KillTimer(nullptr, g_capTimer);
    g_capTimer = 0;
    ReleaseAll();
}

static void __fastcall hkTreePaintEvent(void* view, void* /*edx*/, void* event)
{
    void* vp = QAbstractScrollArea_viewport(view);
    if (vp && FindHeld(vp))
        return; // held: Qt didnt clear it, the last painted frame stays
    g_treePaintHook.thiscall<void>(view, event);
    if (!vp || !Opt::elementViewerCap || !SfmPlaying())
        return;
    Held* slot = nullptr;
    for (Held& h : g_held)
        if (!h.viewport)
        {
            slot = &h;
            break;
        }
    if (!slot)
        return;
    if (!g_capTimer)
        g_capTimer = SetTimer(nullptr, 0, 1000 / (Opt::elementViewerCapHz > 0 ? Opt::elementViewerCapHz : 30), &CapTimer);
    if (!g_capTimer)
        return; // no timer = never hold, it would stay frozen
    slot->viewport = vp;
    slot->wasOpaque = HasAttribute(vp, kOpaquePaint);
    addGuard(&slot->viewport);
    QWidget_setAttribute(vp, kOpaquePaint, true);
}

bool InstallElementViewerCap()
{
    HMODULE qtGui = GetModuleHandleA("QtGui4.dll");
    HMODULE qtCore = GetModuleHandleA("QtCore4.dll");
    if (!qtGui || !qtCore)
        return false;
    if (!QWidget_update)
        QWidget_update = reinterpret_cast<fnWidgetUpdate>(GetProcAddress(qtGui, "?update@QWidget@@QAEXXZ"));
    QAbstractScrollArea_viewport =
        reinterpret_cast<fnViewport>(GetProcAddress(qtGui, "?viewport@QAbstractScrollArea@@QBEPAVQWidget@@XZ"));
    QWidget_setAttribute =
        reinterpret_cast<fnSetAttribute>(GetProcAddress(qtGui, "?setAttribute@QWidget@@QAEXW4WidgetAttribute@Qt@@_N@Z"));
    addGuard = reinterpret_cast<fnGuard>(GetProcAddress(qtCore, "?addGuard@QMetaObject@@SAXPAPAVQObject@@@Z"));
    removeGuard = reinterpret_cast<fnGuard>(GetProcAddress(qtCore, "?removeGuard@QMetaObject@@SAXPAPAVQObject@@@Z"));
    // push ebp; mov ebp,esp; sub esp,58h
    static const unsigned char kPrologue[] = {0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x58};
    if (!QWidget_update || !QAbstractScrollArea_viewport || !QWidget_setAttribute || !addGuard || !removeGuard ||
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

// ------------------ Handle the animation set editor sliders redrawing all the time (controlSliderCap) ------------------
// every control slider asks for a repaint whenever its value changes, with a lot of controls showing that's 1000+
// update() calls a second during playback: the control tree under them repaints and the whole panel gets copied to
// the screen ~30 times a second (3-4ms of a frame, and those big copies are where the frame stalls land)
// during playback the sliders that asked just get remembered, a timer sends their updates controlSliderCapHz times
// a second. paused / scrubbing = SFM's own update right away

constexpr uintptr_t kSliderValueChanged = 0x080080; // slider's IDmAttributeChangedListener, __thiscall (listener, x): update()
constexpr uint32_t kSliderListenerOffset = 0x2C; // the listener sits at slider+0x2C
constexpr int kMaxWaiting = 1024;

static SafetyHookInline g_sliderChangedHook;
static void* g_waiting[kMaxWaiting]; // guarded, Qt nulls a slot if the slider dies
static int g_waitingCount = 0;
static UINT_PTR g_sliderTimer = 0;

static void FlushSliders()
{
    for (int i = 0; i < g_waitingCount; i++)
    {
        void* w = g_waiting[i];
        removeGuard(&g_waiting[i]);
        g_waiting[i] = nullptr;
        if (w)
            QWidget_update(w);
    }
    g_waitingCount = 0;
}

static void CALLBACK SliderTimer(HWND, UINT, UINT_PTR, DWORD)
{
    KillTimer(nullptr, g_sliderTimer);
    g_sliderTimer = 0;
    FlushSliders();
}

static void __fastcall hkSliderValueChanged(char* listener, void* /*edx*/, int x)
{
    if (!Opt::controlSliderCap || !SfmPlaying())
    {
        g_sliderChangedHook.thiscall<void>(listener, x);
        return;
    }
    void* slider = listener - kSliderListenerOffset;
    for (int i = 0; i < g_waitingCount; i++)
        if (g_waiting[i] == slider)
            return; // already waiting for the timer
    if (!g_sliderTimer)
        g_sliderTimer = SetTimer(nullptr, 0, 1000 / (Opt::controlSliderCapHz > 0 ? Opt::controlSliderCapHz : 30), &SliderTimer);
    if (!g_sliderTimer || g_waitingCount >= kMaxWaiting)
    {
        g_sliderChangedHook.thiscall<void>(listener, x); // no timer / no room = it would never get its update
        return;
    }
    g_waiting[g_waitingCount] = slider;
    addGuard(&g_waiting[g_waitingCount]);
    g_waitingCount++;
}

// after InstallElementViewerCap (uses its Qt functions)
bool InstallControlSliderCap()
{
    // add ecx,-2Ch; call [QWidget::update]
    static const unsigned char kPrologue[] = {0x83, 0xC1, 0xD4, 0xFF, 0x15};
    if (!QWidget_update || !addGuard || !removeGuard ||
        std::memcmp(reinterpret_cast<void*>(ifm_base + kSliderValueChanged), kPrologue, sizeof(kPrologue)) != 0)
    {
        LOG("control slider redraw cap: ifm.dll / Qt doesn't match, not installed\n");
        return false;
    }
    g_sliderChangedHook = safetyhook::create_inline(reinterpret_cast<void*>(ifm_base + kSliderValueChanged),
                                                    reinterpret_cast<void*>(&hkSliderValueChanged));
    if (!g_sliderChangedHook)
        return false;
    atexit([] { ForgetIfTargetUnloaded(g_sliderChangedHook); });
    LOG("control slider redraw cap installed\n");
    return true;
}
// -----------------------------------------------------------------------------

// ------------------ Handle the animation set editor lock column repainting every frame (lockColumnRepaintFix) ------------------
// the animation set editor listens for transforms changing, and for every one that does it tells the control tree
// the lock cell of that control + of every group above it changed. in playback every animated transform changes
// every frame, so with a rig expanded that's hundreds of 18x20 repaint requests a second, and the box around them
// (a strip as tall as the whole panel) gets copied to the screen every time the UI flushes: ~1.5ms each, and
// most of the copies that stall
// the lock cell only shows the lock state (checked / partly / not), so we ask the model what it would show and
// only pass the change on when that's different from last time, plus once a second just in case
// lock / unlock clicks go through the same function and change the state, so they repaint like before

constexpr uintptr_t kLockCellChanged = 0x07E980; // CQAnimationSetControlModel, __thiscall (model, const QModelIndex*): dataChanged up the tree
constexpr int kLockColumn = 1;
constexpr int kCheckStateRole = 10;
constexpr int kModelParent = 12, kModelData = 16; // QAbstractItemModel vtable slots

struct ModelIndex // QModelIndex
{
    int row, column;
    void* item;
    void* model;
};
struct Variant // QVariant: 8 bytes of data, then the type in the low 30 bits
{
    unsigned char data[8];
    uint32_t type;
    uint32_t pad;
};
struct LockCell
{
    uint32_t state;
    DWORD tick;
};

using fnDataChanged = void(__thiscall*)(void* model, const ModelIndex* from, const ModelIndex* to);
using fnModelParent = ModelIndex*(__thiscall*)(void* model, ModelIndex* out, const ModelIndex* child);
using fnModelData = Variant*(__thiscall*)(void* model, Variant* out, const ModelIndex* index, int role);
using fnVariantToInt = int(__thiscall*)(const Variant* v, bool* ok);
using fnVariantDtor = void(__thiscall*)(Variant* v);
static fnDataChanged QAbstractItemModel_dataChanged = nullptr;
static fnVariantToInt QVariant_toInt = nullptr;
static fnVariantDtor QVariant_dtor = nullptr;

static SafetyHookInline g_lockCellHook;
static std::map<void*, LockCell> g_lockCells; // tree item -> what its lock cell last showed

// what the lock cell shows right now, nothing to show (no lock box on that row) is its own state
static uint32_t LockCellState(void* model, const ModelIndex* index)
{
    Variant v = {};
    (*reinterpret_cast<fnModelData**>(model))[kModelData](model, &v, index, kCheckStateRole);
    const uint32_t state = ((v.type & 0x3FFFFFFF) << 8) ^ uint32_t(QVariant_toInt(&v, nullptr));
    QVariant_dtor(&v);
    return state;
}

static const ModelIndex* __fastcall hkLockCellChanged(void* model, void* /*edx*/, const ModelIndex* index)
{
    if (!Opt::lockColumnRepaintFix || index->column != kLockColumn)
        return g_lockCellHook.thiscall<const ModelIndex*>(model, index);
    if (g_lockCells.size() > 20000)
        g_lockCells.clear(); // items of trees that are long gone
    const DWORD tick = GetTickCount();
    ModelIndex at = *index;
    while (at.row >= 0 && at.column >= 0 && at.model)
    {
        const uint32_t state = LockCellState(model, &at);
        auto it = g_lockCells.find(at.item);
        if (it == g_lockCells.end() || it->second.state != state || tick - it->second.tick >= 1000)
        {
            g_lockCells[at.item] = {state, tick};
            QAbstractItemModel_dataChanged(model, &at, &at);
        }
        ModelIndex parent = {};
        (*reinterpret_cast<fnModelParent**>(model))[kModelParent](model, &parent, &at);
        at = parent;
    }
    return index;
}

bool InstallLockColumnRepaintFix()
{
    HMODULE qtCore = GetModuleHandleA("QtCore4.dll");
    if (!qtCore)
        return false;
    QAbstractItemModel_dataChanged = reinterpret_cast<fnDataChanged>(
        GetProcAddress(qtCore, "?dataChanged@QAbstractItemModel@@IAEXABVQModelIndex@@0@Z"));
    QVariant_toInt = reinterpret_cast<fnVariantToInt>(GetProcAddress(qtCore, "?toInt@QVariant@@QBEHPA_N@Z"));
    QVariant_dtor = reinterpret_cast<fnVariantDtor>(GetProcAddress(qtCore, "??1QVariant@@QAE@XZ"));
    // push ebp; mov ebp,esp; sub esp,20h; mov eax,[ebp+8]; mov edx,[eax+4]; push ebx; mov ebx,[QAbstractItemModel::dataChanged]
    static const unsigned char kPrologue[] = {0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x20, 0x8B, 0x45, 0x08,
                                              0x8B, 0x50, 0x04, 0x53, 0x8B, 0x1D};
    const unsigned char* fn = reinterpret_cast<const unsigned char*>(ifm_base + kLockCellChanged);
    if (!QAbstractItemModel_dataChanged || !QVariant_toInt || !QVariant_dtor ||
        std::memcmp(fn, kPrologue, sizeof(kPrologue)) != 0 ||
        **reinterpret_cast<void* const* const*>(fn + sizeof(kPrologue)) != reinterpret_cast<void*>(QAbstractItemModel_dataChanged))
    {
        LOG("lock column repaint fix: ifm.dll / Qt doesn't match, not installed\n");
        return false;
    }
    g_lockCellHook = safetyhook::create_inline(reinterpret_cast<void*>(ifm_base + kLockCellChanged),
                                               reinterpret_cast<void*>(&hkLockCellChanged));
    if (!g_lockCellHook)
        return false;
    atexit([] { ForgetIfTargetUnloaded(g_lockCellHook); });
    LOG("lock column repaint fix installed\n");
    return true;
}
// -----------------------------------------------------------------------------

// dropped viewport updates still go out on their timer after a hook is off, held Element Viewers are let go right away
void RefreshRepaintFixHooks()
{
    g_editorPatch.Set(Opt::editorRepaintFix);
    Switch(g_vpRepaintRectHook, Opt::viewportPaintDedupe);
    Switch(g_vpRepaintRegionHook, Opt::viewportPaintDedupe);
    Switch(g_vpUpdateHook, Opt::viewportPaintDedupe);
    if (!Opt::elementViewerCap)
        ReleaseAll(); // held ones would skip paints with nothing left to let them through
    Switch(g_treePaintHook, Opt::elementViewerCap);
    if (!Opt::controlSliderCap && g_sliderChangedHook)
        FlushSliders(); // the ones still waiting get their update now
    Switch(g_sliderChangedHook, Opt::controlSliderCap);
    if (!Opt::lockColumnRepaintFix)
        g_lockCells.clear();
    Switch(g_lockCellHook, Opt::lockColumnRepaintFix);
}
