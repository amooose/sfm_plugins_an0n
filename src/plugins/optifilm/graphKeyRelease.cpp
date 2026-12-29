#include <windows.h>
#include <cstdlib>
#include <cstring>
#include <TrampolineHook.h>
#include "graphKeyRelease.h"

namespace GraphKeyRelease {
static_assert(sizeof(void*) == 4);
constexpr uintptr_t kEnd = 0x197150; // ifm, thiscall(op, QPoint*, mods, unused), ret 0Ch
constexpr uintptr_t kOperationVtable = 0xAC6E6C;
static TrampolineHook g_hook;
static Callback g_before = nullptr, g_after = nullptr;
static Callback* g_subscription = nullptr; // our slot, possibly in the other DLL
static HMODULE g_owner = nullptr; // keep the other DLL loaded until we unsubscribe

static void __fastcall End(void* op, void*, int* point, int mods, int unused)
{
    if (g_before)
        g_before(op);
    using Original = void(__thiscall*)(void*, int*, int, int);
    g_hook.GetOriginal<Original>()(op, point, mods, unused);
    if (g_after)
        g_after(op);
}


extern "C" __declspec(dllexport) Callback* __cdecl SfmGraphKeyReleaseV1(
    uintptr_t target, uintptr_t handler, Phase phase, Callback callback)
{
    if (!g_hook.IsEnabled() || g_hook.GetTarget() != target || handler != reinterpret_cast<uintptr_t>(&End) || !callback)
        return nullptr;
    Callback* slot = phase == Phase::Before ? &g_before : phase == Phase::After ? &g_after : nullptr;
    if (!slot || *slot)
        return nullptr;
    *slot = callback;
    return slot;
}

static void ClearSlot()
{
    if (g_subscription)
        *g_subscription = nullptr;
    g_subscription = nullptr;
}

void Unsubscribe()
{
    ClearSlot();
    if (g_owner)
    {
        HMODULE owner = g_owner;
        g_owner = nullptr;
        FreeLibrary(owner);
    }
}

bool Subscribe(uintptr_t ifm, Phase phase, Callback callback)
{
    if (!ifm || !callback || g_subscription)
        return false;
    const uintptr_t target = ifm + kEnd;
    const auto* at = reinterpret_cast<const BYTE*>(target);
    const auto* vt = reinterpret_cast<const uintptr_t*>(ifm + kOperationVtable);
    // end is slot 13. Slot 6 reads the undo step flag at operation+0x10.
    static constexpr BYTE getter[] = {0x8A, 0x41, 0x10, 0xC3};
    if (vt[13] != target || vt[6] < ifm || vt[6] - ifm > kOperationVtable - sizeof(getter) ||
        std::memcmp(reinterpret_cast<const void*>(vt[6]), getter, sizeof(getter)))
        return false;

    // push ebp / mov ebp,esp / mov eax,[ecx+14h] are six whole, position-independent bytes.
    static constexpr BYTE start[] = {0x55, 0x8B, 0xEC, 0x8B, 0x41, 0x14, 0x83, 0xEC, 0x14, 0x53, 0x6A, 0x00};
    if (std::memcmp(at, start, sizeof(start)) == 0)
    {
        if (!g_hook.Install(target, reinterpret_cast<void*>(&End), 6))
            return false;
    }
    if (at[0] != 0xE9 || at[5] != 0x90 || std::memcmp(at + 6, start + 6, sizeof(start) - 6))
        return false;
    int32_t offset;
    std::memcpy(&offset, at + 1, sizeof(offset));
    const uintptr_t handler = target + 5 + offset;
    auto subscribe = &SfmGraphKeyReleaseV1;
    if (handler != reinterpret_cast<uintptr_t>(&End))
    {
        if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCSTR>(handler), &g_owner))
            return false;
        subscribe = reinterpret_cast<decltype(subscribe)>(GetProcAddress(g_owner, "SfmGraphKeyReleaseV1"));
    }
    if (subscribe)
        g_subscription = subscribe(target, handler, phase, callback);
    if (!g_subscription)
    {
        Unsubscribe();
        return false;
    }
    // normal plugin unload releases the owner reference.
    std::atexit(ClearSlot);
    return true;
}
}
