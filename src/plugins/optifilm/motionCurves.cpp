#include <windows.h>
#include <algorithm>
#include <cstdint>
#include <cstring>
#include "plugin.h"
#include "patch.h"
#include "safetyhook.hpp"
#include "hookLifetime.h"
#include "hookSwitch.h"
#include "liveOptions.h"
#include "motionCurves.h"

// ------------------ Handle slow motion editor curves (fastMotionCurves) ------------------
// dragging a control repaints the motion editor, which draws a line per sample for every curve of the selected controls
// Qt walks those lines pixel by pixel with ~4 function calls each, 30ms+ a repaint with a lot of samples
// SFM still works out every line, color and the order, we only take its drawLines calls while it draws the curves
// and write the same pixels into the buffer Qt is painting to. the walk is Qt 4.8.3's own (cosmetic stroker, drawLine)
// the first line of a paint always goes through Qt, after that its state says where and how it draws
// anything we don't know exactly (antialiasing, scaling, see-through colors, odd clips, lines leaving the widget) stays Qt's
// to remove this: delete this file + .h, and the fastMotionCurves / MotionCurves lines in optifilm.cpp, liveOptions.h,
// optifilmMenu.cpp, the vcxproj and the changelog

extern uintptr_t ifm_base;

constexpr uintptr_t kDrawCurves = 0x11E820; // __thiscall (motion view, QPainter*), every curve of the selected controls
constexpr uintptr_t kDrawLinesImport = 0xA7C8FC; // ifm's import slot for QPainter::drawLines(const QLine*, int)

// QtGui4.dll, only SFM's own build (4.8.3)
constexpr DWORD kQtImageSize = 0x936000;
constexpr uintptr_t kRasterDrawLines = 0x1BF7E0; // QRasterPaintEngine::drawLines(const QLine*, int), vtable slot 7
constexpr uintptr_t kBlendClipRect = 0x1B2960; // span blend that cuts to the clip's rect first
constexpr uintptr_t kPainterEngine = 0x88; // QPainterPrivate -> the raster engine
// QRasterPaintEngine
constexpr uintptr_t kEngineState = 0x4; // points 8 past the start of the state
constexpr uintptr_t kEnginePrivate = 0x10;
constexpr uintptr_t kDeviceRect = 0x1B8; // in the private, what this paint can touch
// QRasterPaintEngineState
constexpr uintptr_t kStateHints = 0x48;
constexpr uintptr_t kStateMatrix = 0xA0; // QTransform: m11 m12 m21 m22 dx dy m13 m23 m33
constexpr uintptr_t kStateBuffer = 0x190; // pen span data: QRasterBuffer*
constexpr uintptr_t kStateBlend = 0x194;
constexpr uintptr_t kStatePlainBlend = 0x198;
constexpr uintptr_t kStatePenClip = 0x1F8; // QClipData*
constexpr uintptr_t kStatePenType = 0x1FC; // 1 = one color
constexpr uintptr_t kStatePenColor = 0x208;
constexpr uintptr_t kStateUserClip = 0x328;
constexpr uintptr_t kStateFlags = 0x330; // 2 = thin pen, drawn by the cosmetic stroker
constexpr uintptr_t kClipRect = 0x24; // in QClipData
// QRasterBuffer
constexpr uintptr_t kBufferFormat = 0x10; // 4 = RGB32, 6 = ARGB32 premultiplied
constexpr uintptr_t kBufferPitch = 0x20;
constexpr uintptr_t kBufferBits = 0x28;

constexpr int kMaxCoord = 16000; // Qt's 16.16 math has room to spare up to here

struct CurveLine // QLine
{
    int x1, y1, x2, y2;
};
struct CurveRect // QRect, right / bottom included
{
    int x1, y1, x2, y2;
};
struct CurveColor // QColor
{
    int spec; // 1 = rgb
    unsigned short a, r, g, b, pad;
};

