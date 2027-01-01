#include <windows.h>
#include <cstdint>
#include <cstring>
#include <utility>
#include "safetyhook.hpp"
#include "hookLifetime.h"
#include "plugin.h"
#include "hookSwitch.h"
#include "liveOptions.h"
#include "multicoreRender.h"
#include "multicoreMaterials.h"
#include "optifilmTier1.h"
#include "playbackFps.h"

// ------------------ Handle drawing the viewport on a second core (multicoreViewport) ------------------
// source can record a frame's draw calls on the main thread and send them to the GPU from another one (mat_queue_mode 2)
// all of it is still in SFM, but the engine only allows it at the end of a map load and not when the tools are running,
// so the cvar alone never did anything. launcher.dll also sets mat_queue_mode 0 on every start
// we do what the engine does in a normal game: cvar to 2, then Host_AllowQueuedMaterialSystem(true)
// everything that draws or touches the D3D device now runs on that second thread, our own device hooks too

constexpr uintptr_t kAfterMapLoad = 0x7B0C7; // engine.dll, right after the "not in tools mode" block at the end of a map load
constexpr uintptr_t kAllowQueued = 0x17F840; // engine.dll Host_AllowQueuedMaterialSystem(bool), cdecl
constexpr uintptr_t kClientState = 0x832D0; // engine.dll, returns the client state, +96 = 6 once a map is loaded
constexpr uintptr_t kMaterialSystem = 0x694180; // engine.dll, g_pMaterialSystem
constexpr uintptr_t kQueueModeVar = 0x105CDC; // materialsystem.dll, mat_queue_mode's ConVar*, +48 = its int value
constexpr uint32_t kRunningMode = 10692; // CMaterialSystem, the mode the last frame really used (0 = one thread, 2 = two)

constexpr uint32_t kQueueIndex = 10688; // CMaterialSystem, which of the 2 queued contexts the main thread is filling
constexpr uint32_t kQueuedContexts = 9368; // the 2 queued contexts, 660 bytes each, +476 = the list of queued calls
constexpr uint32_t kJob = 10936; // CMaterialSystem, the frame the second thread is drawing
constexpr uintptr_t kWaitForJob = 0xE780; // materialsystem.dll, thiscall(job, ms), returns right away when it's done
constexpr uintptr_t kForceSingle = 0xE960; // materialsystem.dll CMaterialSystem::ForceSingleThreaded(), thiscall
constexpr uintptr_t kQueueCall = 0x13ED0; // materialsystem.dll, queues object->function(int), thiscall on the list
constexpr uintptr_t kSetView = 0x286A0; // shaderapidx9.dll CShaderDeviceDx8::SetView(HWND), writes the window to +20
constexpr uintptr_t kGetWindowSize = 0x28700; // shaderapidx9.dll CShaderDeviceDx8::GetWindowSize(int&, int&)
constexpr uint32_t kViewWindow = 20; // CShaderDeviceDx8, the window the next Present goes to
constexpr uint32_t kDeviceFlags = 16; // & 2 = no size to give, same check as SFM's

static SafetyHookMid g_mapLoadHook;
static SafetyHookInline g_setViewHook, g_windowSizeHook;
static uintptr_t g_engine = 0, g_matsys = 0;
static bool g_allowed = false; // we turned it on
static unsigned g_singleThreadedExports = 0; // the save and progress dialogs can process events
static DWORD g_mainThread = 0;
static HWND g_mainView = nullptr; // last window the main thread asked for, the device gets it later

static uintptr_t MaterialSystem()
{
    return *reinterpret_cast<uintptr_t*>(g_engine + kMaterialSystem);
}

static bool QueueingHere()
{
    return GetCurrentThreadId() == g_mainThread && *reinterpret_cast<int*>(MaterialSystem() + kRunningMode) == 2;
}

// ------------------ Handle frames going to the wrong window ------------------
// a viewport paints like this: SetView(viewport), draw, swap, SetView(engine window)
// SFM queues the drawing and the swap for the second thread but SetView happens right away, so by the time the swap
// runs the window is already another one (viewport frames in the engine window and the other way around)
// SetView goes in the same queue now. the main thread still asks for the size of "its" window, so it keeps its own

static void __fastcall SetViewQueued(void* device, void* /*edx*/, HWND wnd)
{
    g_setViewHook.unsafe_thiscall<int>(device, wnd);
}

static int __fastcall hkSetView(void* device, void* /*edx*/, HWND wnd)
{
    if (GetCurrentThreadId() == g_mainThread)
        g_mainView = wnd;
    if (!QueueingHere())
        return g_setViewHook.unsafe_thiscall<int>(device, wnd);
    const uintptr_t ms = MaterialSystem();
    const uintptr_t context = ms + kQueuedContexts + 660u * *reinterpret_cast<uint32_t*>(ms + kQueueIndex);
    reinterpret_cast<int(__thiscall*)(uintptr_t, void*, void*, HWND*)>(g_matsys + kQueueCall)(
        context + 476, device, reinterpret_cast<void*>(&SetViewQueued), &wnd);
    return 0;
}

