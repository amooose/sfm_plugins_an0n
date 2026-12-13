#include <windows.h>
#include <cstdint>
#include "plugin.h"
#include "safetyhook.hpp"
#include "hookLifetime.h"
#include "hookSwitch.h"
#include "sfmDevice.h"

// ------------------ SFM's real D3D9 device ------------------
// shaderapidx9 stores the device it creates in a global right after CreateDevice (sub_1002A7C0 -> [sub_1000DF50()])

constexpr uintptr_t kDevicePtrRva = 0x180AA8; // shaderapidx9 g_pD3DDevice

static bool Readable(const void* p, size_t n)
{
    MEMORY_BASIC_INFORMATION mbi{};
    if (reinterpret_cast<uintptr_t>(p) < 0x10000 || !VirtualQuery(p, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT ||
        (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)))
        return false;
    return reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize - reinterpret_cast<uintptr_t>(p) >= n;
}

static DWORD WINAPI WaitForDevice(void* param)
{
    auto cb = reinterpret_cast<void (*)(IDirect3DDevice9*)>(param);
    for (int i = 0; i < 1200; ++i) // give up after 2 minutes
    {
        if (IDirect3DDevice9* dev = GetSfmDevice())
        {
            cb(dev);
            return 0;
        }
        Sleep(100);
    }
    LOG("SFM D3D9 device never showed up, D3D hooks not installed\n");
    return 0;
}

IDirect3DDevice9* GetSfmDevice()
{
    HMODULE shaderApi = GetModuleHandleA("shaderapidx9.dll");
    if (!shaderApi)
        return nullptr;
    auto slot = reinterpret_cast<IDirect3DDevice9**>(reinterpret_cast<uintptr_t>(shaderApi) + kDevicePtrRva);
    IDirect3DDevice9* dev = *slot;
    // device -> vtable -> Present (slot 17), all have to be real memory
    if (!dev || !Readable(dev, sizeof(void*)))
        return nullptr;
    void** vt = *reinterpret_cast<void***>(dev);
    if (!Readable(vt, 119 * sizeof(void*)) || !Readable(vt[17], 1))
        return nullptr;
    return dev;
}

void WhenSfmDeviceReady(void (*cb)(IDirect3DDevice9* dev))
{
    if (IDirect3DDevice9* dev = GetSfmDevice())
        cb(dev);
    else if (HANDLE t = CreateThread(nullptr, 0, WaitForDevice, reinterpret_cast<void*>(cb), 0, nullptr))
        CloseHandle(t);
}
// -----------------------------------------------------------------------------

// ------------------ Handle the device hooks more than one feature needs (Reset, DrawIndexedPrimitive) ------------------
// fast preview AO and one pass volumetrics both look at every DrawIndexedPrimitive and both have to let go of
// their textures before a Reset. one hook each in here, the features sign up as users
// the hooks get made on the waiter thread, g_hookLock keeps that apart from the main thread switching them

constexpr int kMaxDeviceUsers = 4;
struct DeviceUser
{
    DeviceDrawFn draw;
    DeviceResetFn reset;
    bool on;
};
static DeviceUser g_users[kMaxDeviceUsers];
static int g_userCount = 0;
static SafetyHookInline g_drawHook, g_resetHook;
static SRWLOCK g_hookLock = SRWLOCK_INIT;
static bool g_deviceHooksAsked = false;

static HRESULT __stdcall hkDrawIndexed(IDirect3DDevice9* dev, D3DPRIMITIVETYPE type, INT base, UINT minIndex, UINT numVerts,
                                       UINT startIndex, UINT primCount)
{
    for (int i = 0; i < g_userCount; ++i)
        if (g_users[i].on && g_users[i].draw && g_users[i].draw(dev, type, base, minIndex, numVerts, startIndex, primCount))
            return D3D_OK;
    return g_drawHook.stdcall<HRESULT>(dev, type, base, minIndex, numVerts, startIndex, primCount);
}

static HRESULT __stdcall hkReset(IDirect3DDevice9* dev, D3DPRESENT_PARAMETERS* pp)
{
    for (int i = 0; i < g_userCount; ++i)
        if (g_users[i].on && g_users[i].reset)
            g_users[i].reset(dev);
    return g_resetHook.stdcall<HRESULT>(dev, pp);
}

HRESULT SfmDrawIndexed(IDirect3DDevice9* dev, D3DPRIMITIVETYPE type, INT base, UINT minIndex, UINT numVerts, UINT startIndex,
                       UINT primCount)
{
    return g_drawHook.stdcall<HRESULT>(dev, type, base, minIndex, numVerts, startIndex, primCount);
}

// g_hookLock held
static void SwitchDeviceHooks()
{
    bool any = false;
    for (int i = 0; i < g_userCount; ++i)
        any = any || g_users[i].on;
    Switch(g_drawHook, any);
    Switch(g_resetHook, any);
}

int AddDeviceUser(DeviceDrawFn draw, DeviceResetFn reset)
{
    if (g_userCount == kMaxDeviceUsers)
        return -1;
    g_users[g_userCount] = {draw, reset, false};
    if (!g_deviceHooksAsked)
    {
        g_deviceHooksAsked = true;
        atexit([] {
            ForgetIfTargetUnloaded(g_drawHook);
            ForgetIfTargetUnloaded(g_resetHook);
        });
        WhenSfmDeviceReady([](IDirect3DDevice9* dev) {
            void** vt = *reinterpret_cast<void***>(dev);
            AcquireSRWLockExclusive(&g_hookLock);
            // made switched off, SFM only runs into them once the hook objects are in place
            g_resetHook = safetyhook::create_inline(vt[16], reinterpret_cast<void*>(&hkReset), safetyhook::InlineHook::StartDisabled);
            g_drawHook = safetyhook::create_inline(vt[82], reinterpret_cast<void*>(&hkDrawIndexed), safetyhook::InlineHook::StartDisabled);
            SwitchDeviceHooks();
            ReleaseSRWLockExclusive(&g_hookLock);
            LOG("device draw + reset hooks %s\n", g_drawHook && g_resetHook ? "installed" : "failed");
        });
    }
    return g_userCount++;
}

void SetDeviceUser(int id, bool on)
{
    if (id < 0 || id >= g_userCount)
        return;
    AcquireSRWLockExclusive(&g_hookLock);
    g_users[id].on = on;
    SwitchDeviceHooks();
    ReleaseSRWLockExclusive(&g_hookLock);
}
// -----------------------------------------------------------------------------
