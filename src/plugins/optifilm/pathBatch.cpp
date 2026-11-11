#include <windows.h>
#include <cstdint>
#include <cstring>
#include <cmath>
#include <vector>
#include "plugin.h"
#include <TrampolineHook.h>
#include "hookSwitch.h"
#include "pathBatch.h"
#include "liveOptions.h"

// ------------------ Handle batching the motion path drawing (opt9) ------------------
// SFM draws every ring and line of the motion path as its own draw call, thousands per frame on long paths
// so we collect them and draw all lines + all rings in a couple of meshes at the end instead
// same vertices/colors, only difference is lines sit under the rings now

extern uintptr_t ifm_base;

namespace {

constexpr uintptr_t kDrawSamplesList = 0x2FF9C0;
constexpr uintptr_t kRenderAnnulus   = 0x2DFB40;
constexpr uintptr_t kRenderLine      = 0x2DF860;
constexpr uintptr_t kMatSysRings     = 0xF4C774; // IMaterialSystem* the ring code uses
constexpr uintptr_t kMatSysLines     = 0xF4C778; // ... and the line code
constexpr uintptr_t kVertexColorMat  = 0xF32B68; // IMaterial* both bind

// IMaterialSystem / IMatRenderContext / IMesh vtable slots
constexpr int kGetRenderContext = 0x19C / 4;
constexpr int kBeginRender      = 0x8 / 4;
constexpr int kEndRender        = 0xC / 4;
constexpr int kRelease          = 0x4 / 4;
constexpr int kGetDynamicMesh   = 0xE4 / 4;
constexpr int kSetPrimitiveType = 0x28 / 4;
constexpr int kLockMesh         = 0x44 / 4;
constexpr int kUnlockMesh       = 0x50 / 4;
constexpr int kDraw             = 0x30 / 4;
constexpr int kPrimLines = 1, kPrimTriangles = 2;

// MeshDesc_t dword indices
constexpr int kDescPosSize = 0, kDescColorSize = 4, kDescTex0Size = 6;
constexpr int kDescPos = 21, kDescColor = 25, kDescTex0 = 27;
constexpr int kDescFirstVertex = 39, kDescIndices = 41, kDescIndexSize = 44;

constexpr int kMaxChunkVerts   = 4096;
constexpr int kMaxChunkIndices = 12288;

using fnDrawSamplesList = void(__fastcall*)(void* self, void* edx, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t,
                                            uint32_t, uint32_t, uint32_t);
using fnRenderAnnulus   = int(__cdecl*)(float x, float y, float r1, float r2, float deg0, float deg1, int segments,
                                      unsigned char* c1, unsigned char* c2, float z);
using fnRenderLine = int(__cdecl*)(float x1, float y1, float z1, float x2, float y2, float z2, unsigned char* color);

fnDrawSamplesList oDrawSamplesList = nullptr;
fnRenderAnnulus   oRenderAnnulus   = nullptr;
fnRenderLine      oRenderLine      = nullptr;
TrampolineHook    g_drawHook, g_annulusHook, g_lineHook;

struct Ring
{
    float         x, y, r1, r2, deg0, deg1, z;
    int           segments;
    unsigned char c1[4], c2[4];
};
struct Line
{
    float         x1, y1, z1, x2, y2, z2;
    unsigned char color[4];
};

bool              g_collecting = false;
std::vector<Ring> g_rings;
std::vector<Line> g_lines;
uint32_t          g_flushes = 0;

template <typename R, typename... A>
R VCall(void* obj, int slot, A... args)
{
    using Fn = R(__thiscall*)(void*, A...);
    return (*reinterpret_cast<Fn**>(obj))[slot](obj, args...);
}

uint32_t PackColor(const unsigned char* c)
{
    return uint32_t(c[3]) << 24 | uint32_t(c[0]) << 16 | uint32_t(c[1]) << 8 | uint32_t(c[2]);
}

// one locked dynamic mesh chunk
struct Chunk
{
    uint32_t desc[128] = {};
    char *   pos = nullptr, *color = nullptr, *tex = nullptr;
    uint16_t* indices = nullptr;
    int      posStride = 0, colorStride = 0, texStride = 0, indexStride = 0;
    int      first = 0, verts = 0, nIndices = 0;

