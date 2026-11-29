#include <windows.h>
#include <algorithm>
#include <climits>
#include <cstdint>
#include <cstring>
#include <map>
#include "plugin.h"
#include "safetyhook.hpp"
#include "hookLifetime.h"
#include "hookSwitch.h"
#include "liveOptions.h"
#include "playheadRepaint.h"

// ------------------ Handle the timeline repainting its whole width every frame (playheadRepaintTrim) ------------------
// when the time moves SFM calls update() on the whole timeline overlay (the see-through widget the playhead is drawn on)
// twice, Qt then repaints everything under it too (clip track, film strip...), ~1-2ms a frame during playback
// only the old and new playhead strips actually change, so we update just those two, same pixels on screen
// the old strip comes from where the overlay last painted the playhead, if it didnt move a pixel nothing repaints
// the graph editor's preview head (second playhead) keeps SFM's full update
// motion editor: its overlay also draws the time selection, and two more listeners update the whole editor on every
// time change (the sample ticks under it get redrawn, ~1ms a frame). nothing in there follows the time except a time
// selection that's set to move with the playhead, so while the selection sits on the same pixels it's the same strips
// the view under the overlay works out every sample tick of the selected controls on any paint, even for a strip
// (3ms+ a frame with a bunch of bones selected), so we keep a picture of it and the strip paints copy from that
// any other paint of the view is SFM's own and throws the picture away
// graph editor: same story with the curves (every curve's path gets rebuilt on any paint, 10ms+ with a lot of them)
// its paint also writes the current time next to the playhead and has work to do besides drawing, so there SFM's
// paint still runs for a strip, only the background + curves part of it is swapped for the picture
// the shot under the playhead is drawn lighter, SFM never repaints the shots for that itself (the full overlay update
// did it), so when the lit shot changes we update that track's clips

extern uintptr_t ifm_base;

constexpr uintptr_t kSetTime = 0x19A530; // CQTimelineOverlayView::SetTime, __thiscall (view, int time), vtable slot 51
constexpr uintptr_t kOnTimeChanged = 0x19A670; // CQTimelineOverlayView::OnTimeChanged, __thiscall (view + 0x14, int, bool)
constexpr uintptr_t kDrawPlayhead = 0x19A820; // __thiscall (view, QPainter*, mapper, time, bool preview, top, height, inset)
constexpr uintptr_t kOverlayVtable = 0xAC736C; // CQTimelineOverlayView
constexpr uintptr_t kMotionOverlayVtable = 0xAC7234; // CQMotionEditorOverlayView, same SetTime / DrawPlayhead
constexpr uintptr_t kEditorTimeChangedA = 0x118EB0; // CQMotionEditorController listener, update() on the whole editor
constexpr uintptr_t kEditorTimeChangedB = 0x11D860; // CQMotionEditorView listener, same
constexpr uintptr_t kMotionViewPaint = 0x11EA60; // CQMotionEditorView::paintEvent, __thiscall (view, QPaintEvent*)
constexpr uintptr_t kMotionViewVtable = 0xAB90C4; // CQMotionEditorView
constexpr uintptr_t kGraphViewPaint = 0x0D1740; // CQGraphEditorView::paintEvent, __thiscall (view, QPaintEvent*)
constexpr uintptr_t kGraphViewVtable = 0xAAE45C; // CQGraphEditorView
constexpr uintptr_t kGraphBackground = 0x0D0240; // __thiscall (view, painter, 4 more), first thing the paint draws
constexpr uintptr_t kGraphCurves = 0x0D0D00; // __thiscall (view, painter, time context), graphfix hooks it too
constexpr uintptr_t kGraphTimeLabel = 0x0D0370; // __thiscall (view, painter, time, 5 more), time text at the playhead
constexpr uint32_t kGraphDragMode = 0x168; // view+0x168: 0 = no drag / box select going on
constexpr uint32_t kGraphQueuedCurves = 0x30; // view+0x30: curves the next paint has to rebuild
constexpr uintptr_t kTimeSelController = 0x2CBEE0; // __thiscall (app), the timeSelection element
constexpr uintptr_t kGetTimeSelection = 0x5CD4D0; // __thiscall (controller, int time, int out[4])
constexpr uintptr_t kToCoordinate = 0x1651E0; // ConvertScaledIntToCoordinate, __thiscall int (mapper, time)
constexpr uintptr_t kCurrentTime = 0x29A950; // CMovieDoc, __thiscall int* (doc, int* out), what OnTimeChanged passes on
constexpr uintptr_t kMovieDocApp = 0xF32568; // global, +0x344 = CMovieDoc*
constexpr uintptr_t kMarkCurrentClips = 0x18C140; // CQTimelineTrackView, __thiscall (track view), sets each clip's lit flag
constexpr uintptr_t kPixmapLower = 0xF2CD70; // timeline_lower_playhead.png QPixmap (static in DrawPlayhead)
constexpr uintptr_t kPixmapUpper = 0xF2CD7C; // timeline_upper_playhead.png
constexpr uintptr_t kPixmapsLoaded = 0xF2CDA8; // DrawPlayhead's static init bits, 4 = upper, 8 = lower
constexpr uint32_t kDocOffset = 0x344;
constexpr uint32_t kGraphEditorOn = 0x694; // CMovieDoc bool, on = DrawPlayhead also draws the preview head
constexpr uint32_t kViewTime = 0x20; // view+0x20: time the paint draws the playhead at
constexpr uint32_t kViewMapper = 0x1C; // view+0x1C: object whose vfunc 0 returns the time->x mapper
constexpr uint32_t kTrackClipsView = 0x44; // track view+0x44: CQTimelineTrackClipsView*
constexpr uint32_t kClipRects = 0x2C; // clips view+0x2C: CUtlVector<CQTimelineClipRect*>
constexpr uint32_t kClipLit = 0x31; // clip rect+0x31: bool, playhead is inside this clip
constexpr int kNone = INT_MIN; // no playhead drawn (time 0x80000000)
constexpr int kRefTime = 100000; // 10s, with time 0 it pins down the time -> x mapping (scroll + zoom)
constexpr int kPad = 96; // the frame number the timestrip draws next to the playhead is wider than it