static void __fastcall hkGetWindowSize(uintptr_t device, void* /*edx*/, int* w, int* h)
{
    if (!g_mainView || !QueueingHere() || (*reinterpret_cast<BYTE*>(device + kDeviceFlags) & 2) ||
        IsIconic(*reinterpret_cast<HWND*>(device + 8)))
        return g_windowSizeHook.unsafe_thiscall<void>(device, w, h);
    RECT r = {};
    GetClientRect(g_mainView, &r);
    *w = r.right - r.left;
    *h = r.bottom - r.top;
}
// -----------------------------------------------------------------------------

// ------------------ Handle big maps and sessions crashing with multicore on ------------------
// what the second thread still has to draw is kept in 4 blocks, 2 kinds, one of each per frame in flight:
// - light and bone data of everything drawn, 2.2 MB (twice that for alien swarm, 3x for portal 2). ctf_2fort with most of
//   its props in view needs 4.1 MB, SFM gets no memory, doesn't check and crashes (engine.dll+0xD2989)
// - every vertex SFM builds itself (volumetric slices, overlays, particles, ropes...), 16 MB. a session with lots of that
//   fills it in ONE frame, CMatQueuedMesh::LockMesh (materialsystem.dll+0x22500) gives null, same story
//   (engine.dll+0x106CCD in DrawVolumetrics, +0xF0DA4 in the overlays: both dumps had the block full)
// so they get bigger ones. only address space is taken up front, memory as it gets used
// the light and bone ones are there from the start and stay, they get swapped once, the first time multicore goes on
// the vertex ones SFM frees every time it goes back to one thread and makes new ones when the second starts again, an
// export does that for every picture. in a session that has the 32 bit address space nearly full there's no room for
// 64 MB in one piece anymore by then, and for SFM not getting a block is fatal (a friend's export, 2026-12-18)
// so those are made bigger where SFM makes them, and kept instead of freed
constexpr uintptr_t kRenderData = 0x110528; // materialsystem.dll, the 2 light and bone blocks, CMemoryStack, 36 bytes each
constexpr uintptr_t kRenderDataLocks = 0x110518; // how many are still using it
constexpr uint32_t kRenderDataSize = 16 << 20; // most seen on ctf_2fort: 4.1 MB
constexpr uint32_t kVertexBlock = 0x248; // queued context, CMemoryStack of the frame's vertices (the indices one follows at +0x26C)
constexpr uintptr_t kStackInit = 0x739C0; // CMemoryStack::Init(size, commit step, first commit, align), thiscall
constexpr uintptr_t kStackTerm = 0x73AD0; // CMemoryStack::Term(), thiscall
constexpr uintptr_t kVertexInitCall = 0x2231D; // where a queued context makes its vertex block
constexpr uintptr_t kVertexTermCall = 0x212FE; // and frees it

struct MemoryStack
{
    uint8_t *next, *committed, *end, *base;
    uint32_t hasMemory, size, align, commitStep, firstCommit;
};

static MemoryStack g_keptBlocks[2]; // vertex blocks SFM freed, waiting for the next time

static int BlockSlot(const MemoryStack* block)
{
    const uintptr_t at = reinterpret_cast<uintptr_t>(block);
    for (uint32_t i = 0; i < 2; ++i)
    {
        if (at == MaterialSystem() + kQueuedContexts + 660u * i + kVertexBlock)
            return i;
    }
    return -1;
}

// what CMemoryStack::Init does, minus the fatal error when there's no room
static bool ReserveBlock(MemoryStack* block, uint32_t size, uint32_t commitStep, uint32_t align)
{
    commitStep = (commitStep + 0xFFF) & ~0xFFFu;
    size = (size + commitStep - 1) & ~(commitStep - 1);
    uint8_t* base = static_cast<uint8_t*>(VirtualAlloc(nullptr, size, MEM_RESERVE, PAGE_NOACCESS));
    if (!base)
        return false;
    *block = {base, base, base + size, base, 0, size, (align + 3) & ~3u, commitStep, 0};
    return true;
}