using fnDrawCurves = void(__thiscall*)(void* view, void* painter);
using fnDrawLines = void(__thiscall*)(void* painter, const CurveLine* lines, int count);
using fnPainterPen = const void*(__thiscall*)(void* painter);
using fnPenColor = CurveColor*(__thiscall*)(const void* pen, CurveColor* out);
using fnCompositionMode = int(__thiscall*)(void* painter);

static fnDrawLines oDrawLines = nullptr;
static fnPainterPen QPainter_pen = nullptr;
static fnPenColor QPen_color = nullptr;
static fnCompositionMode QPainter_compositionMode = nullptr;
static uintptr_t g_curveQt = 0;
static SafetyHookInline g_drawCurvesHook;
static bool g_importOurs = false;

enum class CurveTarget { Unknown, Ours, Qts };
static void* g_curvePainter = nullptr; // set while SFM draws the curves
static CurveTarget g_curveTarget = CurveTarget::Unknown;
static char* g_bits = nullptr;
static int g_pitch = 0;
static int g_moveX = 0, g_moveY = 0; // widget -> buffer
static CurveRect g_device; // Qt leaves lines alone that stay within 1-2px of this
static CurveRect g_keep; // pixels that make it to the buffer

template <class T>
static T At(const void* p, uintptr_t offset)
{
    return *reinterpret_cast<const T*>(static_cast<const char*>(p) + offset);
}

// what Qt does with a line right now, its pen state has to be up to date (= it just drew one)
static bool ReadCurveTarget(void* painter)
{
    const char* priv = At<const char*>(painter, 0);
    const char* engine = priv ? At<const char*>(priv, kPainterEngine) : nullptr;
    if (!engine || At<uintptr_t*>(engine, 0)[7] != g_curveQt + kRasterDrawLines || !At<char*>(engine, kEngineState))
        return false;
    const char* state = At<const char*>(engine, kEngineState) - 8;
    const char* buffer = At<const char*>(state, kStateBuffer);
    const uintptr_t blend = At<uintptr_t>(state, kStateBlend);
    const uintptr_t plain = At<uintptr_t>(state, kStatePlainBlend);
    if (!buffer || !blend || !(At<int>(state, kStateFlags) & 2) || (At<int>(state, kStateHints) & 1) ||
        At<unsigned char>(state, kStatePenType) != 1 || At<void*>(state, kStateUserClip) ||
        At<uint32_t>(state, kStatePenColor) >> 24 != 0xFF || QPainter_compositionMode(painter) != 0)
        return false;
    const int format = At<int>(buffer, kBufferFormat);
    if (format != 4 && format != 6)
        return false;
    const double* m = reinterpret_cast<const double*>(state + kStateMatrix);
    if (m[0] != 1 || m[1] != 0 || m[2] != 0 || m[3] != 1 || m[6] != 0 || m[7] != 0 || m[8] != 1 ||
        !(std::abs(m[4]) < kMaxCoord) || !(std::abs(m[5]) < kMaxCoord) || m[4] != int(m[4]) || m[5] != int(m[5]))
        return false;
    g_moveX = int(m[4]);
    g_moveY = int(m[5]);
    g_device = g_keep = At<CurveRect>(At<const char*>(engine, kEnginePrivate), kDeviceRect);
    if (blend != plain)
    {
        const char* clip = At<const char*>(state, kStatePenClip);
        if (blend != g_curveQt + kBlendClipRect || !clip)
            return false; // clipped to some odd shape
        const CurveRect r = At<CurveRect>(clip, kClipRect);
        g_keep = {(std::max)(g_keep.x1, r.x1), (std::max)(g_keep.y1, r.y1), (std::min)(g_keep.x2, r.x2),
                  (std::min)(g_keep.y2, r.y2)};
    }
    if (g_device.x1 < 0 || g_device.y1 < 0 || g_device.x2 > kMaxCoord || g_device.y2 > kMaxCoord)
        return false;
    g_bits = At<char*>(buffer, kBufferBits);
    g_pitch = At<int>(buffer, kBufferPitch);
    return g_bits != nullptr;
}