    bool Init()
    {
        pos         = reinterpret_cast<char*>(desc[kDescPos]);
        color       = reinterpret_cast<char*>(desc[kDescColor]);
        tex         = reinterpret_cast<char*>(desc[kDescTex0]);
        indices     = reinterpret_cast<uint16_t*>(desc[kDescIndices]);
        posStride   = static_cast<int>(desc[kDescPosSize]);
        colorStride = static_cast<int>(desc[kDescColorSize]);
        texStride   = static_cast<int>(desc[kDescTex0Size]);
        indexStride = static_cast<int>(desc[kDescIndexSize]);
        first       = static_cast<int>(desc[kDescFirstVertex]);
        return pos && color && indices && posStride >= 12 && colorStride >= 4 && indexStride > 0;
    }
    void Vertex(float x, float y, float z, uint32_t rgba)
    {
        float* p = reinterpret_cast<float*>(pos + verts * posStride);
        p[0] = x;
        p[1] = y;
        p[2] = z;
        *reinterpret_cast<uint32_t*>(color + verts * colorStride) = rgba;
        if (tex && texStride >= 8)
        {
            float* t = reinterpret_cast<float*>(tex + verts * texStride);
            t[0] = t[1] = 0.0f;
        }
        ++verts;
    }
    void Index(int local) { indices[(nIndices++) * indexStride] = static_cast<uint16_t>(first + local); }
};

// draws items in chunks, returns how many got drawn
template <typename SizeFn, typename EmitFn>
size_t DrawBatched(uintptr_t matSysVar, int primType, size_t count, SizeFn sizeOf, EmitFn emit)
{
    void* matSys   = *reinterpret_cast<void**>(ifm_base + matSysVar);
    void* material = *reinterpret_cast<void**>(ifm_base + kVertexColorMat);
    if (!matSys || !count)
        return 0;
    void* ctx = VCall<void*>(matSys, kGetRenderContext);
    if (!ctx)
        return 0;
    VCall<void>(ctx, kBeginRender);

    size_t done = 0;
    while (done < count)
    {
        // items that fit this chunk
        int    verts = 0, indices = 0;
        size_t end   = done;
        while (end < count)
        {
            const auto [v, i] = sizeOf(end);
            if (end > done && (verts + v > kMaxChunkVerts || indices + i > kMaxChunkIndices))
                break;
            verts += v;
            indices += i;
            ++end;
        }
        void* mesh = VCall<void*>(ctx, kGetDynamicMesh, 1, static_cast<void*>(nullptr), static_cast<void*>(nullptr),
                                  material);
        if (!mesh)
            break;
        VCall<void>(mesh, kSetPrimitiveType, primType);
        Chunk c;
        VCall<void>(mesh, kLockMesh, verts, indices, static_cast<void*>(c.desc));
        if (!c.Init())
        {
            VCall<void>(mesh, kUnlockMesh, 0, 0, static_cast<void*>(c.desc));
            break;
        }
        for (size_t i = done; i < end; ++i)
            emit(c, i);
        VCall<void>(mesh, kUnlockMesh, c.verts, c.nIndices, static_cast<void*>(c.desc));
        VCall<void>(mesh, kDraw, -1, 0);
        ++g_flushes;
        done = end;
    }

    VCall<void>(ctx, kEndRender);
    VCall<int>(ctx, kRelease);
    return done;
}

// cache cos/sin for the ring vertices, only a couple combos ever get used
const float* UnitCircle(float deg0, float deg1, int segments)
{
    struct Entry
    {
        float              deg0, deg1;
        int                segments;
        std::vector<float> cs; // cos, sin pairs
    };
    static std::vector<Entry> cache;
    for (const Entry& e : cache)
        if (e.deg0 == deg0 && e.deg1 == deg1 && e.segments == segments)
            return e.cs.data();
    if (cache.size() >= 16)
        cache.erase(cache.begin());
    Entry       e{deg0, deg1, segments};
    const float k     = 0.017453292f;
    const float start = deg0 * k;
    const float step  = ((deg1 - deg0) * k) / static_cast<float>(segments);
    for (int s = 0; s <= segments; ++s)
    {
        const float angle = static_cast<float>(s) * step + start;
        e.cs.push_back(static_cast<float>(std::cos(static_cast<double>(angle))));
        e.cs.push_back(static_cast<float>(std::sin(static_cast<double>(angle))));
    }
    cache.push_back(std::move(e));
    return cache.back().cs.data();
}

void Flush()
{
    const size_t linesDone = DrawBatched(
        kMatSysLines, kPrimLines, g_lines.size(), [](size_t) { return std::pair<int, int>(2, 2); },
        [](Chunk& c, size_t i) {
            const Line&    l    = g_lines[i];
            const uint32_t rgba = PackColor(l.color);
            const int      base = c.verts;
            c.Vertex(l.x1, l.y1, l.z1, rgba);
            c.Vertex(l.x2, l.y2, l.z2, rgba);
            c.Index(base);
            c.Index(base + 1);
        });
    for (size_t i = linesDone; i < g_lines.size(); ++i) // fallback, SFM draws them
    {
        Line& l = g_lines[i];
        oRenderLine(l.x1, l.y1, l.z1, l.x2, l.y2, l.z2, l.color);
    }

    const size_t ringsDone = DrawBatched(
        kMatSysRings, kPrimTriangles, g_rings.size(),
        [](size_t i) {
            const int n = g_rings[i].segments;
            return std::pair<int, int>(2 * n + 2, 6 * n);
        },
        [](Chunk& c, size_t i) {
            // same ring SFM makes, written out as triangles
            const Ring&    r    = g_rings[i];
            const uint32_t c1   = PackColor(r.c1);
            const uint32_t c2   = PackColor(r.c2);
            const float*   unit = UnitCircle(r.deg0, r.deg1, r.segments);
            const int      base = c.verts;
            for (int s = 0; s <= r.segments; ++s)
            {
                const float cs = unit[2 * s], sn = unit[2 * s + 1];
                c.Vertex(cs * r.r1 + r.x, sn * r.r1 + r.y, r.z, c1);
                c.Vertex(cs * r.r2 + r.x, sn * r.r2 + r.y, r.z, c2);
            }
            for (int t = 0; t < 2 * r.segments; ++t)
            {
                if (t & 1)
                {
                    c.Index(base + t + 1);
                    c.Index(base + t);
                }
                else
                {
                    c.Index(base + t);
                    c.Index(base + t + 1);
                }
                c.Index(base + t + 2);
            }
        });
    for (size_t i = ringsDone; i < g_rings.size(); ++i)
    {
        Ring& r = g_rings[i];
        oRenderAnnulus(r.x, r.y, r.r1, r.r2, r.deg0, r.deg1, r.segments, r.c1, r.c2, r.z);
    }

    //static int reported = 0;
    //if (reported < 3 && (g_lines.size() || g_rings.size()))
    //{
    //    ++reported;
    //    LOG("motion path batching: %zu lines + %zu rings drawn in %u draw calls (fallback: %zu lines, %zu rings)\n",
    //        g_lines.size(), g_rings.size(), g_flushes, g_lines.size() - linesDone, g_rings.size() - ringsDone);
    //}
    g_flushes = 0;
    g_lines.clear();
    g_rings.clear();
}

int __cdecl hkRenderAnnulus(float x, float y, float r1, float r2, float deg0, float deg1, int segments,
                            unsigned char* c1, unsigned char* c2, float z)
{
    if (!g_collecting || segments <= 0 || segments > 256 || !c1 || !c2)
        return oRenderAnnulus(x, y, r1, r2, deg0, deg1, segments, c1, c2, z);
    Ring r{x, y, r1, r2, deg0, deg1, z, segments};
    std::memcpy(r.c1, c1, 4);
    std::memcpy(r.c2, c2, 4);
    g_rings.push_back(r);
    return 0;
}

int __cdecl hkRenderLine(float x1, float y1, float z1, float x2, float y2, float z2, unsigned char* color)
{
    if (!g_collecting || !color)
        return oRenderLine(x1, y1, z1, x2, y2, z2, color);
    Line l{x1, y1, z1, x2, y2, z2};
    std::memcpy(l.color, color, 4);
    g_lines.push_back(l);
    return 0;
}

void __fastcall hkDrawSamplesList(void* self, void* edx, uint32_t a2, uint32_t a3, uint32_t a4, uint32_t a5,
                                  uint32_t a6, uint32_t a7, uint32_t a8, uint32_t a9)
{
    if (g_collecting || !Opt::batchMotionPath) // collecting shouldnt happen
        return oDrawSamplesList(self, edx, a2, a3, a4, a5, a6, a7, a8, a9);
    g_collecting = true;
    oDrawSamplesList(self, edx, a2, a3, a4, a5, a6, a7, a8, a9);
    g_collecting = false;
    Flush();
}

bool PrologueIs(uintptr_t rva, uint32_t frameSize)
{
    // push ebp; mov ebp,esp; sub esp,imm32
    unsigned char expect[9] = {0x55, 0x8B, 0xEC, 0x81, 0xEC};
    std::memcpy(expect + 5, &frameSize, 4);
    return std::memcmp(reinterpret_cast<void*>(ifm_base + rva), expect, sizeof(expect)) == 0;
}

} // namespace