using fnToCoordinate = int(__thiscall*)(void* mapper, int time);
using fnCurrentTime = int*(__thiscall*)(void* doc, int* out);
using fnGetMapper = void*(__thiscall*)(void* holder);
using fnSetTime = void(__thiscall*)(void* view, int time);
using fnUpdateRect = void(__thiscall*)(void* widget, const int* rect);
using fnPixmapWidth = int(__thiscall*)(const void* pixmap);
using fnUpdate = void(__thiscall*)(void* widget);
using fnTimeSelController = void*(__thiscall*)(void* app);
using fnGetTimeSelection = int(__thiscall*)(void* controller, int time, int* out);
using fnPixmapCtor = void*(__thiscall*)(void* pixmap, int w, int h);
using fnPixmapDtor = void(__thiscall*)(void* pixmap);
using fnPixmapFill = void(__thiscall*)(void* pixmap, const void* color);
using fnRender = void(__thiscall*)(void* widget, void* device, const int* offset, const void* region, int flags);
using fnRegionCtor = void*(__thiscall*)(void* region);
using fnRegionDtor = void(__thiscall*)(void* region);
using fnPainterCtor = void*(__thiscall*)(void* painter, void* device);
using fnPainterDtor = void(__thiscall*)(void* painter);
using fnDrawPixmap = void(__thiscall*)(void* painter, const double* pos, const void* pixmap);
using fnMapToGlobal = int*(__thiscall*)(const void* widget, int* out, const int* pos);

static fnUpdateRect QWidget_updateRect = nullptr;
static fnPixmapWidth QPixmap_width = nullptr;
static fnUpdate QWidget_update = nullptr;
static fnPixmapCtor QPixmap_ctor = nullptr;
static fnPixmapDtor QPixmap_dtor = nullptr;
static fnPixmapFill QPixmap_fill = nullptr;
static fnRender QWidget_render = nullptr;
static fnRegionCtor QRegion_ctor = nullptr;
static fnRegionDtor QRegion_dtor = nullptr;
static fnPainterCtor QPainter_ctor = nullptr;
static fnPainterDtor QPainter_dtor = nullptr;
static fnDrawPixmap QPainter_drawPixmap = nullptr;
static fnMapToGlobal QWidget_mapToGlobal = nullptr;

static SafetyHookInline g_setTimeHook, g_timeChangedHook, g_drawHook, g_markClipsHook;
static SafetyHookInline g_editorTimeHookA, g_editorTimeHookB, g_viewPaintHook;
static SafetyHookInline g_graphPaintHook, g_graphBackgroundHook, g_graphCurvesHook, g_graphLabelHook;

struct Painted
{
    int x = kNone; // where the last paint put the playhead
    bool preview = false; // last paint also drew the graph editor's preview head
    int sel[4] = {kNone, kNone, kNone, kNone}; // motion editor: where it put the time selection
    int ref[2] = {kNone, kNone}; // where time 0 and kRefTime were, scrolling / zooming the timeline moves them
};
static std::map<void*, Painted> g_painted;
static void* g_motionOverlay = nullptr; // last motion editor overlay that painted

static int g_lowerW = 0, g_upperW = 0;