static bool __fastcall hkBlockInit(MemoryStack* block, void*, uint32_t size, uint32_t commitStep, uint32_t firstCommit, uint32_t align)
{
    const int slot = BlockSlot(block);
    if (slot >= 0 && g_keptBlocks[slot].base)
    {
        *block = g_keptBlocks[slot];
        block->next = block->base;
        g_keptBlocks[slot] = {};
        return true;
    }
    if (slot >= 0 && !firstCommit)
    {
        // a 32 bit SFM with a big session doesn't have much address space left, take what there is
        static bool said[2];
        for (uint32_t mb : {64u, 32u})
        {
            if (!ReserveBlock(block, mb << 20, commitStep, align))
                continue;
            if (!said[slot])
                LOG("multicore viewport: vertex block %d is %u MB\n", slot, mb);
            said[slot] = true;
            return true;
        }
        LOG("multicore viewport: no room for a bigger vertex block, SFM's own 16 MB\n");
    }
    return reinterpret_cast<bool(__thiscall*)(MemoryStack*, uint32_t, uint32_t, uint32_t, uint32_t)>(g_matsys + kStackInit)(
        block, size, commitStep, firstCommit, align);
}

static void __fastcall hkBlockTerm(MemoryStack* block)
{
    const int slot = BlockSlot(block);
    if (slot < 0 || !block->base || g_keptBlocks[slot].base || !(Opt::multicoreViewport || Opt::multicoreExport))
    {
        reinterpret_cast<void(__thiscall*)(MemoryStack*)>(g_matsys + kStackTerm)(block);
        return;
    }
    g_keptBlocks[slot] = *block;
    block->base = nullptr; // what Term leaves behind
}

// both options off: nobody's coming back for them
static void FreeKeptBlocks()
{
    for (MemoryStack& kept : g_keptBlocks)
    {
        if (kept.base)
            reinterpret_cast<void(__thiscall*)(MemoryStack*)>(g_matsys + kStackTerm)(&kept);
        kept = {};
    }
}

static bool GrowRenderData()
{
    static bool done = false;
    if (done)
        return true;
    // nothing can be in there while we swap them. one thread and no locks = empty
    if (*reinterpret_cast<int*>(MaterialSystem() + kRunningMode) != 0 || *reinterpret_cast<int*>(g_matsys + kRenderDataLocks) != 0)
        return false;
    MemoryStack* blocks = reinterpret_cast<MemoryStack*>(g_matsys + kRenderData);
    const auto term = reinterpret_cast<void(__thiscall*)(MemoryStack*)>(g_matsys + kStackTerm);
    MemoryStack bigger[2] = {};
    if (!ReserveBlock(&bigger[0], kRenderDataSize, 0x8000, 32))
        return false;
    if (!ReserveBlock(&bigger[1], kRenderDataSize, 0x8000, 32))
    {
        term(&bigger[0]);
        return false;
    }
    for (int i = 0; i < 2; ++i)
    {
        term(&blocks[i]);
        blocks[i] = bigger[i];
    }
    done = true;
    return true;
}

static bool CallGoesTo(uintptr_t site, BYTE opcode, uintptr_t target)
{
    const BYTE* at = reinterpret_cast<const BYTE*>(site);
    return at[0] == opcode && site + 5 + *reinterpret_cast<const int32_t*>(at + 1) == target;
}

static bool RedirectCall(uintptr_t site, void* target)
{
    DWORD old = 0;
    if (!VirtualProtect(reinterpret_cast<void*>(site + 1), 4, PAGE_EXECUTE_READWRITE, &old))
        return false;
    *reinterpret_cast<int32_t*>(site + 1) = static_cast<int32_t>(reinterpret_cast<uintptr_t>(target) - (site + 5));
    VirtualProtect(reinterpret_cast<void*>(site + 1), 4, old, &old);
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(site), 5);
    return true;
}

static bool InstallBlockHooks(uintptr_t matsys)
{
    const uintptr_t init = matsys + kStackInit, term = matsys + kStackTerm;
    if (!CallGoesTo(matsys + kVertexInitCall, 0xE8, init) || !CallGoesTo(matsys + kVertexTermCall, 0xE8, term))
        return false;
    if (!RedirectCall(matsys + kVertexInitCall, &hkBlockInit))
        return false;
    if (!RedirectCall(matsys + kVertexTermCall, &hkBlockTerm))
    {
        RedirectCall(matsys + kVertexInitCall, reinterpret_cast<void*>(init));
        return false;
    }
    // SFM still frees them after we're gone
    atexit([] {
        if (reinterpret_cast<uintptr_t>(GetModuleHandleW(L"materialsystem.dll")) != g_matsys || !g_matsys)
            return;
        RedirectCall(g_matsys + kVertexInitCall, reinterpret_cast<void*>(g_matsys + kStackInit));
        RedirectCall(g_matsys + kVertexTermCall, reinterpret_cast<void*>(g_matsys + kStackTerm));
        FreeKeptBlocks();
    });
    return true;
}
// -----------------------------------------------------------------------------

// ------------------ Handle models with flexes crashing when they load with multicore on ------------------
// a model with flexes gets a morph per mesh while it loads, so the GPU could do the flexing (r_hwmorph, off in SFM)
// the queued mode can't make those and gives nothing back, SFM doesn't check and crashes (studiorender.dll+0x54874)
// only when the model loads in the middle of a frame, SFM's model picker does that for its preview
// meshes without one are normal for SFM, it flexes them on the CPU like all the others. so we leave it out
constexpr uintptr_t kMakeMorph = 0x546F0; // studiorender.dll, stdcall(model, mesh, vtx mesh, strip group)
constexpr uint32_t kMeshMorph = 10; // the mesh's morph, 0 = none