bool InstallMotionPathBatching()
{
    if (!PrologueIs(kDrawSamplesList, 0x188) || !PrologueIs(kRenderAnnulus, 0x210) || !PrologueIs(kRenderLine, 0x1F0))
    {
        LOG("motion path batching: ifm.dll doesn't match, not installed\n");
        return false;
    }
    g_rings.reserve(4096);
    g_lines.reserve(4096);
    if (!g_annulusHook.Install(ifm_base + kRenderAnnulus, (void*)&hkRenderAnnulus, 9))
        return false;
    oRenderAnnulus = g_annulusHook.GetOriginal<fnRenderAnnulus>();
    if (!g_lineHook.Install(ifm_base + kRenderLine, (void*)&hkRenderLine, 9))
    {
        g_annulusHook.Remove();
        return false;
    }
    oRenderLine = g_lineHook.GetOriginal<fnRenderLine>();
    if (!g_drawHook.Install(ifm_base + kDrawSamplesList, (void*)&hkDrawSamplesList, 9))
    {
        g_lineHook.Remove();
        g_annulusHook.Remove();
        return false;
    }
    oDrawSamplesList = g_drawHook.GetOriginal<fnDrawSamplesList>();
    LOG("motion path batching installed\n");
    return true;
}
// -----------------------------------------------------------------------------


