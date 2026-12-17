#include <windows.h>
#include <cstdint>
#include <cstring>
#include "plugin.h"
#include "safetyhook.hpp"
#include "hookLifetime.h"
#include "hookSwitch.h"
#include "liveOptions.h"
#include "exportWindow.h"
#include "pythonBridge.h"

extern uintptr_t ifm_base;

// ------------------ Handle the Export Movie window ------------------
// tells the menu script when SFM made the window, refilled its Format list or stores what's picked, so the MP4 entry goes in
// right after SFM's own. it used to be a timer plus Qt's signals, the entry was missing once that way
// QMovieLayoffSettingsDialog, every one of these is thiscall

constexpr uintptr_t kCreate = 0x157420; // constructor (parent, document)
constexpr uintptr_t kRefill = 0x1534A0; // UpdateAfterExportTypeChanged, empties and fills the Format list
constexpr uintptr_t kStore = 0x1539B0; // what's picked goes into the settings. after every change and first thing on Export

static SafetyHookInline g_createHook, g_refillHook, g_storeHook;
static void* g_window = nullptr; // the one the script knows. the constructor runs the other two before it's finished

static void Tell(const char* what)
{
    char code[128];
    sprintf_s(code, "import __main__\nif hasattr(__main__, '_optifilm_export'): __main__._optifilm_export('%s')\n", what);
    RunPythonString(code);
}

static void* __fastcall hkCreate(void* self, void*, void* parent, void* document)
{
    g_window = nullptr;
    void* result = g_createHook.thiscall<void*>(self, parent, document);
    g_window = self;
    Tell("opened");
    return result;
}

static void __fastcall hkRefill(void* self, void*)
{
    g_refillHook.thiscall<void>(self);
    if (self == g_window)
        Tell("refilled");
}

static void __fastcall hkStore(void* self, void*)
{
    if (self == g_window)
        Tell("picked");
    g_storeHook.thiscall<void>(self);
}

bool InstallExportWindow()
{
    struct { uintptr_t at; BYTE bytes[12]; } checks[] = {
        {kCreate, {0x55, 0x8B, 0xEC, 0x8B, 0x55, 0x08, 0x53, 0x56, 0x57, 0x51, 0x8B, 0xF1}},
        {kRefill, {0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x28, 0x53, 0x56, 0x57, 0x8B, 0xF1, 0xE8}},
        {kStore, {0x55, 0x8B, 0xEC, 0x81, 0xEC, 0x30, 0x01, 0x00, 0x00, 0xA1}}};
    for (const auto& c : checks)
        if (memcmp(reinterpret_cast<const void*>(ifm_base + c.at), c.bytes, 10) != 0)
        {
            LOG("export window: ifm.dll doesn't match, not installed (no MP4 format)\n");
            return false;
        }
    g_refillHook = safetyhook::create_inline(reinterpret_cast<void*>(ifm_base + kRefill), reinterpret_cast<void*>(&hkRefill));
    g_storeHook = safetyhook::create_inline(reinterpret_cast<void*>(ifm_base + kStore), reinterpret_cast<void*>(&hkStore));
    if (g_refillHook && g_storeHook) // last, without it the script never hears of a window
        g_createHook = safetyhook::create_inline(reinterpret_cast<void*>(ifm_base + kCreate), reinterpret_cast<void*>(&hkCreate));
    atexit([] {
        ForgetIfTargetUnloaded(g_createHook);
        ForgetIfTargetUnloaded(g_refillHook);
        ForgetIfTargetUnloaded(g_storeHook);
    });
    LOG("export window %s\n", g_createHook ? "installed" : "failed");
    return bool(g_createHook);
}
// -----------------------------------------------------------------------------
