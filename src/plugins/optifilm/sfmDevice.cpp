#include <windows.h>
#include <cstdint>
#include "plugin.h"
#include "sfmDevice.h"

// ------------------ SFM's real D3D9 device ------------------
// shaderapidx9 stores the device it creates in a global right after CreateDevice (sub_1002A7C0 -> [sub_1000DF50()])

namespace {

constexpr uintptr_t kDevicePtrRva = 0x180AA8; // shaderapidx9 g_pD3DDevice

bool Readable(const void* p, size_t n)
{
    MEMORY_BASIC_INFORMATION mbi{};
    if (reinterpret_cast<uintptr_t>(p) < 0x10000 || !VirtualQuery(p, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT ||
        (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)))
        return false;
    return reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize - reinterpret_cast<uintptr_t>(p) >= n;
}

DWORD WINAPI WaitForDevice(void* param)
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

} // namespace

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