static void PutPixel(int x, int y, uint32_t color)
{
    if (x >= g_keep.x1 && x <= g_keep.x2 && y >= g_keep.y1 && y <= g_keep.y2)
        reinterpret_cast<uint32_t*>(g_bits + y * g_pitch)[x] = color;
}

// Qt's drawLine for whole pixel ends and a square cap, false = it has to cut the line first, that's float math we leave to it
static bool WalkLine(const CurveLine& line, uint32_t color)
{
    if (line.x1 < -kMaxCoord || line.x1 > kMaxCoord || line.x2 < -kMaxCoord || line.x2 > kMaxCoord ||
        line.y1 < -kMaxCoord || line.y1 > kMaxCoord || line.y2 < -kMaxCoord || line.y2 > kMaxCoord)
        return false;
    int x1 = line.x1 + g_moveX, y1 = line.y1 + g_moveY, x2 = line.x2 + g_moveX, y2 = line.y2 + g_moveY;
    const int left = g_device.x1 - 1, top = g_device.y1 - 1, right = g_device.x2 + 2, bottom = g_device.y2 + 2;
    if ((std::max)(x1, x2) <= left || (std::min)(x1, x2) >= right || (std::max)(y1, y2) <= top || (std::min)(y1, y2) >= bottom)
        return true; // all of it is outside
    if ((std::min)(x1, x2) < left || (std::max)(x1, x2) > right || (std::min)(y1, y2) < top || (std::max)(y1, y2) > bottom)
        return false;

    const int dx = std::abs(x2 - x1), dy = std::abs(y2 - y1);
    if (dx < dy)
    {
        if (y1 > y2)
        {
            std::swap(x1, x2);
            std::swap(y1, y2);
        }
        // 26.6 ends and a 16.16 step, the cap moves the start half a pixel back
        const int step = int(int64_t(x2 - x1) * 64 * 65536 / ((y2 - y1) * 64));
        int x = ((x1 * 64 + 32) << 10) - (step >> 1) + ((32 * step) >> 6);
        for (int y = y1; y <= y2; ++y, x += step)
            PutPixel(x >> 16, y, color);
    }
    else if (dx) // no length = Qt draws nothing
    {
        if (x1 > x2)
        {
            std::swap(x1, x2);
            std::swap(y1, y2);
        }
        const int step = int(int64_t(y2 - y1) * 64 * 65536 / ((x2 - x1) * 64));
        int y = ((y1 * 64 + 32) << 10) - (step >> 1) + ((32 * step) >> 6);
        for (int x = x1; x <= x2; ++x, y += step)
            PutPixel(x, y >> 16, color);
    }
    return true;
}

static void __fastcall hkDrawLines(void* painter, void* /*edx*/, const CurveLine* lines, int count)
{
    if (!painter || painter != g_curvePainter || g_curveTarget == CurveTarget::Qts)
    {
        oDrawLines(painter, lines, count);
        return;
    }
    if (g_curveTarget == CurveTarget::Unknown)
    {
        oDrawLines(painter, lines, count);
        g_curveTarget = ReadCurveTarget(painter) ? CurveTarget::Ours : CurveTarget::Qts;
        return;
    }
    CurveColor c = {};
    QPen_color(QPainter_pen(painter), &c);
    if (c.spec != 1 || c.a != 0xFFFF)
    {
        oDrawLines(painter, lines, count);
        return;
    }
    const uint32_t color = 0xFF000000u | uint32_t(c.r >> 8) << 16 | uint32_t(c.g >> 8) << 8 | uint32_t(c.b >> 8);
    for (int i = 0; i < count; ++i)
        if (!WalkLine(lines[i], color))
            oDrawLines(painter, lines + i, 1);
}

static void __fastcall hkDrawCurves(void* view, void* /*edx*/, void* painter)
{
    g_curvePainter = Opt::fastMotionCurves ? painter : nullptr;
    g_curveTarget = CurveTarget::Unknown;
    g_drawCurvesHook.thiscall<void>(view, painter);
    g_curvePainter = nullptr;
}

