#include <windows.h>
#include <cstdint>
#include <cstring>
#include "safetyhook.hpp"
#include "hookLifetime.h"
#include "plugin.h"
#include "hookSwitch.h"
#include "liveOptions.h"
#include "volumetricCutFix.h"
#include "volumetricSinglePass.h"

// ------------------ Handle the volumetric flash on a shot cut (volumetricCutFix) ------------------
// native SFM bug: across a cut the previous shot's light lives on in the engine for ~6 renders before it's destroyed.
// the client stops projecting it (no scene lighting), but CShadowMgr::DrawVolumetrics walks every flashlight that
// still exists, so its frozen volumetric gets drawn on top of the new shot's copy of the light.
// renders take several samples per frame, so the first frame of the new shot comes out brighter
// fix: DrawVolumetrics only draws lights ProjectFlashlight was called for since the last batch of projections

constexpr uintptr_t kDrawVolumetrics = 0x1062F0; // engine.dll RVA, CShadowMgr::DrawVolumetrics()
constexpr uintptr_t kProjectFlashlight = 0x10CF30; // CShadowMgr::ProjectFlashlight(shadow, worldToShadow, nLeaves, leafList)

// CShadowMgr layout (engine.dll)
constexpr uint32_t kShadows = 28; // shadow array, 336 bytes each, +220 = its flashlight index
constexpr uint32_t kLights = 82340; // flashlight array, 864 bytes each, +624 = volumetric, +850 = next
constexpr uint32_t kFirstLight = 82352; // WORD, list head

// volumetricFast, same light: +636 = slices, SFM always asks for 64. its shader evens out the brightness by itself
constexpr uint32_t kSlices = 636;
constexpr uintptr_t kUpdateSpotlight = 0x29E030; // ifm.dll RVA, CMovieDoc::UpdateSpotlight(time, sample, samples)

constexpr int kMaxLights = 1024;

static SafetyHookInline g_drawHook, g_projectHook, g_spotlightHook;
static int g_samples = 1; // motion blur / depth of field samples of the picture being made
static uint32_t g_stamp[kMaxLights] = {}; // projection batch each light was last projected in
static uint32_t g_batch = 0; // current projection batch, 0 = nothing projected yet (don't filter)
static bool g_drawnSince = true; // a DrawVolumetrics ran since the last projection, next projection starts a batch

static void __fastcall hkProjectFlashlight(uintptr_t self, void* edx, uint16_t shadow, void* a3, int a4, int a5)
{
    if (g_drawnSince)
    {
        ++g_batch;
        g_drawnSince = false;
    }
    if (shadow != 0xFFFF)
    {
        const uint16_t light = *reinterpret_cast<uint16_t*>(*reinterpret_cast<uintptr_t*>(self + kShadows) + 336u * shadow + 220);
        if (light < kMaxLights)
            g_stamp[light] = g_batch;
    }
    g_projectHook.thiscall<void>(reinterpret_cast<void*>(self), shadow, a3, a4, a5);
}

// how many samples this picture gets, SFM calls it once per sample
static void __fastcall hkUpdateSpotlight(uintptr_t self, void* edx, int time, int sample, int samples)
{
    g_samples = samples;
    g_spotlightHook.thiscall<void>(reinterpret_cast<void*>(self), time, sample, samples);
}

// volumetricFast: every sample gets its own slice positions from SFM (planeOffset, evenly spread over one slice gap), so with
// many samples each one can do with fewer slices. 512 a picture at least, never more than SFM's 64 per sample
// SFM itself builds the slices further apart then, offset included, so there's nothing to hand to the render thread
static int SlicesPerSample()
{
    return g_samples >= 16 ? 32 : 64; // 16 slices was no faster in a 32 sample export, and grainier
}