// ------------------ Handle capping the motion path pulse repaint (opt11) ------------------
// SFM repaints the viewport nonstop while a motion path is shown just to animate the pulse
// patched that update call to wait 1/hz after the last paint, playback frames come sooner so they never double paint
namespace {

constexpr uintptr_t kPulseUpdateCall = 0x1AB664;

using fnWidgetUpdate = void(__thiscall*)(void* widget);
using fnGuard        = void(__cdecl*)(void** ptr);
fnWidgetUpdate QWidget_update = nullptr;
fnGuard        addGuard = nullptr, removeGuard = nullptr;
void*          g_pulseView     = nullptr; // guarded, Qt nulls it if the widget dies
HWND           g_pulseWnd      = nullptr;
bool           g_pulseArmed    = false;
CallPatch      g_pulsePatch;

LRESULT CALLBACK PulseWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    if (msg == WM_TIMER)
    {
        KillTimer(hwnd, 1);
        g_pulseArmed = false;
        if (g_pulseView)
            QWidget_update(g_pulseView);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void __fastcall PulseUpdate(void* view)
{
    if (!Opt::pathPulseLimit)
    {
        QWidget_update(view);
        return;
    }
    if (view != g_pulseView)
    {
        if (g_pulseView)
            removeGuard(&g_pulseView);
        g_pulseView = view;
        addGuard(&g_pulseView);
    }
    if (!g_pulseWnd)
    {
        WNDCLASSW wc     = {};
        wc.lpfnWndProc   = PulseWndProc;
        wc.hInstance     = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"optifilm_pathPulse";
        RegisterClassW(&wc);
        g_pulseWnd = CreateWindowExW(0, wc.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, wc.hInstance,
                                     nullptr);
    }
    // already waiting = nothing to do, re-setting it every paint was just extra window manager calls
    if (g_pulseArmed)
        return;
    const UINT interval = 1000 / (Opt::pathPulseHz > 0 ? Opt::pathPulseHz : 30);
    if (g_pulseWnd && SetTimer(g_pulseWnd, 1, interval, nullptr))
        g_pulseArmed = true;
    else
        QWidget_update(view); // no timer, do what SFM does
}

} // namespace

bool InstallMotionPathPulseLimit()
{
    HMODULE qtGui  = GetModuleHandleA("QtGui4.dll");
    HMODULE qtCore = GetModuleHandleA("QtCore4.dll");
    if (!qtGui || !qtCore)
        return false;
    QWidget_update = reinterpret_cast<fnWidgetUpdate>(GetProcAddress(qtGui, "?update@QWidget@@QAEXXZ"));
    addGuard       = reinterpret_cast<fnGuard>(GetProcAddress(qtCore, "?addGuard@QMetaObject@@SAXPAPAVQObject@@@Z"));
    removeGuard = reinterpret_cast<fnGuard>(GetProcAddress(qtCore, "?removeGuard@QMetaObject@@SAXPAPAVQObject@@@Z"));
    if (!QWidget_update || !addGuard || !removeGuard)
        return false;

    // make sure its exactly call [QWidget::update]
    unsigned char* site = reinterpret_cast<unsigned char*>(ifm_base + kPulseUpdateCall);
    void**         slot = *reinterpret_cast<void***>(site + 2);
    if (site[0] != 0xFF || site[1] != 0x15 || IsBadReadPtr(slot, 4) || *slot != reinterpret_cast<void*>(QWidget_update))
    {
        LOG("motion path repaint limit: ifm.dll doesn't match, not installed\n");
        return false;
    }
    g_pulsePatch.Init(site, reinterpret_cast<void*>(&PulseUpdate)); // call PulseUpdate; nop, while the option is on
    LOG("motion path repaint limit installed\n");
    return true;
}

// main thread, never in the middle of a draw, an armed pulse timer still repaints once after it's off
void RefreshPathBatchHooks()
{
    Switch(g_drawHook, Opt::batchMotionPath);
    Switch(g_annulusHook, Opt::batchMotionPath);
    Switch(g_lineHook, Opt::batchMotionPath);
    g_pulsePatch.Set(Opt::pathPulseLimit);
}
// -----------------------------------------------------------------------------