// picture of a view under the overlays, see the top
struct ViewPicture
{
    uintptr_t vtable; // rva, the view's class
    void* view = nullptr; // last one that painted
    alignas(8) char pix[16] = {}; // QPixmap
    bool made = false, valid = false;
    bool wanted = false; // a strip paint had no picture to copy from
    int w = 0, h = 0;
    unsigned seenStrips = 0; // strip batch its last paint was for
};
static ViewPicture g_motionPic{kMotionViewVtable}, g_graphPic{kGraphViewVtable};
static bool g_viewRendering = false; // we're painting a view into its picture
static bool g_graphFromPicture = false; // graph paint running for a strip, background + curves come from the picture
static bool g_stripsOpen = false; // strip updates going out, no view painted for them yet
static unsigned g_stripBatch = 0;
static int g_stripLo = 0, g_stripHi = 0; // the batch's strips, screen x

static char* Doc()
{
    char* app = *reinterpret_cast<char**>(ifm_base + kMovieDocApp);
    return app ? *reinterpret_cast<char**>(app + kDocOffset) : nullptr;
}

static bool IsMotionOverlay(void* view)
{
    return view && *reinterpret_cast<uintptr_t*>(view) == ifm_base + kMotionOverlayVtable;
}

static bool IsTimelineOverlay(void* view)
{
    return view && (*reinterpret_cast<uintptr_t*>(view) == ifm_base + kOverlayVtable || IsMotionOverlay(view));
}