static void __fastcall hkDrawVolumetrics(uintptr_t self, void* edx)
{
    struct Changed
    {
        uint16_t light;
        int slices;
    };
    Changed changed[64];
    int nChanged = 0;
    if (FastVolumetrics())
    {
        const int want = SlicesPerSample();
        const uintptr_t lights = *reinterpret_cast<uintptr_t*>(self + kLights);
        for (uint16_t i = *reinterpret_cast<uint16_t*>(self + kFirstLight), n = 0; i != 0xFFFF && n < 4096 && nChanged < 64; ++n)
        {
            const uintptr_t light = lights + 864u * i;
            int& slices = *reinterpret_cast<int*>(light + kSlices);
            if (*reinterpret_cast<uint8_t*>(light + 624) && slices > 0 && slices != want)
            {
                changed[nChanged++] = {i, slices};
                slices = want;
            }
            i = *reinterpret_cast<uint16_t*>(light + 850);
        }
    }
    g_drawnSince = true;
    uint16_t hidden[64];
    uint8_t was[64];
    int nHidden = 0;
    if (Opt::volumetricCutFix && g_batch)
    {
        // a second view in the same frame sees the same batch, so it draws the same lights
        const uintptr_t lights = *reinterpret_cast<uintptr_t*>(self + kLights);
        for (uint16_t i = *reinterpret_cast<uint16_t*>(self + kFirstLight), n = 0; i != 0xFFFF && n < 4096; ++n)
        {
            uint8_t* volumetric = reinterpret_cast<uint8_t*>(lights + 864u * i + 624);
            if (*volumetric && i < kMaxLights && g_stamp[i] != g_batch && nHidden < 64)
            {
                was[nHidden] = *volumetric;
                hidden[nHidden++] = i;
                *volumetric = 0;
            }
            i = *reinterpret_cast<uint16_t*>(lights + 864u * i + 850);
        }
    }
    g_drawHook.thiscall<void>(reinterpret_cast<void*>(self));
    // put the flag back, the light's state is SFM's (an update would overwrite it anyway)
    const uintptr_t lights = *reinterpret_cast<uintptr_t*>(self + kLights);
    for (int k = 0; k < nHidden; ++k)
        *reinterpret_cast<uint8_t*>(lights + 864u * hidden[k] + 624) = was[k];
    for (int k = 0; k < nChanged; ++k)
        *reinterpret_cast<int*>(lights + 864u * changed[k].light + kSlices) = changed[k].slices;
}

void InstallVolumetricCutFix()
{
    const uintptr_t engine = reinterpret_cast<uintptr_t>(GetModuleHandleW(L"engine.dll"));
    // push ebp; mov ebp,esp; sub esp,3CCh / sub esp,84h
    static const BYTE kDrawStart[] = {0x55, 0x8B, 0xEC, 0x81, 0xEC, 0xCC, 0x03, 0x00, 0x00};
    static const BYTE kProjectStart[] = {0x55, 0x8B, 0xEC, 0x81, 0xEC, 0x84, 0x00, 0x00, 0x00};
    if (!engine || memcmp(reinterpret_cast<void*>(engine + kDrawVolumetrics), kDrawStart, sizeof(kDrawStart)) != 0 ||
        memcmp(reinterpret_cast<void*>(engine + kProjectFlashlight), kProjectStart, sizeof(kProjectStart)) != 0)
    {
        LOG("volumetric cut fix: engine.dll doesn't match, not installed\n");
        return;
    }
    g_projectHook = safetyhook::create_inline(reinterpret_cast<void*>(engine + kProjectFlashlight),
                                              reinterpret_cast<void*>(&hkProjectFlashlight));
    g_drawHook = safetyhook::create_inline(reinterpret_cast<void*>(engine + kDrawVolumetrics),
                                           reinterpret_cast<void*>(&hkDrawVolumetrics));
    const uintptr_t ifm = reinterpret_cast<uintptr_t>(GetModuleHandleW(L"ifm.dll"));
    static const BYTE kSpotlightStart[] = {0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x48, 0x53, 0x56, 0x57, 0x6A, 0x04, 0x33, 0xDB, 0x53, 0x68};
    if (ifm && memcmp(reinterpret_cast<void*>(ifm + kUpdateSpotlight), kSpotlightStart, sizeof(kSpotlightStart)) == 0)
        g_spotlightHook = safetyhook::create_inline(reinterpret_cast<void*>(ifm + kUpdateSpotlight),
                                                    reinterpret_cast<void*>(&hkUpdateSpotlight));
    else
        LOG("volumetricFast: ifm.dll doesn't match, every sample keeps SFM's 64 slices\n");
    // engine.dll is gone before these get destroyed at exit, see hookLifetime.h
    atexit([] {
        ForgetIfTargetUnloaded(g_projectHook);
        ForgetIfTargetUnloaded(g_drawHook);
        ForgetIfTargetUnloaded(g_spotlightHook);
    });
    LOG("volumetric cut fix %s\n", g_drawHook && g_projectHook ? "installed" : "failed");
    RefreshVolumetricCutFixHooks();
}

void RefreshVolumetricCutFixHooks()
{
    // both or neither, the batch tracking has to see every projection while the filter is on
    if (Opt::volumetricCutFix && !g_projectHook.enabled())
    {
        g_batch = 0; // stale stamps from before, start fresh
        g_drawnSince = true;
    }
    Switch(g_projectHook, Opt::volumetricCutFix);
    const bool fast = (Opt::volumetricFast || Opt::volumetricFastExport) && Opt::volumetricSinglePass;
    Switch(g_drawHook, Opt::volumetricCutFix || fast);
    if (!fast)
        g_samples = 1;
    Switch(g_spotlightHook, fast);
}
// -----------------------------------------------------------------------------
