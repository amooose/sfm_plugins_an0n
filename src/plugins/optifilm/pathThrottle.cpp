#include <windows.h>
#include <cstdint>
#include <cstring>
#include "plugin.h"
#include <TrampolineHook.h>
#include "safetyhook.hpp"
#include "hookLifetime.h"
#include "hookSwitch.h"
#include "pathThrottle.h"
#include "liveOptions.h"

// ------------------ Handle FK lag on IK rigs ------------------
// moving a control makes SFM rebuild its whole motion path every update, which re-solves the full rig for every dot
// (~1200 rig solves, ~85ms per mouse move), thats why FK fingers on IK rigs lag so bad
// most of a solve isnt maths, its SFM looking the same things up over and over:
// - a bone's world transform walks up to the root, and on every bone on the way it asks who the parent is, twice
//   (position parent + rotation parent). each ask = find 2 attributes by name + go through what references the bone
// - every channel gets found in the path's log table with a tree search, each compare in it looks up 4 elements
// none of those answers can change in the middle of a rebuild, so they're kept for as long as one runs
// the path itself is the same one SFM makes: same dots, rebuilt on every change

extern uintptr_t ifm_base;

constexpr uintptr_t kResampleLogs = 0x3064E0; // __thiscall void (path, float* settings, char keep)  ret 8
constexpr uintptr_t kPosParent = 0x4C3ED0; // CDmeDag, __thiscall dag* (dag): the dag its position hangs off
constexpr uintptr_t kRotParent = 0x4C3F60; // same for its rotation
constexpr uintptr_t kFindLog = 0x302240; // CUtlRBTree::Find of the log table, __thiscall int (tree, key*), -1 = not in it
constexpr uint32_t kDagOverrideOff = 0x64; // byte, SFM sets it to switch a dag's override parent off for a while
constexpr uint32_t kLogKeyChannel = 12; // key+12: the channel's element handle

using fnResample = void(__thiscall*)(void* path, void* settings, int keep);
static fnResample oResample = nullptr;
static TrampolineHook g_hook;
static SafetyHookInline g_posParentHook, g_rotParentHook, g_findLogHook;

static DWORD g_rebuildThread = 0; // thread a rebuild is running on, only that one gets the kept answers
static uint32_t g_rebuild = 1; // goes up every rebuild, what was kept for an older one is void

struct ParentEntry
{
    void* dag;
    uint32_t rebuild;
    bool overrideOff, hasPos, hasRot;
    void* pos;
    void* rot;
};
static ParentEntry g_parents[1024];

struct LogEntry
{
    void* tree;
    int channel;
    uint32_t rebuild;
    int node;
};
static LogEntry g_logs[512];

static ParentEntry& Parents(void* dag)
{
    const bool off = *(static_cast<const char*>(dag) + kDagOverrideOff) != 0;
    ParentEntry& e = g_parents[(reinterpret_cast<uintptr_t>(dag) >> 4) & 1023];
    if (e.dag != dag || e.rebuild != g_rebuild || e.overrideOff != off) {
        e = {dag, g_rebuild, off, false, false, nullptr, nullptr};
    }
    return e;
}

static void* __fastcall hkPosParent(void* dag, void* /*edx*/)
{
    if (g_rebuildThread != GetCurrentThreadId())
        return g_posParentHook.unsafe_thiscall<void*>(dag);
    ParentEntry& e = Parents(dag);
    if (!e.hasPos) {
        e.pos = g_posParentHook.unsafe_thiscall<void*>(dag);
        e.hasPos = true;
    }
    return e.pos;
}

static void* __fastcall hkRotParent(void* dag, void* /*edx*/)
{
    if (g_rebuildThread != GetCurrentThreadId())
        return g_rotParentHook.unsafe_thiscall<void*>(dag);
    ParentEntry& e = Parents(dag);
    if (!e.hasRot) {
        e.rot = g_rotParentHook.unsafe_thiscall<void*>(dag);
        e.hasRot = true;
    }
    return e.rot;
}