// obj is still an object of that class (its vtable's rva): it could be gone by now, its memory might not even be there
static bool StillA(void* obj, uintptr_t vtable)
{
    __try
    {
        return obj && *reinterpret_cast<uintptr_t*>(obj) == ifm_base + vtable;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

static int TimeToX(void* view, int time)
{
    if (time == kNone)
        return kNone;
    void* holder = *reinterpret_cast<void**>(static_cast<char*>(view) + kViewMapper);
    void* mapper = holder ? (*reinterpret_cast<fnGetMapper**>(holder))[0](holder) : nullptr;
    return mapper ? reinterpret_cast<fnToCoordinate>(ifm_base + kToCoordinate)(mapper, time) : kNone;
}

// the 4 edges of the time selection the motion editor overlay would paint right now, same calls as its paint
static void SelectionX(void* view, int out[4])
{
    int times[4] = {kNone, kNone, kNone, kNone};
    char* app = *reinterpret_cast<char**>(ifm_base + kMovieDocApp);
    char* doc = Doc();
    void* controller = app && doc ? reinterpret_cast<fnTimeSelController>(ifm_base + kTimeSelController)(app) : nullptr;
    if (controller)
    {
        int tmp = 0;
        int time = *reinterpret_cast<fnCurrentTime>(ifm_base + kCurrentTime)(doc, &tmp);
        reinterpret_cast<fnGetTimeSelection>(ifm_base + kGetTimeSelection)(controller, time, times);
    }
    for (int i = 0; i < 4; i++)
        out[i] = TimeToX(view, times[i]);
}

// SFM's own paint would draw only our single playhead, and we know where the last one went
static Painted* Trimmable(void* view)
{
    if (!Opt::playheadRepaintTrim || !IsTimelineOverlay(view) || g_lowerW <= 0)
        return nullptr;
    char* doc = Doc();
    if (!doc || *reinterpret_cast<bool*>(doc + kGraphEditorOn))
        return nullptr;
    auto it = g_painted.find(view);
    if (it == g_painted.end() || it->second.preview)
        return nullptr;
    // timeline scrolled or zoomed (dragging the header...): everything under the overlay moves, not just the playhead
    if (TimeToX(view, 0) != it->second.ref[0] || TimeToX(view, kRefTime) != it->second.ref[1])
        return nullptr;
    if (IsMotionOverlay(view))
    {
        int sel[4];
        SelectionX(view, sel);
        if (std::memcmp(sel, it->second.sel, sizeof(sel)) != 0)
            return nullptr; // selection moved, whole thing repaints
    }
    return &it->second;
}

static int ScreenX(void* widget)
{
    const int zero[2] = {0, 0};
    int out[2] = {0, 0};
    QWidget_mapToGlobal(widget, out, zero);
    return out[0];
}

static bool WidgetSize(void* widget, int& w, int& h)
{
    const int* geom = *reinterpret_cast<int**>(static_cast<char*>(widget) + 16); // QWidgetData: crect at +16 (x1,y1,x2,y2)
    if (!geom)
        return false;
    w = geom[6] - geom[4] + 1;
    h = geom[7] - geom[5] + 1;
    return w > 0 && h > 0;
}

// the playhead pixmaps (left edge x - lower width / 2) and the line at x, full height, clipped to the widget
static void UpdateStrip(void* view, int x)
{
    int w, h;
    if (!WidgetSize(view, w, h))
        return;
    const int left = x - g_lowerW / 2;
    const int x1 = (std::max)(0, (std::min)(left, x) - kPad);
    const int x2 = (std::min)(w - 1, (std::max)(left + (std::max)(g_lowerW, g_upperW), x) + kPad);
    if (x1 > x2)
        return;
    const int rect[4] = {x1, 0, x2, h - 1}; // QRect
    QWidget_updateRect(view, rect);
    const int sx = ScreenX(view); // any overlay's strips, they sit on top of each other
    if (!g_stripsOpen)
        ++g_stripBatch;
    g_stripLo = g_stripsOpen ? (std::min)(g_stripLo, sx + x1) : sx + x1;
    g_stripHi = g_stripsOpen ? (std::max)(g_stripHi, sx + x2) : sx + x2;
    g_stripsOpen = true;
}

// paint the whole view into its picture (SFM's own paint, sent to a pixmap), from outside any paint
static void RenderViewPicture(ViewPicture& pic)
{
    int w, h;
    if (!StillA(pic.view, pic.vtable) || !WidgetSize(pic.view, w, h))
        return;
    if (pic.made && (w != pic.w || h != pic.h))
    {
        QPixmap_dtor(pic.pix);
        pic.made = false;
    }
    if (!pic.made)
    {
        QPixmap_ctor(pic.pix, w, h);
        pic.made = true;
        pic.w = w;
        pic.h = h;
    }
    const struct { int spec; unsigned short a, r, g, b, pad; } clear = {1, 0, 0, 0, 0, 0}; // QColor, see-through
    QPixmap_fill(pic.pix, &clear);
    const int offset[2] = {0, 0};
    void* region = nullptr; // QRegion, empty = everything
    QRegion_ctor(&region);
    g_viewRendering = true;
    QWidget_render(pic.view, pic.pix, offset, &region, 0); // no window background, no children
    g_viewRendering = false;
    QRegion_dtor(&region);
    pic.valid = true;
    pic.wanted = false;
}

// this paint is only for the playhead strips and the picture is good for it
static bool StripPaint(ViewPicture& pic, void* view, const char* event, bool& fromPicture)
{
    pic.view = view;
    const int* rect = reinterpret_cast<const int*>(event + 12); // QPaintEvent rect (x1,y1,x2,y2)
    const int sx = ScreenX(view);
    const bool strip = pic.seenStrips != g_stripBatch && sx + rect[0] >= g_stripLo && sx + rect[2] <= g_stripHi;
    pic.seenStrips = g_stripBatch;
    g_stripsOpen = false;
    int w, h;
    fromPicture = strip && pic.valid && WidgetSize(view, w, h) && w == pic.w && h == pic.h;
    return strip;
}

static void DrawPicture(void* painter, const ViewPicture& pic)
{
    const double pos[2] = {0.0, 0.0};
    QPainter_drawPixmap(painter, pos, pic.pix);
}

static void __fastcall hkMotionViewPaint(void* view, void* /*edx*/, char* event)
{
    if (g_viewRendering || !Opt::playheadRepaintTrim)
    {
        g_viewPaintHook.thiscall<void>(view, event);
        return;
    }
    bool fromPicture;
    const bool strip = StripPaint(g_motionPic, view, event, fromPicture);
    if (fromPicture)
    {
        void* painter = nullptr; // QPainter
        QPainter_ctor(&painter, static_cast<char*>(view) + 8);
        DrawPicture(&painter, g_motionPic);
        QPainter_dtor(&painter);
        *reinterpret_cast<unsigned short*>(event + 10) |= 4; // accepted, like SFM's paint
        return;
    }
    g_viewPaintHook.thiscall<void>(view, event);
    g_motionPic.valid = false;
    g_motionPic.wanted = strip; // only worth a picture when the strips are all that's going on
}

static void __fastcall hkGraphViewPaint(char* view, void* /*edx*/, char* event)
{
    if (g_viewRendering || !Opt::playheadRepaintTrim)
    {
        g_graphPaintHook.thiscall<void>(view, event);
        return;
    }
    bool fromPicture;
    bool strip = StripPaint(g_graphPic, view, event, fromPicture);
    // a drag or queued curves = this paint has real work, and what it draws isn't in the picture
    if (*reinterpret_cast<int*>(view + kGraphDragMode) != 0 || *reinterpret_cast<int*>(view + kGraphQueuedCurves) > 0)
        strip = fromPicture = false;
    g_graphFromPicture = fromPicture;
    g_graphPaintHook.thiscall<void>(view, event);
    g_graphFromPicture = false;
    if (!fromPicture)
    {
        g_graphPic.valid = false;
        g_graphPic.wanted = strip;
    }
}

static int __fastcall hkGraphBackground(void* view, void* /*edx*/, void* painter, int a, int b, int c, int d)
{
    if (g_graphFromPicture)
    {
        DrawPicture(painter, g_graphPic); // background and curves in one go
        return 0;
    }
    return g_graphBackgroundHook.thiscall<int>(view, painter, a, b, c, d);
}

static int __fastcall hkGraphCurves(void* view, void* /*edx*/, void* painter, void* timeCtx)
{
    return g_graphFromPicture ? 0 : g_graphCurvesHook.thiscall<int>(view, painter, timeCtx);
}

// the time text moves with the playhead, so it stays out of the picture and SFM draws it on every paint
static int __fastcall hkGraphTimeLabel(void* view, void* /*edx*/, void* painter, int time, int scale, float seek, int e,
                                       void* timeCtx, void* clip)
{
    return g_viewRendering ? 0 : g_graphLabelHook.thiscall<int>(view, painter, time, scale, seek, e, timeCtx, clip);
}

static void __fastcall hkSetTime(void* view, void* /*edx*/, int time)
{
    Painted* p = Trimmable(view);
    if (!p)
    {
        g_setTimeHook.thiscall<void>(view, time);
        return;
    }
    *reinterpret_cast<int*>(static_cast<char*>(view) + kViewTime) = time;
    const int x = TimeToX(view, time);
    if (x == p->x)
        return; // same pixel, screen already shows it
    for (ViewPicture* pic : {&g_motionPic, &g_graphPic})
        if (pic->wanted && !pic->valid)
            RenderViewPicture(*pic);
    if (p->x != kNone)
        UpdateStrip(view, p->x);
    if (x != kNone)
        UpdateStrip(view, x);
}

// SFM's version: SetTime (an update) then another full update, ours ends at the trimmed SetTime
static void __fastcall hkTimeChanged(void* listener, void* /*edx*/, int a, int previewOnly)
{
    void* view = static_cast<char*>(listener) - 0x14;
    if ((previewOnly & 0xFF) || !Trimmable(view))
    {
        g_timeChangedHook.thiscall<void>(listener, a, previewOnly);
        return;
    }
    int tmp = 0;
    int time = *reinterpret_cast<fnCurrentTime>(ifm_base + kCurrentTime)(Doc(), &tmp);
    (*reinterpret_cast<fnSetTime**>(view))[51](view, time);
}

static void __fastcall hkDrawPlayhead(void* view, void* /*edx*/, void* painter, void* mapper, int time, int preview, int top,
                                      int height, int inset)
{
    g_drawHook.thiscall<void>(view, painter, mapper, time, preview, top, height, inset);
    if (!IsTimelineOverlay(view))
        return;
    Painted& p = g_painted[view];
    if (preview & 0xFF)
    {
        p.preview = true; // drawn right after the normal one
        return;
    }
    p.preview = false;
    p.x = time == kNone ? kNone : reinterpret_cast<fnToCoordinate>(ifm_base + kToCoordinate)(mapper, time);
    p.ref[0] = reinterpret_cast<fnToCoordinate>(ifm_base + kToCoordinate)(mapper, 0);
    p.ref[1] = reinterpret_cast<fnToCoordinate>(ifm_base + kToCoordinate)(mapper, kRefTime);
    if (IsMotionOverlay(view))
    {
        SelectionX(view, p.sel);
        g_motionOverlay = view;
    }
    if (!g_lowerW && (*reinterpret_cast<DWORD*>(ifm_base + kPixmapsLoaded) & 0xC) == 0xC)
    {
        g_upperW = QPixmap_width(reinterpret_cast<void*>(ifm_base + kPixmapUpper));
        g_lowerW = QPixmap_width(reinterpret_cast<void*>(ifm_base + kPixmapLower));
    }
}

// the editor's own time listeners: nothing to redraw while the overlay gets by with its strips
static bool MotionEditorQuiet()
{
    return StillA(g_motionOverlay, kMotionOverlayVtable) && Trimmable(g_motionOverlay);
}

static void __fastcall hkEditorTimeChangedA(void* listener, void* /*edx*/, int a, int previewOnly)
{
    if (!MotionEditorQuiet())
        g_editorTimeHookA.thiscall<void>(listener, a, previewOnly);
}

static void __fastcall hkEditorTimeChangedB(void* listener, void* /*edx*/, int a, int previewOnly)
{
    if (!MotionEditorQuiet())
        g_editorTimeHookB.thiscall<void>(listener, a, previewOnly);
}

// which clips of a track are lit, as one number
static uint32_t LitClips(char* clipsView)
{
    void** rects = *reinterpret_cast<void***>(clipsView + kClipRects);
    const int count = *reinterpret_cast<int*>(clipsView + kClipRects + 12);
    uint32_t lit = 0;
    for (int i = 0; i < count; i++)
        lit = lit * 31 + (rects[i] && *(static_cast<char*>(rects[i]) + kClipLit) ? i + 1 : 0);
    return lit;
}

static void __fastcall hkMarkCurrentClips(void* trackView, void* /*edx*/)
{
    char* clipsView = *reinterpret_cast<char**>(static_cast<char*>(trackView) + kTrackClipsView);
    if (!clipsView)
    {
        g_markClipsHook.thiscall<void>(trackView);
        return;
    }
    const uint32_t before = LitClips(clipsView);
    g_markClipsHook.thiscall<void>(trackView);
    if (LitClips(clipsView) != before)
        QWidget_update(clipsView);
}

bool InstallPlayheadRepaintTrim()
{
    HMODULE qtGui = GetModuleHandleA("QtGui4.dll");
    if (!qtGui)
        return false;
    QWidget_updateRect = reinterpret_cast<fnUpdateRect>(GetProcAddress(qtGui, "?update@QWidget@@QAEXABVQRect@@@Z"));
    QPixmap_width = reinterpret_cast<fnPixmapWidth>(GetProcAddress(qtGui, "?width@QPixmap@@QBEHXZ"));
    QWidget_update = reinterpret_cast<fnUpdate>(GetProcAddress(qtGui, "?update@QWidget@@QAEXXZ"));
    QPixmap_ctor = reinterpret_cast<fnPixmapCtor>(GetProcAddress(qtGui, "??0QPixmap@@QAE@HH@Z"));
    QPixmap_dtor = reinterpret_cast<fnPixmapDtor>(GetProcAddress(qtGui, "??1QPixmap@@UAE@XZ"));
    QPixmap_fill = reinterpret_cast<fnPixmapFill>(GetProcAddress(qtGui, "?fill@QPixmap@@QAEXABVQColor@@@Z"));
    QWidget_render = reinterpret_cast<fnRender>(GetProcAddress(
        qtGui, "?render@QWidget@@QAEXPAVQPaintDevice@@ABVQPoint@@ABVQRegion@@V?$QFlags@W4RenderFlag@QWidget@@@@@Z"));
    QRegion_ctor = reinterpret_cast<fnRegionCtor>(GetProcAddress(qtGui, "??0QRegion@@QAE@XZ"));
    QRegion_dtor = reinterpret_cast<fnRegionDtor>(GetProcAddress(qtGui, "??1QRegion@@QAE@XZ"));
    QPainter_ctor = reinterpret_cast<fnPainterCtor>(GetProcAddress(qtGui, "??0QPainter@@QAE@PAVQPaintDevice@@@Z"));
    QPainter_dtor = reinterpret_cast<fnPainterDtor>(GetProcAddress(qtGui, "??1QPainter@@QAE@XZ"));
    QPainter_drawPixmap = reinterpret_cast<fnDrawPixmap>(GetProcAddress(qtGui, "?drawPixmap@QPainter@@QAEXABVQPointF@@ABVQPixmap@@@Z"));
    QWidget_mapToGlobal = reinterpret_cast<fnMapToGlobal>(GetProcAddress(qtGui, "?mapToGlobal@QWidget@@QBE?AVQPoint@@ABV2@@Z"));

    // push ebp; mov ebp,esp; mov eax,[ebp+8]; mov [ecx+20h],eax
    static const unsigned char kSetTimePrologue[] = {0x55, 0x8B, 0xEC, 0x8B, 0x45, 0x08, 0x89, 0x41, 0x20};
    // push ebp; mov ebp,esp; push esi; push 4; push 0
    static const unsigned char kTimeChangedPrologue[] = {0x55, 0x8B, 0xEC, 0x56, 0x6A, 0x04, 0x6A, 0x00};
    // push ebp; mov ebp,esp; mov eax,[ebp+10h]; sub esp,28h
    static const unsigned char kDrawPrologue[] = {0x55, 0x8B, 0xEC, 0x8B, 0x45, 0x10, 0x83, 0xEC, 0x28};
    // push ebp; mov ebp,esp; mov eax,[...] ... sub esp,1Ch
    static const unsigned char kMarkClipsPrologue[] = {0x55, 0x8B, 0xEC, 0xA1};
    static const unsigned char kMarkClipsSub[] = {0x83, 0xEC, 0x1C};
    // mov ecx,[ecx+8]; test ecx,ecx
    static const unsigned char kEditorAPrologue[] = {0x8B, 0x49, 0x08, 0x85, 0xC9};
    // mov ecx,[ecx+10h]; call [QWidget::update]
    static const unsigned char kEditorBPrologue[] = {0x8B, 0x49, 0x10, 0xFF, 0x15};
    // push ebp; mov ebp,esp; sub esp,24h; push ebx; push esi; push edi
    static const unsigned char kViewPaintPrologue[] = {0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x24, 0x53, 0x56, 0x57};
    // push ebp; mov ebp,esp; sub esp,50h; push ebx; push esi; push edi (graph paint and its background part)
    static const unsigned char kGraphPrologue[] = {0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x50, 0x53, 0x56, 0x57};
    // push ebp; mov ebp,esp; sub esp,64h; push ebx; push esi; push edi
    static const unsigned char kGraphCurvesPrologue[] = {0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x64, 0x53, 0x56, 0x57};
    // push ebp; mov ebp,esp; sub esp,0A8h
    static const unsigned char kGraphLabelPrologue[] = {0x55, 0x8B, 0xEC, 0x81, 0xEC, 0xA8, 0x00, 0x00, 0x00};
    auto at = [](uintptr_t rva) { return reinterpret_cast<void*>(ifm_base + rva); };
    // graphfix might have its hook on the curves already (a jmp)
    const unsigned char* curves = reinterpret_cast<const unsigned char*>(ifm_base + kGraphCurves);
    const bool curvesOk = curves[0] == 0xE9 || std::memcmp(curves, kGraphCurvesPrologue, sizeof(kGraphCurvesPrologue)) == 0;
    if (!QWidget_updateRect || !QPixmap_width || !QWidget_update || !QPixmap_ctor || !QPixmap_dtor || !QPixmap_fill ||
        !QWidget_render || !QRegion_ctor || !QRegion_dtor || !QPainter_ctor || !QPainter_dtor || !QPainter_drawPixmap ||
        !QWidget_mapToGlobal ||
        std::memcmp(at(kMotionViewPaint), kViewPaintPrologue, sizeof(kViewPaintPrologue)) != 0 ||
        *reinterpret_cast<uintptr_t*>(ifm_base + kMotionViewVtable + 26 * 4) != ifm_base + kMotionViewPaint ||
        std::memcmp(at(kGraphViewPaint), kGraphPrologue, sizeof(kGraphPrologue)) != 0 ||
        std::memcmp(at(kGraphBackground), kGraphPrologue, sizeof(kGraphPrologue)) != 0 ||
        std::memcmp(at(kGraphTimeLabel), kGraphLabelPrologue, sizeof(kGraphLabelPrologue)) != 0 || !curvesOk ||
        *reinterpret_cast<uintptr_t*>(ifm_base + kGraphViewVtable + 26 * 4) != ifm_base + kGraphViewPaint ||
        std::memcmp(at(kMarkCurrentClips), kMarkClipsPrologue, sizeof(kMarkClipsPrologue)) != 0 ||
        std::memcmp(at(kMarkCurrentClips + 8), kMarkClipsSub, sizeof(kMarkClipsSub)) != 0 ||
        std::memcmp(at(kSetTime), kSetTimePrologue, sizeof(kSetTimePrologue)) != 0 ||
        std::memcmp(at(kOnTimeChanged), kTimeChangedPrologue, sizeof(kTimeChangedPrologue)) != 0 ||
        std::memcmp(at(kDrawPlayhead), kDrawPrologue, sizeof(kDrawPrologue)) != 0 ||
        std::memcmp(at(kEditorTimeChangedA), kEditorAPrologue, sizeof(kEditorAPrologue)) != 0 ||
        std::memcmp(at(kEditorTimeChangedB), kEditorBPrologue, sizeof(kEditorBPrologue)) != 0 ||
        *reinterpret_cast<uintptr_t*>(ifm_base + kOverlayVtable + 51 * 4) != ifm_base + kSetTime ||
        *reinterpret_cast<uintptr_t*>(ifm_base + kMotionOverlayVtable + 51 * 4) != ifm_base + kSetTime ||
        *reinterpret_cast<uintptr_t*>(ifm_base + kMotionOverlayVtable + 52 * 4) != ifm_base + kDrawPlayhead)
    {
        LOG("playhead repaint trim: ifm.dll / Qt doesn't match, not installed\n");
        return false;
    }
    // draw hook first, the others only trim once a paint was recorded
    g_drawHook = safetyhook::create_inline(at(kDrawPlayhead), reinterpret_cast<void*>(&hkDrawPlayhead));
    g_setTimeHook = safetyhook::create_inline(at(kSetTime), reinterpret_cast<void*>(&hkSetTime));
    g_timeChangedHook = safetyhook::create_inline(at(kOnTimeChanged), reinterpret_cast<void*>(&hkTimeChanged));
    g_markClipsHook = safetyhook::create_inline(at(kMarkCurrentClips), reinterpret_cast<void*>(&hkMarkCurrentClips));
    g_editorTimeHookA = safetyhook::create_inline(at(kEditorTimeChangedA), reinterpret_cast<void*>(&hkEditorTimeChangedA));
    g_editorTimeHookB = safetyhook::create_inline(at(kEditorTimeChangedB), reinterpret_cast<void*>(&hkEditorTimeChangedB));
    g_viewPaintHook = safetyhook::create_inline(at(kMotionViewPaint), reinterpret_cast<void*>(&hkMotionViewPaint));
    if (!g_drawHook || !g_setTimeHook || !g_timeChangedHook || !g_markClipsHook || !g_editorTimeHookA || !g_editorTimeHookB ||
        !g_viewPaintHook)
    {
        g_drawHook = {};
        g_viewPaintHook = {};
        g_setTimeHook = {};
        g_timeChangedHook = {};
        g_markClipsHook = {};
        g_editorTimeHookA = {};
        g_editorTimeHookB = {};
        LOG("playhead repaint trim: hooking failed, not installed\n");
        return false;
    }
    // the graph editor picture is extra, without all four of its hooks the rest still works
    g_graphPaintHook = safetyhook::create_inline(at(kGraphViewPaint), reinterpret_cast<void*>(&hkGraphViewPaint));
    g_graphBackgroundHook = safetyhook::create_inline(at(kGraphBackground), reinterpret_cast<void*>(&hkGraphBackground));
    g_graphCurvesHook = safetyhook::create_inline(at(kGraphCurves), reinterpret_cast<void*>(&hkGraphCurves));
    g_graphLabelHook = safetyhook::create_inline(at(kGraphTimeLabel), reinterpret_cast<void*>(&hkGraphTimeLabel));
    if (!g_graphPaintHook || !g_graphBackgroundHook || !g_graphCurvesHook || !g_graphLabelHook)
    {
        g_graphPaintHook = {};
        g_graphBackgroundHook = {};
        g_graphCurvesHook = {};
        g_graphLabelHook = {};
        LOG("playhead repaint trim: no graph editor picture, hooking failed\n");
    }
    atexit([] {
        ForgetIfTargetUnloaded(g_graphPaintHook);
        ForgetIfTargetUnloaded(g_graphBackgroundHook);
        ForgetIfTargetUnloaded(g_graphCurvesHook);
        ForgetIfTargetUnloaded(g_graphLabelHook);
        ForgetIfTargetUnloaded(g_drawHook);
        ForgetIfTargetUnloaded(g_setTimeHook);
        ForgetIfTargetUnloaded(g_timeChangedHook);
        ForgetIfTargetUnloaded(g_markClipsHook);
        ForgetIfTargetUnloaded(g_editorTimeHookA);
        ForgetIfTargetUnloaded(g_editorTimeHookB);
        ForgetIfTargetUnloaded(g_viewPaintHook);
    });
    LOG("playhead repaint trim installed\n");
    return true;
}

void RefreshPlayheadRepaintHooks()
{
    if (Opt::playheadRepaintTrim && !g_drawHook.enabled())
    {
        g_painted.clear(); // paints went unrecorded while it was off
        g_motionOverlay = nullptr;
        for (ViewPicture* pic : {&g_motionPic, &g_graphPic})
        {
            pic->view = nullptr;
            pic->valid = pic->wanted = false;
        }
        g_stripsOpen = false;
    }
    Switch(g_drawHook, Opt::playheadRepaintTrim);
    Switch(g_setTimeHook, Opt::playheadRepaintTrim);
    Switch(g_timeChangedHook, Opt::playheadRepaintTrim);
    Switch(g_markClipsHook, Opt::playheadRepaintTrim);
    Switch(g_editorTimeHookA, Opt::playheadRepaintTrim);
    Switch(g_editorTimeHookB, Opt::playheadRepaintTrim);
    Switch(g_viewPaintHook, Opt::playheadRepaintTrim);
    if (g_graphPaintHook)
    {
        Switch(g_graphPaintHook, Opt::playheadRepaintTrim);
        Switch(g_graphBackgroundHook, Opt::playheadRepaintTrim);
        // not the curves hook, graphfix shares that spot and switching ours could wipe its jmp, it only passes through anyway
        Switch(g_graphLabelHook, Opt::playheadRepaintTrim);
    }
}
// -----------------------------------------------------------------------------
