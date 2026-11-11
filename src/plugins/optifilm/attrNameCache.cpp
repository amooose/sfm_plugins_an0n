#include <windows.h>
#include <cstdint>
#include "plugin.h"
#include "patch.h"
#include "attrNameCache.h"
#include "liveOptions.h"

// ------------------ Handle attribute name lookups (attrNameCache) ------------------
// every "get attribute by name" turns the name into an id first (strlen, copy, hash, lock, strcmp)
// the dag transform getters do this for every object every frame, ~175ms per 6s of heavy playback
// so we remember the id for names that are string literals in ifm.dll, same address = same text forever
// ids never change (SFM's name table only ever adds), anything else goes through SFM's normal path

extern uintptr_t ifm_base;

namespace {

constexpr uintptr_t kGetSymbolSlot = 0xB3715C; // CDataModel vtable slot 50 (vtable 0xB37094)
constexpr uintptr_t kGetSymbol     = 0x35ADC0; // __thiscall int* (dataModel, int* out, const char* name)
constexpr uint32_t  kCacheSize     = 4096;     // power of 2

using fnGetSymbol = int*(__thiscall*)(void* dataModel, int* out, const char* name);
fnGetSymbol oGetSymbol = nullptr;

struct Entry
{
    const char* name;
    int         id;
};
Entry     g_cache[kCacheSize];
uintptr_t g_rdataStart = 0, g_rdataEnd = 0;
DWORD     g_mainThread = 0;

int* __fastcall hkGetSymbol(void* dataModel, void* /*edx*/, int* out, const char* name)
{
    const uintptr_t p = reinterpret_cast<uintptr_t>(name);
    if (!Opt::attrNameCache || p < g_rdataStart || p >= g_rdataEnd || GetCurrentThreadId() != g_mainThread)
        return oGetSymbol(dataModel, out, name);

    uint32_t i = (static_cast<uint32_t>(p) >> 2) * 2654435761u >> 20; // 12 bits
    for (uint32_t n = 0; n < 8; ++n, i = (i + 1) & (kCacheSize - 1))
    {
        Entry& e = g_cache[i];
        if (e.name == name)
        {
            *out = e.id;
            return out;
        }
        if (!e.name)
        {
            oGetSymbol(dataModel, out, name);
            if (*out != -1)
                e = {name, *out};
            return out;
        }
    }
    return oGetSymbol(dataModel, out, name); // neighbourhood full, just dont cache it
}

// ifm.dll's read only data (.rdata), where its string literals live
bool FindRData()
{
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(ifm_base);
    auto* nt  = reinterpret_cast<IMAGE_NT_HEADERS*>(ifm_base + dos->e_lfanew);
    auto* sec = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec)
    {
        if (memcmp(sec->Name, ".rdata", 6) == 0 && !(sec->Characteristics & IMAGE_SCN_MEM_WRITE))
        {
            g_rdataStart = ifm_base + sec->VirtualAddress;
            g_rdataEnd   = g_rdataStart + sec->Misc.VirtualSize;
            return true;
        }
    }
    return false;
}

} // namespace

bool InstallAttrNameCache()
{
    void** slot = reinterpret_cast<void**>(ifm_base + kGetSymbolSlot);
    if (*slot != reinterpret_cast<void*>(ifm_base + kGetSymbol) || !FindRData())
    {
        LOG("attribute name cache: ifm.dll doesn't match, not installed\n");
        return false;
    }
    g_mainThread = GetCurrentThreadId();
    oGetSymbol   = reinterpret_cast<fnGetSymbol>(*slot);
    void* hook   = reinterpret_cast<void*>(&hkGetSymbol);
    Patch::WriteBytes(slot, &hook, sizeof(hook));
    // put SFM's back on exit if ifm is still around, our code is about to go away
    atexit([] {
        if (GetModuleHandleW(L"ifm.dll") == reinterpret_cast<HMODULE>(ifm_base))
        {
            void* orig = reinterpret_cast<void*>(oGetSymbol);
            Patch::WriteBytes(reinterpret_cast<void*>(ifm_base + kGetSymbolSlot), &orig, sizeof(orig));
        }
    });
    LOG("attribute name cache installed\n");
    return true;
}

// the cached ids stay valid while it's off (SFM's name table only ever adds), so nothing to clear
void RefreshAttrNameCacheHook()
{
    if (!oGetSymbol)
        return;
    void** slot = reinterpret_cast<void**>(ifm_base + kGetSymbolSlot);
    void*  want = Opt::attrNameCache ? reinterpret_cast<void*>(&hkGetSymbol) : reinterpret_cast<void*>(oGetSymbol);
    if (*slot != want)
        Patch::WriteBytes(slot, &want, sizeof(want));
}
// -----------------------------------------------------------------------------
