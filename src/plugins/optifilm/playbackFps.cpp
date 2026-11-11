#include <windows.h>
#include <cstdint>
#include <cstring>
#include "plugin.h"
#include <TrampolineHook.h>
#include "playbackFps.h"
#include "liveOptions.h"

// ------------------ Handle the playback Avg FPS counter ------------------
// SFM's own fps number is frame time based and jumps all over the place
// so we count the frames SFM actually renders (RenderInteractiveFrame) while playback is on, average since play started
// pausing resets it, the Optifilm menu script puts the label in front of "[ Mem:" and reads Optifilm_GetAvgFps

extern uintptr_t ifm_base;

namespace {

constexpr uintptr_t kRenderInteractiveFrame = 0x2B23C0;
constexpr uintptr_t kSfmTool                = 0xF32568; // global, +836 = CMovieDoc*
constexpr uint32_t  kToolDoc                = 836;
constexpr uint32_t  kDocPaused              = 1692;     // bool, what Toggle Play flips, set while paused
constexpr uint32_t  kDocMovieLayoff         = 552;      // bool, movie / image sequence export (StartLayoff -> CMovieDoc::EndLayoff)
constexpr uint32_t  kDocPosterLayoff        = 1064;     // bool, poster render (set at start, cleared on finish / cancel)

using fnRenderFrame = char(__thiscall*)(void* doc);
fnRenderFrame  oRenderFrame = nullptr;
TrampolineHook g_hook;

LARGE_INTEGER g_freq    = {};
double        g_first   = 0.0, g_last = 0.0;
uint32_t      g_frames  = 0; // frames rendered since play started

double Now()
{
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return double(t.QuadPart) / double(g_freq.QuadPart);
}

uintptr_t Doc()
{
    const uintptr_t tool = *reinterpret_cast<uintptr_t*>(ifm_base + kSfmTool);
    return tool ? *reinterpret_cast<uintptr_t*>(tool + kToolDoc) : 0;
}

bool SfmPlayingImpl()
{
    const uintptr_t doc = Doc();
    return doc && !*reinterpret_cast<bool*>(doc + kDocPaused);
}

char __fastcall hkRenderFrame(void* doc, void* /*edx*/)
{
    const char result = oRenderFrame(doc);
    if (!SfmPlayingImpl())
    {
        g_frames = 0;
        return result;
    }
    const double now = Now();
    if (!g_frames)
        g_first = now;
    g_last = now;
    ++g_frames;
    return result;
}

} // namespace

bool SfmPlaying()
{
    return SfmPlayingImpl();
}

bool SfmExporting()
{
    const uintptr_t doc = Doc();
    return doc && (*reinterpret_cast<bool*>(doc + kDocMovieLayoff) || *reinterpret_cast<bool*>(doc + kDocPosterLayoff));
}

// -1 = not playing / not enough frames yet
extern "C" __declspec(dllexport) double Optifilm_GetAvgFps()
{
    if (!SfmPlayingImpl())
    {
        g_frames = 0;
        return -1.0;
    }
    if (g_frames < 2 || g_last <= g_first)
        return -1.0;
    return (g_frames - 1) / (g_last - g_first);
}

bool InstallPlaybackFps()
{
    static const unsigned char kPrologue[] = {0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x20}; // sub esp,20h
    if (std::memcmp(reinterpret_cast<void*>(ifm_base + kRenderInteractiveFrame), kPrologue, sizeof(kPrologue)) != 0)
    {
        LOG("avg fps counter: ifm.dll doesn't match, not installed\n");
        return false;
    }
    QueryPerformanceFrequency(&g_freq);
    if (!g_hook.Install(ifm_base + kRenderInteractiveFrame, (void*)&hkRenderFrame, sizeof(kPrologue)))
        return false;
    oRenderFrame = g_hook.GetOriginal<fnRenderFrame>();
    LOG("avg fps counter installed\n");
    return true;
}

// SfmPlaying / SfmExporting read the document directly, they don't need this hook
void RefreshPlaybackFpsHook()
{
    if (Opt::avgFpsCounter != g_hook.IsEnabled())
        g_frames = 0; // frames missed while it was off, start the average over
    if (Opt::avgFpsCounter)
        g_hook.Enable();
    else
        g_hook.Disable();
}
// -----------------------------------------------------------------------------