static bool FindCurveQt()
{
    HMODULE qtGui = GetModuleHandleA("QtGui4.dll");
    if (!qtGui)
        return false;
    g_curveQt = reinterpret_cast<uintptr_t>(qtGui);
    QPainter_pen = reinterpret_cast<fnPainterPen>(GetProcAddress(qtGui, "?pen@QPainter@@QBEABVQPen@@XZ"));
    QPen_color = reinterpret_cast<fnPenColor>(GetProcAddress(qtGui, "?color@QPen@@QBE?AVQColor@@XZ"));
    QPainter_compositionMode = reinterpret_cast<fnCompositionMode>(
        GetProcAddress(qtGui, "?compositionMode@QPainter@@QBE?AW4CompositionMode@1@XZ"));
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(qtGui);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(g_curveQt + dos->e_lfanew);
    // the per line call in raster drawLines, and the rect cut in the clipped blend
    static const unsigned char kPerLine[] = {0x83, 0xC6, 0x10, 0x4F, 0x75, 0xA9};
    static const unsigned char kCut[] = {0x8B, 0x46, 0x68, 0x57, 0x8B, 0x7D, 0x0C, 0x51, 0x83, 0xC0, 0x24};
    return QPainter_pen && QPen_color && QPainter_compositionMode && nt->OptionalHeader.SizeOfImage == kQtImageSize &&
           std::memcmp(reinterpret_cast<void*>(g_curveQt + kRasterDrawLines + 0x134), kPerLine, sizeof(kPerLine)) == 0 &&
           std::memcmp(reinterpret_cast<void*>(g_curveQt + kBlendClipRect + 0xA), kCut, sizeof(kCut)) == 0;
}

bool InstallMotionCurves()
{
    // push ebp; mov ebp,esp; sub esp,68h; push ebx; mov [ebp-4],ecx; call
    static const unsigned char kPrologue[] = {0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x68, 0x53, 0x89, 0x4D, 0xFC, 0xE8};
    void** slot = reinterpret_cast<void**>(ifm_base + kDrawLinesImport);
    HMODULE qtGui = GetModuleHandleA("QtGui4.dll");
    if (!FindCurveQt() || std::memcmp(reinterpret_cast<void*>(ifm_base + kDrawCurves), kPrologue, sizeof(kPrologue)) != 0 ||
        *slot != reinterpret_cast<void*>(GetProcAddress(qtGui, "?drawLines@QPainter@@QAEXPBVQLine@@H@Z")))
    {
        LOG("fast motion editor curves: ifm.dll / Qt doesn't match, not installed\n");
        return false;
    }
    oDrawLines = reinterpret_cast<fnDrawLines>(*slot);
    g_drawCurvesHook = safetyhook::create_inline(reinterpret_cast<void*>(ifm_base + kDrawCurves), reinterpret_cast<void*>(&hkDrawCurves));
    if (!g_drawCurvesHook)
    {
        LOG("fast motion editor curves: hooking failed, not installed\n");
        return false;
    }
    atexit([] { ForgetIfTargetUnloaded(g_drawCurvesHook); });
    LOG("fast motion editor curves installed\n");
    return true;
}

void RefreshMotionCurvesHooks()
{
    if (!g_drawCurvesHook)
        return;
    Switch(g_drawCurvesHook, Opt::fastMotionCurves);
    if (g_importOurs == Opt::fastMotionCurves)
        return;
    void* fn = Opt::fastMotionCurves ? reinterpret_cast<void*>(&hkDrawLines) : reinterpret_cast<void*>(oDrawLines);
    Patch::WriteBytes(reinterpret_cast<void*>(ifm_base + kDrawLinesImport), &fn, sizeof(fn));
    g_importOurs = Opt::fastMotionCurves;
}
// -----------------------------------------------------------------------------