static SafetyHookInline g_morphHook;

static int __stdcall hkMakeMorph(void* model, uintptr_t* mesh, void* vtxMesh, void* stripGroup)
{
    if (!QueueingHere())
        return g_morphHook.unsafe_stdcall<int>(model, mesh, vtxMesh, stripGroup);
    mesh[kMeshMorph] = 0;
    return 0;
}

static bool PrepareStudioRender()
{
    const HMODULE module = GetModuleHandleW(L"studiorender.dll");
    if (!module)
        return false;
    if (HasRebuiltStudioMarker(module))
    {
        LOG("multicore: rebuilt StudioRender detected via studiorender_build_fp, using native morph handling\n");
        return true;
    }

    // Only the original Valve implementation needs this hook. An unknown build
    // may not even map the two instruction sequences at the expected offsets.
    const uintptr_t studio = reinterpret_cast<uintptr_t>(module);
    const auto matches = [module, studio](uintptr_t offset, const BYTE* bytes, size_t size) {
        const auto at = reinterpret_cast<const BYTE*>(studio + offset);
        MEMORY_BASIC_INFORMATION info{};
        return VirtualQuery(at, &info, sizeof(info)) && info.AllocationBase == module &&
               info.State == MEM_COMMIT && (info.Protect & (PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) &&
               !(info.Protect & PAGE_GUARD) && studio + offset + size <= reinterpret_cast<uintptr_t>(info.BaseAddress) + info.RegionSize &&
               std::memcmp(at, bytes, size) == 0;
    };
    static const BYTE kMorphStart[] = {0x55, 0x8B, 0xEC, 0x81, 0xEC, 0x50, 0x01, 0x00, 0x00};
    static const BYTE kNoMorph[] = {0xC7, 0x46, 0x28, 0x00, 0x00, 0x00, 0x00}; // mov [esi+28h],0
    if (!matches(kMakeMorph, kMorphStart, sizeof(kMorphStart)) || !matches(0x54A73, kNoMorph, sizeof(kNoMorph)))
        return false;
    g_morphHook = safetyhook::create_inline(reinterpret_cast<void*>(studio + kMakeMorph), reinterpret_cast<void*>(&hkMakeMorph),
                                            safetyhook::InlineHook::StartDisabled);
    atexit([] { ForgetIfTargetUnloaded(g_morphHook); });
    return static_cast<bool>(g_morphHook);
}
// -----------------------------------------------------------------------------

// ------------------ Handle the hang with a vgui window open (model picker) and multicore on ------------------
// SFM's vgui windows inside Qt (the model picker and the other pickers) draw themselves with a whole engine frame of
// their own: GetRenderContext + BeginRender, BeginFrame, draw, EndFrame, SwapBuffers, and only then EndRender
// with the queued mode EndFrame hands the frame to the second thread in the middle of that, so the real BeginRender
// is drawn in one frame and its EndRender in a later one. the real BeginRender takes materialsystem's render lock
// (materialsystem.dll+0x108A70, only the thread that has it can take it again) on whatever pool thread drew that
// frame. once the next frame lands on another pool thread it waits for the lock forever, and the main thread waits for it
// (user's dump 2026-12-21: lock with pool thread 37440 at depth 1, the frame on thread 64792 spinning in its first
// BeginRender, the EndRender queued first in the frame after. gelab mc_hold.py + mctrace.cpp: every picker paint
// leaves a pair over a frame boundary, begin at ifm+0x1265F0, end at ifm+0x1267AF)
// SFM does the same as for anything else that touches the device from the main thread: one thread for that paint, the
// widget's own EndFrame stays on one thread too (ForceSingleThreaded holds it to one until an EndFrame), and the
// viewport is back on two a frame later
constexpr uintptr_t kVguiPaint = 0x126540; // ifm.dll, CQVGUIInnerPanelWidget, draws its vgui panel, thiscall()

static SafetyHookInline g_vguiPaintHook;

static void __fastcall hkVguiPaint(void* widget)
{
    MulticoreTakeOver();
    g_vguiPaintHook.unsafe_thiscall<void>(widget);
}

static bool InstallVguiPaintHook()
{
    const uintptr_t ifm = reinterpret_cast<uintptr_t>(GetModuleHandleW(L"ifm.dll"));
    static const BYTE kPaintStart[] = {0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x30, 0xA1};
    if (!ifm || memcmp(reinterpret_cast<void*>(ifm + kVguiPaint), kPaintStart, sizeof(kPaintStart)) != 0)
        return false;
    g_vguiPaintHook = safetyhook::create_inline(reinterpret_cast<void*>(ifm + kVguiPaint), reinterpret_cast<void*>(&hkVguiPaint),
                                                safetyhook::InlineHook::StartDisabled);
    atexit([] { ForgetIfTargetUnloaded(g_vguiPaintHook); });
    return static_cast<bool>(g_vguiPaintHook);
}
// -----------------------------------------------------------------------------

static void SetQueueMode(int mode)
{
    *reinterpret_cast<int*>(*reinterpret_cast<uintptr_t*>(g_matsys + kQueueModeVar) + 48) = mode;
}

static void Allow(bool on)
{
    if (on && (g_singleThreadedExports || SfmExportingPoster()))
        return;
    if (on && !GrowRenderData())
    {
        LOG("multicore viewport: no room for its memory, stays off\n");
        return;
    }
    SetQueueMode(on ? 2 : 0);
    reinterpret_cast<int(__cdecl*)(int)>(g_engine + kAllowQueued)(on);
    g_allowed = on;
    if (Opt::multicoreViewport || !Opt::multicoreExport) // not for every picture of an export
        LOG("multicore viewport %s\n", on ? "ON" : "OFF");
}

static bool MapLoaded()
{
    const uintptr_t client = reinterpret_cast<uintptr_t(__cdecl*)()>(g_engine + kClientState)();
    return client && *reinterpret_cast<int*>(client + 96) == 6;
}

// the engine turns it off itself while a map loads
static void OnMapLoaded(safetyhook::Context32&)
{
    if (Opt::multicoreViewport)
        Allow(true);
}

static bool InstallExportHooks();

void InstallMulticoreRender()
{
    const uintptr_t engine = reinterpret_cast<uintptr_t>(GetModuleHandleW(L"engine.dll"));
    const uintptr_t matsys = reinterpret_cast<uintptr_t>(GetModuleHandleW(L"materialsystem.dll"));
    // test al,al; jnz (tools running) ... push 1; call Host_AllowQueuedMaterialSystem; add esp,4; call
    static const BYTE kCheck[] = {0x84, 0xC0, 0x75, 0x20};
    static const BYTE kEnd[] = {0x6A, 0x01, 0xE8, 0x7C, 0x47, 0x10, 0x00, 0x83, 0xC4, 0x04, 0xE8};
    static const BYTE kAllowStart[] = {0x55, 0x8B, 0xEC, 0x8B, 0x45, 0x08, 0x8B, 0x0D};
    if (!engine || !matsys || memcmp(reinterpret_cast<void*>(engine + 0x7B0A3), kCheck, sizeof(kCheck)) != 0 ||
        memcmp(reinterpret_cast<void*>(engine + kAfterMapLoad - 10), kEnd, sizeof(kEnd)) != 0 ||
        memcmp(reinterpret_cast<void*>(engine + kAllowQueued), kAllowStart, sizeof(kAllowStart)) != 0)
    {
        LOG("multicore viewport: engine.dll doesn't match, not installed\n");
        return;
    }
    const uintptr_t shaderapi = reinterpret_cast<uintptr_t>(GetModuleHandleW(L"shaderapidx9.dll"));
    static const BYTE kSetViewStart[] = {0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x1C, 0x56, 0x8B};
    static const BYTE kSizeStart[] = {0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x14, 0xA1, 0x70};
    static const BYTE kQueueStart[] = {0x55, 0x8B, 0xEC, 0x51, 0x53, 0x56, 0x8B, 0x71, 0x2C};
    static const BYTE kInitStart[] = {0x55, 0x8B, 0xEC, 0x8B, 0x45, 0x08, 0x83, 0xEC, 0x24, 0x53, 0x56, 0x8B, 0xF1};
    static const BYTE kWaitStart[] = {0x55, 0x8B, 0xEC, 0x51, 0x85, 0xC9, 0x74, 0x3D, 0x8B, 0x41, 0x0C, 0x83, 0xF8, 0x01};
    static const BYTE kForceStart[] = {0x57, 0x8B, 0xF9, 0xFF, 0x15}; // push edi; mov edi,ecx; call [..]
    if (!shaderapi || memcmp(reinterpret_cast<void*>(matsys + kForceSingle), kForceStart, sizeof(kForceStart)) != 0 ||
        memcmp(reinterpret_cast<void*>(matsys + kWaitForJob), kWaitStart, sizeof(kWaitStart)) != 0 ||
        memcmp(reinterpret_cast<void*>(matsys + kStackInit), kInitStart, sizeof(kInitStart)) != 0 ||
        memcmp(reinterpret_cast<void*>(shaderapi + kSetView), kSetViewStart, sizeof(kSetViewStart)) != 0 ||
        memcmp(reinterpret_cast<void*>(shaderapi + kGetWindowSize), kSizeStart, sizeof(kSizeStart)) != 0 ||
        memcmp(reinterpret_cast<void*>(matsys + kQueueCall), kQueueStart, sizeof(kQueueStart)) != 0)
    {
        LOG("multicore viewport: shaderapidx9.dll / materialsystem.dll doesn't match, not installed\n");
        return;
    }
    if (!PrepareStudioRender())
    {
        LOG("multicore viewport and export unavailable: unsupported studiorender.dll or morph hook failed\n");
        return;
    }
    g_engine = engine;
    g_matsys = matsys;
    g_mainThread = GetCurrentThreadId();
    g_setViewHook = safetyhook::create_inline(reinterpret_cast<void*>(shaderapi + kSetView), reinterpret_cast<void*>(&hkSetView),
                                              safetyhook::InlineHook::StartDisabled);
    g_windowSizeHook = safetyhook::create_inline(reinterpret_cast<void*>(shaderapi + kGetWindowSize),
                                                 reinterpret_cast<void*>(&hkGetWindowSize), safetyhook::InlineHook::StartDisabled);
    if (!g_setViewHook || !g_windowSizeHook)
    {
        LOG("multicore viewport: window hooks failed, not installed\n");
        return;
    }
    if (!InstallVguiPaintHook())
    {
        LOG("multicore viewport: ifm.dll doesn't match, the model picker would hang it, not installed\n");
        return;
    }
    if (!InstallExportHooks())
    {
        LOG("multicore viewport: ifm.dll doesn't match, exports would crash, not installed\n");
        return;
    }
    if (!InstallMulticoreMaterials(&QueueingHere))
    {
        LOG("multicore viewport: override materials would get wrong colors, not installed\n");
        return;
    }
    // All hooks above start disabled. Only redirect the vertex calls once every
    // prerequisite succeeded. RefreshMulticoreRender uses g_mapLoadHook as the ready flag.
    auto mapLoad = safetyhook::create_mid(reinterpret_cast<void*>(engine + kAfterMapLoad), OnMapLoaded,
                                          safetyhook::MidHook::StartDisabled);
    if (!mapLoad || !InstallBlockHooks(matsys))
    {
        LOG("multicore viewport and export unavailable: map-load or vertex block hooks failed\n");
        return;
    }
    g_mapLoadHook = std::move(mapLoad);
    atexit([] {
        ForgetIfTargetUnloaded(g_mapLoadHook);
        ForgetIfTargetUnloaded(g_setViewHook);
        ForgetIfTargetUnloaded(g_windowSizeHook);
    });
    LOG("multicore viewport installed\n");
}

extern "C" __declspec(dllexport) int Optifilm_MulticoreAvailable()
{
    return g_mapLoadHook ? 1 : 0;
}

// only waits, we stay in the queued mode
void MulticoreWait()
{
    const uintptr_t job = QueueingHere() ? *reinterpret_cast<uintptr_t*>(MaterialSystem() + kJob) : 0;
    if (job)
        reinterpret_cast<bool(__thiscall*)(uintptr_t, int)>(g_matsys + kWaitForJob)(job, -1);
}

// SFM does this itself before it touches the device from the main thread. the queued mode is back a frame later
void MulticoreTakeOver()
{
    if (!g_mapLoadHook || !MaterialSystem() || !QueueingHere())
        return;
    MulticoreMaterialsKeep(true);
    reinterpret_cast<int(__thiscall*)(uintptr_t)>(g_matsys + kForceSingle)(MaterialSystem());
    MulticoreMaterialsKeep(false);
}

// ------------------ Handle exports crashing with multicore on ------------------
// the queued mode keeps every vertex it draws in a 16 MB block that's only emptied at the end of an engine frame.
// an export draws all samples of a picture in one engine frame (stress1, 32 samples: full at the 16th), then SFM gets
// no memory, doesn't check and crashes (engine.dll+0xC6434). so a picture is drawn on one thread, all the way
// the viewport is back on two a frame after the export
constexpr uintptr_t kExportFrame = 0x2B75E3; // ifm.dll, movie / image sequence, one picture, before its sample loop
constexpr uintptr_t kPosterStep = 0x2B7DE0; // ifm.dll, poster, start of the function with its sample loop
constexpr uintptr_t kExportImage = 0xA1AF0; // ifm.dll, Image and Image to Clipboard

static SafetyHookMid g_exportHook, g_sampleHook, g_samplesDoneHook;
static SafetyHookInline g_posterHook, g_imageHook;

// ForceSingleThreaded expires at EndFrame. Keep queuing disabled across nested Qt events.
struct SingleThreadedExport
{
    SingleThreadedExport()
    {
        ++g_singleThreadedExports;
        if (g_allowed)
            Allow(false);
    }

    ~SingleThreadedExport()
    {
        --g_singleThreadedExports;
        if (Opt::multicoreViewport && !g_allowed)
            Allow(true);
    }
};

// Allow also checks SFM's poster flag between steps, until completion or cancellation.
static void __fastcall hkPosterStep(void* doc, void* /*edx*/, void* settings, void* clip)
{
    SingleThreadedExport single;
    g_posterHook.unsafe_thiscall<void>(doc, settings, clip);
}

// SFM holds BeginRender across the file dialog. Both ends must run on the same thread.
static void __fastcall hkExportImage(void* self, void* /*edx*/, bool clipboard)
{
    SingleThreadedExport single;
    g_imageHook.unsafe_thiscall<void>(self, clipboard);
}

static void BeforePicture(safetyhook::Context32&)
{
    if (!Opt::multicoreExport)
        MulticoreTakeOver();
}
// -----------------------------------------------------------------------------

// ------------------ Handle exports drawing on a second core (multicoreExport) ------------------
// the other way around the full block: every sample gets its own engine frame, so the second thread draws one sample
// while the main thread works on the next one, and SFM empties its blocks in between
// same steps as the engine between two frames (engine.dll+0xD0260). nothing of the export holds on to the render
// context over a sample. before the picture gets its effects and is read back, the second thread has to be done
constexpr uintptr_t kSample = 0x2B78D8; // ifm.dll, sample loop of one picture, start of every sample
// not at the xor ebx,ebx in front of it (0x2B7A0D): a blank frame (shot name starts with "slug") skips the loop and jumps right here,
// that was the middle of our 5 byte jump and crashed
constexpr uintptr_t kSamplesDone = 0x2B7A0F; // ifm.dll, right after the loop
constexpr uintptr_t kStudioRender = 0x694200; // engine.dll, g_pStudioRender
constexpr uintptr_t kFrameTime = 0x644EA4; // engine.dll, what the engine gives BeginFrame
constexpr uintptr_t kHardwareSyncVar = 0x105BD4; // materialsystem.dll, mat_forcehardwaresync's ConVar*, +48 = its int value
constexpr uint32_t kBeginFrame = 38, kEndFrame = 39; // IMaterialSystem
constexpr uint32_t kStudioBeginFrame = 49, kStudioEndFrame = 50; // IStudioRender

static uintptr_t Slot(uintptr_t object, uint32_t slot)
{
    return (*reinterpret_cast<uintptr_t**>(object))[slot];
}

static void __fastcall StudioCall(uintptr_t studio, void* /*edx*/, int slot)
{
    reinterpret_cast<void(__thiscall*)(uintptr_t)>(Slot(studio, slot))(studio);
}

// the engine only tells studiorender while it's recording too
static void QueueStudioCall(int slot)
{
    if (!QueueingHere())
        return;
    const uintptr_t ms = MaterialSystem();
    const uintptr_t context = ms + kQueuedContexts + 660u * *reinterpret_cast<uint32_t*>(ms + kQueueIndex);
    reinterpret_cast<int(__thiscall*)(uintptr_t, uintptr_t, void*, int*)>(g_matsys + kQueueCall)(
        context + 476, *reinterpret_cast<uintptr_t*>(g_engine + kStudioRender), reinterpret_cast<void*>(&StudioCall), &slot);
}

static void BeforeSample(safetyhook::Context32&)
{
    if (!Opt::multicoreExport)
        return;
    if (!g_allowed)
        Allow(true);
    const uintptr_t ms = MaterialSystem();
    QueueStudioCall(kStudioEndFrame);
    reinterpret_cast<void(__thiscall*)(uintptr_t)>(Slot(ms, kEndFrame))(ms);
    // the engine waits for the GPU at the start of a frame, exports never did that between samples
    int& hardwareSync = *reinterpret_cast<int*>(*reinterpret_cast<uintptr_t*>(g_matsys + kHardwareSyncVar) + 48);
    const int sync = hardwareSync;
    hardwareSync = 0;
    reinterpret_cast<void(__thiscall*)(uintptr_t, float)>(Slot(ms, kBeginFrame))(ms, *reinterpret_cast<float*>(g_engine + kFrameTime));
    hardwareSync = sync;
    QueueStudioCall(kStudioBeginFrame);
}

static void SamplesDone(safetyhook::Context32&)
{
    if (!Opt::multicoreExport)
        return;
    MulticoreTakeOver();
    if (g_allowed && !Opt::multicoreViewport) // only the export wanted it
    {
        MulticoreMaterialsKeep(true); // the next picture uses the same ones
        Allow(false);
        MulticoreMaterialsKeep(false);
    }
}

static bool InstallExportHooks()
{
    const uintptr_t ifm = reinterpret_cast<uintptr_t>(GetModuleHandleW(L"ifm.dll"));
    static const BYTE kExportStart[] = {0x8B, 0xCE, 0x89, 0x86, 0xD0, 0x06, 0x00, 0x00}; // mov ecx,esi; mov [esi+6D0h],eax
    static const BYTE kPosterStart[] = {0x55, 0x8B, 0xEC, 0x56, 0x57, 0x8B, 0xF9, 0x80, 0xBF, 0x94, 0x06, 0x00, 0x00};
    static const BYTE kImageStart[] = {0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x44, 0xA1};
    // mov edx,[ecx]; mov eax,[edx+0C8h], after the 6 byte load of enginetools / mov edx,[ebp-148h]
    static const BYTE kSampleStart[] = {0x8B, 0x11, 0x8B, 0x82, 0xC8, 0x00, 0x00, 0x00, 0x51, 0xF3, 0x0F, 0x11, 0x04, 0x24};
    static const BYTE kDoneStart[] = {0x8B, 0x95, 0xB8, 0xFE, 0xFF, 0xFF};
    if (!ifm || memcmp(reinterpret_cast<void*>(ifm + kSample + 6), kSampleStart, sizeof(kSampleStart)) != 0 ||
        memcmp(reinterpret_cast<void*>(ifm + kSamplesDone), kDoneStart, sizeof(kDoneStart)) != 0 ||
        memcmp(reinterpret_cast<void*>(ifm + kExportFrame), kExportStart, sizeof(kExportStart)) != 0 ||
        memcmp(reinterpret_cast<void*>(ifm + kExportImage), kImageStart, sizeof(kImageStart)) != 0 ||
        memcmp(reinterpret_cast<void*>(ifm + kPosterStep), kPosterStart, sizeof(kPosterStart)) != 0)
        return false;
    g_exportHook = safetyhook::create_mid(reinterpret_cast<void*>(ifm + kExportFrame), BeforePicture, safetyhook::MidHook::StartDisabled);
    g_posterHook = safetyhook::create_inline(reinterpret_cast<void*>(ifm + kPosterStep), reinterpret_cast<void*>(&hkPosterStep),
                                            safetyhook::InlineHook::StartDisabled);
    g_imageHook = safetyhook::create_inline(reinterpret_cast<void*>(ifm + kExportImage), reinterpret_cast<void*>(&hkExportImage),
                                           safetyhook::InlineHook::StartDisabled);
    g_sampleHook = safetyhook::create_mid(reinterpret_cast<void*>(ifm + kSample), BeforeSample, safetyhook::MidHook::StartDisabled);
    g_samplesDoneHook = safetyhook::create_mid(reinterpret_cast<void*>(ifm + kSamplesDone), SamplesDone, safetyhook::MidHook::StartDisabled);
    atexit([] {
        ForgetIfTargetUnloaded(g_exportHook);
        ForgetIfTargetUnloaded(g_posterHook);
        ForgetIfTargetUnloaded(g_imageHook);
        ForgetIfTargetUnloaded(g_sampleHook);
        ForgetIfTargetUnloaded(g_samplesDoneHook);
    });
    return g_exportHook && g_posterHook && g_imageHook && g_sampleHook && g_samplesDoneHook;
}
// -----------------------------------------------------------------------------

void RefreshMulticoreRender()
{
    if (!g_mapLoadHook)
        return;
    Switch(g_mapLoadHook, Opt::multicoreViewport);
    if (Opt::multicoreViewport || Opt::multicoreExport)
    {
        Switch(g_morphHook, true); // Valve only. Switch ignores an empty hook on rebuilt StudioRender.
        Switch(g_vguiPaintHook, true); // same, only does something while the queued mode is on
    }
    if (Opt::multicoreViewport)
    {
        // these two stay in after turning it off, SFM only leaves the queued mode at the end of the next frame
        Switch(g_setViewHook, true);
        Switch(g_windowSizeHook, true);
        Switch(g_exportHook, true);
        Switch(g_posterHook, true);
        Switch(g_imageHook, true);
    }
    static bool materials = false;
    if (materials != (Opt::multicoreViewport || Opt::multicoreExport))
    {
        MulticoreTakeOver();
        RefreshMulticoreMaterials(materials = !materials);
    }
    Switch(g_sampleHook, Opt::multicoreExport);
    Switch(g_samplesDoneHook, Opt::multicoreExport);
    if (Opt::multicoreViewport != g_allowed && (g_allowed || MapLoaded()))
        Allow(Opt::multicoreViewport);
    if (!Opt::multicoreViewport && !Opt::multicoreExport && g_matsys)
        FreeKeptBlocks();
}

// for tests: the mode the last frame really used, -1 = not there
extern "C" __declspec(dllexport) int Optifilm_MulticoreState()
{
    const uintptr_t ms = g_engine ? *reinterpret_cast<uintptr_t*>(g_engine + kMaterialSystem) : 0;
    return ms ? *reinterpret_cast<int*>(ms + kRunningMode) : -1;
}
// -----------------------------------------------------------------------------