// the table is filled once per rebuild before the first search, nodes stay where they are after that
static int __fastcall hkFindLog(void* tree, void* /*edx*/, void* key)
{
    if (g_rebuildThread != GetCurrentThreadId())
        return g_findLogHook.unsafe_thiscall<int>(tree, key);
    const int channel = *reinterpret_cast<const int*>(static_cast<const char*>(key) + kLogKeyChannel);
    LogEntry& e = g_logs[channel & 511];
    if (e.tree == tree && e.channel == channel && e.rebuild == g_rebuild)
        return e.node;
    const int node = g_findLogHook.unsafe_thiscall<int>(tree, key);
    if (node != -1) {
        e = {tree, channel, g_rebuild, node};
    }
    return node;
}

static void __fastcall hkResample(void* path, void* /*edx*/, void* settings, int keep)
{
    const DWORD outer = g_rebuildThread;
    ++g_rebuild;
    g_rebuildThread = GetCurrentThreadId();
    oResample(path, settings, keep);
    g_rebuildThread = outer;
    ++g_rebuild; // a rebuild inside a rebuild: the outer one starts over too
}

static bool Matches(uintptr_t rva, const unsigned char* bytes, size_t count)
{
    return std::memcmp(reinterpret_cast<void*>(ifm_base + rva), bytes, count) == 0;
}

bool InstallPathResampleThrottle()
{
    static const unsigned char kPrologue[] = {0x55, 0x8B, 0xEC, 0x81, 0xEC, 0x00, 0x01, 0x00, 0x00}; // sub esp,100h
    static const unsigned char kParentPrologue[] = {0x55, 0x8B, 0xEC, 0x51, 0x56, 0x8B, 0xF1, 0x80, 0x7E, 0x64, 0x00};
    static const unsigned char kFindPrologue[] = {0x55, 0x8B, 0xEC, 0x53, 0x57, 0x8B, 0xF9, 0x8B, 0x5F, 0x10};
    if (!Matches(kResampleLogs, kPrologue, sizeof(kPrologue)) ||
        !Matches(kPosParent, kParentPrologue, sizeof(kParentPrologue)) ||
        !Matches(kRotParent, kParentPrologue, sizeof(kParentPrologue)) ||
        !Matches(kFindLog, kFindPrologue, sizeof(kFindPrologue))) {
        LOG("motion path rebuild speedup: ifm.dll doesn't match, not installed\n");
        return false;
    }
    g_posParentHook = safetyhook::create_inline(reinterpret_cast<void*>(ifm_base + kPosParent),
                                                reinterpret_cast<void*>(&hkPosParent));
    g_rotParentHook = safetyhook::create_inline(reinterpret_cast<void*>(ifm_base + kRotParent),
                                                reinterpret_cast<void*>(&hkRotParent));
    g_findLogHook = safetyhook::create_inline(reinterpret_cast<void*>(ifm_base + kFindLog),
                                              reinterpret_cast<void*>(&hkFindLog));
    atexit([] {
        ForgetIfTargetUnloaded(g_posParentHook);
        ForgetIfTargetUnloaded(g_rotParentHook);
        ForgetIfTargetUnloaded(g_findLogHook);
    });
    // the rebuild hook is what switches the kept answers on, so it only goes in when the other three did
    if (!g_posParentHook || !g_rotParentHook || !g_findLogHook ||
        !g_hook.Install(ifm_base + kResampleLogs, (void*)&hkResample, sizeof(kPrologue))) {
        g_posParentHook = {};
        g_rotParentHook = {};
        g_findLogHook = {};
        LOG("motion path rebuild speedup: hooking failed, not installed\n");
        return false;
    }
    oResample = g_hook.GetOriginal<fnResample>();
    LOG("motion path rebuild speedup installed\n");
    return true;
}

void RefreshPathThrottleHook()
{
    Switch(g_hook, Opt::reduceFKLag);
    Switch(g_posParentHook, Opt::reduceFKLag);
    Switch(g_rotParentHook, Opt::reduceFKLag);
    Switch(g_findLogHook, Opt::reduceFKLag);
}
// -----------------------------------------------------------------------------
