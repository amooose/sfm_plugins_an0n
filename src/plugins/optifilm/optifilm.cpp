#include <windows.h>
#include <cstdint>
#include <cstring>
#include "pluginCleanup.h"
#include "plugin.h"
#include "patch.h"
#include <TrampolineHook.h>
#include "safetyhook.hpp"
#include <string>
#include "config.h"
#include "WarnOverlay.h"
#include "pythonBridge.h"
#include "smartKeyDrag.h"
#include "pathBatch.h"
#include "screenFlushDefer.h"
#include "repaintFixes.h"
#include "playheadRepaint.h"
#include "cameraMouseFix.h"
#include "pickerScan.h"
#include "aoHalfRes.h"
#include "volumetricSinglePass.h"
#include "volumetricCutFix.h"
#include "hookLifetime.h"
#include "pathThrottle.h"
#include "optifilmMenu.h"
#include "optifilmTier1.h"
#include "liveOptions.h"
#include "playbackFps.h"
#include "attrNameCache.h"
#include "exprParseFix.h"
#include "motionCurves.h"
#include "multicoreRender.h"
#include "windowCalls.h"
#include "imageExport.h"
#include "exportWindow.h"
#include "movieSound.h"
#include "hookSwitch.h"
#include <filesystem>
#include <timeapi.h>
#pragma comment(lib, "winmm.lib")
volatile ULONG g_lastFaultTick = 0;
// Plugin definitions
class CPlugin_Optifilm : public IServerPluginCallbacks
{
    bool Load(CreateInterfaceFn interfaceFactory, CreateInterfaceFn gameServerFactory) override;
    void Unload(void) override
    {
        ShutdownSmartKeyDrag();
        DisconnectOptifilmTier1();
    }
    void Pause(void) override {}
    void UnPause(void) override {}
    const char* GetPluginDescription(void) override { return "Optifilm Patch"; }
    void LevelInit(char const* pMapName) override {}
    void ServerActivate(edict_t* pEdictList, int edictCount, int clientMax) override {}
    void GameFrame(bool simulating) override {}
    void LevelShutdown(void) override {}
    void ClientActive(edict_t* pEntity) override {}
    void ClientFullyConnect(edict_t* pEntity) override {}
    void ClientDisconnect(edict_t* pEntity) override {}
    void ClientPutInServer(edict_t* pEntity, char const* playername) override {}
    void SetCommandClient(int index) override {}
    void ClientSettingsChanged(edict_t* pEdict) override {}
    PLUGIN_RESULT ClientConnect(bool* bAllowConnect, edict_t* pEntity, const char* pszName, const char* pszAddress, char* reject, int maxrejectlen) override { return PLUGIN_CONTINUE; }
    PLUGIN_RESULT ClientCommand(edict_t* pEntity, const CCommand& args) override { return PLUGIN_CONTINUE; }
    PLUGIN_RESULT NetworkIDValidated(const char* pszUserName, const char* pszNetworkID) override { return PLUGIN_CONTINUE; }
    void OnQueryCvarValueFinished(QueryCvarCookie_t iCookie, edict_t* pPlayerEntity, int eStatus, const char* pCvarName, const char* pCvarValue) override {}
    void OnEdictAllocated(edict_t* edict) override {}
    void OnEdictFreed(const edict_t* edict) override {}
};

const char* PLUGIN_VER = "v1";
static CPlugin_Optifilm g_PluginOptifilm;
IServerPluginCallbacks* g_pPlugin = &g_PluginOptifilm;


uintptr_t ifm_base = (uintptr_t)GetModuleHandleW(L"ifm.dll");
static uintptr_t mat_base = (uintptr_t)GetModuleHandleW(L"materialsystem.dll");
static uintptr_t engine_base = (uintptr_t)GetModuleHandleW(L"engine.dll");
HMODULE hQtGui = GetModuleHandleA("qtgui4.dll");
HMODULE hQtCore = GetModuleHandleA("QtCore4.dll");


// ------------------ Handle calling vs.materialsystem.g_pMaterialSystem.UncacheUnusedMaterials() on Model viewer closing ------------------
//Execute uncache method
using UncacheUnusedMaterials = int(__thiscall*)(void* _this, char a2);
void executeUncache() {
    auto fn = reinterpret_cast<UncacheUnusedMaterials>((uintptr_t)mat_base + 0x11950);
    void* matsystemPtr = (void*)(mat_base + 0x105F88);
    fn(matsystemPtr, 0);
}

// uncaching right when the browser closes could free the materials of the model you just picked before it's loaded
// (crash: new session, load the same model again, it draws with a freed texture)
// so wait 2s, SFM loads the picked model right after the dialog closes so by then it holds its materials
constexpr UINT kUncacheDelayMs = 2000;
UINT_PTR g_uncacheTimer = 0;

void CALLBACK DelayedUncache(HWND, UINT, UINT_PTR, DWORD)
{
    KillTimer(nullptr, g_uncacheTimer);
    g_uncacheTimer = 0;
    if (Opt::memclear)
        executeUncache();
}

void scheduleUncache()
{
    if (g_uncacheTimer)
        KillTimer(nullptr, g_uncacheTimer); // closed again, start the wait over
    g_uncacheTimer = SetTimer(nullptr, 0, kUncacheDelayMs, &DelayedUncache);
}

typedef uint32_t* (__thiscall* fnQPaintDevice_MDLSelector)( uint32_t* _this, char a2);
fnQPaintDevice_MDLSelector oQPaintDevice_MDLSelector = nullptr;
uint32_t* __fastcall hkQPaintDevice_MDLSelector(uint32_t* _this, void* edx, char a2)
{
    if (Opt::memclear)
        scheduleUncache();
    return oQPaintDevice_MDLSelector(_this, a2);
}

//Hook onto the model viewer dialog closing to trigger uncache
static TrampolineHook g_QPaintDeviceHook;
bool InstallQPaintDeviceHook()
{
    uintptr_t addr = ifm_base + 0x125270;

    if (!g_QPaintDeviceHook.Install(
        addr,
        (void*)&hkQPaintDevice_MDLSelector,
        6))
    {
        return false;
    }

    oQPaintDevice_MDLSelector =
        g_QPaintDeviceHook.GetOriginal<fnQPaintDevice_MDLSelector>();

    OutputDebugStringA("[SFM] Installed QPaintDevice hook\n");
    
    return true;
}
// -----------------------------------------------------------------------------


// ------------------ Handle calling vs.materialsystem.g_pMaterialSystem.UncacheUnusedMaterials() on .BSP Load closing ------------------
typedef uint32_t* (__thiscall* fnQPaintDevice_CAssetPickerFrame)(uint32_t* _this);
fnQPaintDevice_CAssetPickerFrame oQPaintDevice_CAssetPickerFrame = nullptr;
uint32_t* __fastcall hkQPaintDevice_CAssetPickerFrame(uint32_t* _this, void* edx)
{
    if (Opt::memclear)
        scheduleUncache();
    return oQPaintDevice_CAssetPickerFrame(_this);
}

static TrampolineHook g_QPaintDeviceHook_Asset;
bool InstallQPaintDeviceHookAsset()
{
    uintptr_t addr = ifm_base + 0x126850;

    if (!g_QPaintDeviceHook_Asset.Install(
        addr,
        (void*)&hkQPaintDevice_CAssetPickerFrame,
        6))
    {
        return false;
    }

    oQPaintDevice_CAssetPickerFrame =
        g_QPaintDeviceHook_Asset.GetOriginal<fnQPaintDevice_CAssetPickerFrame>();

    OutputDebugStringA("[SFM] Installed QPaintDevice_Asset hook\n");

    return true;
}
// -----------------------------------------------------------------------------

const char* GetClassName(void* pWidget)
{
    if (pWidget)
    {
        void** vtable = *(void***)pWidget;
        typedef void* (__thiscall* fnMetaObject)(void*);
        fnMetaObject getMetaObject = (fnMetaObject)vtable[0];
        void* pMetaObject = getMetaObject(pWidget);
        if (pMetaObject)
        {
            const char* className = *(const char**)((uintptr_t)pMetaObject + 4);
            return className;
        }
    }
    return nullptr;
}

// ------------------ Handle getting CQLowerTimestripWidget and hide it + resize parent ------------------
typedef void(__fastcall* fnQWidget_update)(void* ecx, void* edx);
typedef void(__thiscall* fnSetUpdatesEnabled)(void* pWidget, bool update);
typedef void* (__thiscall* fnQObject_parent)(void* pThis);
fnQWidget_update oQWidget_update = nullptr;
TrampolineHook g_QWidgetUpdateHook;
void* g_pTimestripWidgetLowerTimeline = nullptr;
void* g_pTimestripWidgetLowerMotion = nullptr;
void* g_pTimestripWidgetLowerGraph = nullptr;
bool lowerHidden = false;

// class name of a widget's parent is one of ours, false for no parent
static bool ParentIs(void* pWidget, const char* name)
{
    static fnQObject_parent QObject_parent = (fnQObject_parent)GetProcAddress(hQtCore, "?parent@QObject@@QBEPAV1@XZ");
    void* parent = QObject_parent ? QObject_parent(pWidget) : nullptr;
    const char* cls = parent ? GetClassName(parent) : nullptr;
    return cls && strcmp(cls, name) == 0;
}

// watches update() calls until all three lower timestrips showed up, then takes itself out
// every update goes through untouched, it only looks at who's calling
void __fastcall hkQWidget_update(void* pWidget, void* edx)
{
    if (pWidget && !lowerHidden)
    {
        void** vtable = *(void***)pWidget;
        typedef void* (__thiscall* fnMetaObject)(void*);
        fnMetaObject getMetaObject = (fnMetaObject)vtable[0];
        void* pMetaObject = getMetaObject(pWidget);

        if (pMetaObject)
        {
            const char* className = *(const char**)((uintptr_t)pMetaObject + 4);
            if (className && strcmp(className, "CQLowerTimestripWidget") == 0)
            {
                if (ParentIs(pWidget, "CQGraphEditorWindow"))
                    g_pTimestripWidgetLowerGraph = pWidget;
                if (ParentIs(pWidget, "CQTimelineEditor"))
                    g_pTimestripWidgetLowerTimeline = pWidget;
            }

            if (className && strcmp(className, "CQMotionEditorLowerTimestripWidget") == 0)
            {
                g_pTimestripWidgetLowerMotion = pWidget;
            }

            if (g_pTimestripWidgetLowerTimeline && g_pTimestripWidgetLowerMotion && g_pTimestripWidgetLowerGraph) {
                static fnSetUpdatesEnabled QWidget_updatesEnabled = (fnSetUpdatesEnabled)GetProcAddress(hQtGui, "?setUpdatesEnabled@QWidget@@QAEX_N@Z");
                if (QWidget_updatesEnabled)
                {
                    // guarded so the live toggle never touches a dead widget, Qt nulls them
                    typedef void(__cdecl* fnGuard)(void** ptr);
                    fnGuard addGuard = (fnGuard)GetProcAddress(hQtCore, "?addGuard@QMetaObject@@SAXPAPAVQObject@@@Z");
                    addGuard(&g_pTimestripWidgetLowerTimeline);
                    addGuard(&g_pTimestripWidgetLowerMotion);
                    addGuard(&g_pTimestripWidgetLowerGraph);
                    QWidget_updatesEnabled(g_pTimestripWidgetLowerTimeline, !Opt::timelineFPSBoost);
                    QWidget_updatesEnabled(g_pTimestripWidgetLowerMotion, !Opt::timelineFPSBoost);
                    QWidget_updatesEnabled(g_pTimestripWidgetLowerGraph, !Opt::timelineFPSBoost);

                    lowerHidden = true;
                }
            }
        }
    }

    oQWidget_update(pWidget, edx);
    if (lowerHidden)
        g_QWidgetUpdateHook.Remove();
}

bool InstallQWidgetUpdateHook()
{
    uintptr_t addr = (uintptr_t)GetProcAddress(hQtGui, "?update@QWidget@@QAEXXZ");
    if (!g_QWidgetUpdateHook.Install(addr, (void*)&hkQWidget_update, 6))
    {
        OutputDebugStringA("[SFM] Failed to install QWidget::update hook.\n");
        return false;
    }
    oQWidget_update = g_QWidgetUpdateHook.GetOriginal<fnQWidget_update>();
    return true;
}

// timeline number centering patch + lower timestrip updates, flips both ways for the live toggle
// Patch horrible inefficient Timeline numbers centering method out, makes it right aligned but who cares
//Literally saves 5-10 frames
static const uintptr_t kTimelineCenter = 0x19BCAB;
static BYTE g_timelineOrig[17];
void ApplyTimelineBoost()
{
    static bool saved = false;
    if (!saved)
    {
        memcpy(g_timelineOrig, (void*)(ifm_base + kTimelineCenter), sizeof(g_timelineOrig));
        saved = true;
    }
    BYTE nops[sizeof(g_timelineOrig)];
    memset(nops, 0x90, sizeof(nops));
    Patch::WriteBytes((void*)(ifm_base + kTimelineCenter), Opt::timelineFPSBoost ? nops : g_timelineOrig, sizeof(nops));

    // timestrips not found yet = the update hook sets them when it finds them
    if (!lowerHidden)
        return;
    fnSetUpdatesEnabled setUpdates = (fnSetUpdatesEnabled)GetProcAddress(hQtGui, "?setUpdatesEnabled@QWidget@@QAEX_N@Z");
    for (void* w : {g_pTimestripWidgetLowerTimeline, g_pTimestripWidgetLowerMotion, g_pTimestripWidgetLowerGraph})
        if (w)
            setUpdates(w, !Opt::timelineFPSBoost);
}
// -----------------------------------------------------------------------------


// ------------------ Handle the model loader crashing on broken models (stopMDLCrash) ------------------
using fnProcessAnimationDrivenValues = int(__cdecl*)(int, int*, int, int, float*);
static fnProcessAnimationDrivenValues oProcessAnimationDrivenValues = nullptr;
static TrampolineHook g_ProcessAnimHook;
static uintptr_t g_lastFaultRip = 0; 
static int AnimFaultFilter(unsigned int code, EXCEPTION_POINTERS* ep)
{
    if (code != EXCEPTION_ACCESS_VIOLATION) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    g_lastFaultRip = (uintptr_t)ep->ExceptionRecord->ExceptionAddress;
    return EXCEPTION_EXECUTE_HANDLER;
}

static int CallProcessAnimSafe(int a1, int* a2, int a3, int a4, float* a5)
{
    __try
    {
        return oProcessAnimationDrivenValues(a1, a2, a3, a4, a5);
    }
    __except (AnimFaultFilter(GetExceptionCode(), GetExceptionInformation()))
    {
        return 0;
    }
}

static int __cdecl hkProcessAnimationDrivenValues(int a1, int* a2, int a3, int a4, float* a5)
{
    if (!Opt::stopMDLCrash)
        return oProcessAnimationDrivenValues(a1, a2, a3, a4, a5);
    g_lastFaultRip = 0;
    int result = CallProcessAnimSafe(a1, a2, a3, a4, a5);
    if (g_lastFaultRip){
        WarnOverlay::Get().NotifyFault();
    }
    return result;
}

bool InstallProcessAnimHook()
{
    if (!g_ProcessAnimHook.Install(ifm_base + 0x347A40,
        (void*)&hkProcessAnimationDrivenValues, 9))
    {
        OutputDebugStringA("[SFM] Failed to install ProcessAnimationDrivenValues hook\n");
        return false;
    }
    oProcessAnimationDrivenValues =
        g_ProcessAnimHook.GetOriginal<fnProcessAnimationDrivenValues>();
    OutputDebugStringA("[SFM] Installed ProcessAnimationDrivenValues hook\n");
    WarnOverlay::Get().Start();
    return true;
}
// -----------------------------------------------------------------------------


// ------------------ Handle reading the live options ------------------
// boot and the Settings menu both go through here, everything gets read so nothing gets pruned
// windows 11 = build 22000+, RtlGetVersion because GetVersionEx lies without a manifest
static bool IsWindows11()
{
    using fnRtlGetVersion = LONG(WINAPI*)(OSVERSIONINFOW*);
    static const bool win11 = [] {
        auto fn = reinterpret_cast<fnRtlGetVersion>(GetProcAddress(GetModuleHandleA("ntdll.dll"), "RtlGetVersion"));
        OSVERSIONINFOW v = {sizeof(v)};
        return fn && fn(&v) == 0 && v.dwMajorVersion >= 10 && v.dwBuildNumber >= 22000;
    }();
    return win11;
}

static void ReadOptions(Config& cfg)
{
    Opt::memclear = cfg.GetBool("memclear");
    Opt::smartKeyDrag = cfg.GetBool("smartKeyDrag");
    Opt::smartKeyDrag_minMs = cfg.GetInt("smartKeyDrag_minMs", 14);
    Opt::reduceFKLag = cfg.GetBool("reduceFKLag");
    Opt::timelineFPSBoost = cfg.GetBool("timelineFPSBoost");
    Opt::stopMDLCrash = cfg.GetBool("stopMDLCrash");
    Opt::batchMotionPath = cfg.GetBool("batchMotionPath");
    Opt::deferScreenFlush = cfg.GetBool("deferScreenFlush", true);
    Opt::flashGuard = IsWindows11(); // part of deferScreenFlush on win11, not a setting
    Opt::flushAfterGpuSync = cfg.GetBool("flushAfterGpuSync", true); // cfg only, 0 = right before the Present like it used to
    Opt::pathPulseLimit = cfg.GetBool("pathPulseLimit");
    Opt::pathPulseHz = cfg.GetInt("pathPulseHz", 30);
    Opt::editorRepaintFix = cfg.GetBool("editorRepaintFix");
    Opt::lockColumnRepaintFix = cfg.GetBool("lockColumnRepaintFix", true);
    Opt::viewportPaintDedupe = cfg.GetBool("viewportPaintDedupe", true);
    Opt::cameraMouseFix = cfg.GetBool("cameraMouseFix", true);
    Opt::cameraMouseSpeed = (std::clamp)(cfg.GetInt("cameraMouseSpeed", 100), 1, 1000);
    Opt::cameraMouseSmoothMs = (std::clamp)(cfg.GetInt("cameraMouseSmoothMs", 6), 0, 200);
    Opt::aoHalfRes = cfg.GetBool("aoHalfRes", true);
    Opt::aoHalfResRaw = cfg.GetBool("aoHalfResRaw", false) && !Opt::aoHalfRes;
    Opt::aoTemporalPercent = float(atof(cfg.GetString("aoTemporalPercent", "2.0")));
    Opt::aoResolution = cfg.GetInt("aoResolution", 0);
    Opt::attrNameCache = cfg.GetBool("attrNameCache", true);
    Opt::fastExprParse = cfg.GetBool("fastExprParse", true);
    Opt::timerResolution1ms = cfg.GetBool("timerResolution1ms", true);
    Opt::uiPlaybackCap = cfg.GetBool("uiPlaybackCap", true);
    Opt::uiPlaybackCapHz = cfg.GetInt("uiPlaybackCapHz", 60);
    Opt::sfmPriority = cfg.GetBool("sfmPriority", true);
    Opt::keepWindowDC = cfg.GetBool("keepWindowDC", true);
    Opt::cacheDisplayQueries = cfg.GetBool("cacheDisplayQueries", true);
    Opt::skipHiddenPresent = cfg.GetBool("skipHiddenPresent", true);
    Opt::unfocusedFullSpeed = cfg.GetBool("unfocusedFullSpeed", true);
    Opt::cameraFovSync = cfg.GetBool("cameraFovSync", true);
    Opt::fastModelPicker = cfg.GetBool("fastModelPicker", true);
    Opt::elementViewerCap = cfg.GetBool("elementViewerCap", true);
    Opt::elementViewerCapHz = cfg.GetInt("elementViewerCapHz", 30);
    Opt::controlSliderCap = cfg.GetBool("controlSliderCap", true);
    Opt::controlSliderCapHz = cfg.GetInt("controlSliderCapHz", 30);
    Opt::f6AllToggle = cfg.GetBool("f6AllToggle", false);
    Opt::asyncImageExport = cfg.GetBool("asyncImageExport", true);
    Opt::fastPngCompression = cfg.GetBool("fastPngCompression", true);
    Opt::externalPngEncoder = cfg.GetBool("externalPngEncoder", true);
    Opt::warnOverlay = cfg.GetBool("warnOverlay", true);
    Opt::avgFpsCounter = cfg.GetBool("avgFpsCounter", true);
    Opt::volumetricSinglePass = cfg.GetBool("volumetricSinglePass", true);
    Opt::playheadRepaintTrim = cfg.GetBool("playheadRepaintTrim", true);
    Opt::volumetricCutFix = cfg.GetBool("volumetricCutFix", true);
    Opt::fastMotionCurves = cfg.GetBool("fastMotionCurves", true);
    Opt::multicoreViewport = cfg.GetBool("multicoreViewport", false);
    Opt::multicoreExport = cfg.GetBool("multicoreExport", false);
    Opt::volumetricFast = cfg.GetBool("volumetricFast", false);
    Opt::volumetricFastExport = cfg.GetBool("volumetricFastExport", false);
    Opt::videoExport = cfg.GetBool("videoExport", false);
    Opt::videoQuality = (std::clamp)(cfg.GetInt("videoQuality", EncoderProtocol::kDefaultVideoQuality), 0, 100);
    Opt::fastExport = cfg.GetBool("fastExport", true);
    Opt::exportPreview = cfg.GetBool("exportPreview", false);
}

// One list for the live settings API and F6. Numeric tuning and boot-only patches stay as configured.
struct LiveBool
{
    const char* name;
    bool* flag;
};

static constexpr LiveBool kLiveBools[] = {
    {"memclear", &Opt::memclear}, {"smartKeyDrag", &Opt::smartKeyDrag}, {"reduceFKLag", &Opt::reduceFKLag},
    {"timelineFPSBoost", &Opt::timelineFPSBoost}, {"stopMDLCrash", &Opt::stopMDLCrash},
    {"batchMotionPath", &Opt::batchMotionPath},
    {"deferScreenFlush", &Opt::deferScreenFlush}, {"pathPulseLimit", &Opt::pathPulseLimit},
    {"editorRepaintFix", &Opt::editorRepaintFix}, {"viewportPaintDedupe", &Opt::viewportPaintDedupe},
    {"cameraMouseFix", &Opt::cameraMouseFix},
    {"aoHalfRes", &Opt::aoHalfRes}, {"aoHalfResRaw", &Opt::aoHalfResRaw},
    {"attrNameCache", &Opt::attrNameCache}, {"fastExprParse", &Opt::fastExprParse},
    {"timerResolution1ms", &Opt::timerResolution1ms}, {"uiPlaybackCap", &Opt::uiPlaybackCap},
    {"sfmPriority", &Opt::sfmPriority}, {"keepWindowDC", &Opt::keepWindowDC},
    {"cacheDisplayQueries", &Opt::cacheDisplayQueries}, {"skipHiddenPresent", &Opt::skipHiddenPresent},
    {"unfocusedFullSpeed", &Opt::unfocusedFullSpeed}, {"elementViewerCap", &Opt::elementViewerCap},
    {"controlSliderCap", &Opt::controlSliderCap}, {"lockColumnRepaintFix", &Opt::lockColumnRepaintFix},
    {"cameraFovSync", &Opt::cameraFovSync}, {"fastModelPicker", &Opt::fastModelPicker}, {"f6AllToggle", &Opt::f6AllToggle},
    {"asyncImageExport", &Opt::asyncImageExport}, {"fastPngCompression", &Opt::fastPngCompression},
    {"externalPngEncoder", &Opt::externalPngEncoder}, {"warnOverlay", &Opt::warnOverlay},
    {"avgFpsCounter", &Opt::avgFpsCounter}, {"volumetricSinglePass", &Opt::volumetricSinglePass},
    {"playheadRepaintTrim", &Opt::playheadRepaintTrim}, {"volumetricCutFix", &Opt::volumetricCutFix},
    {"fastMotionCurves", &Opt::fastMotionCurves},
    {"multicoreViewport", &Opt::multicoreViewport}, {"multicoreExport", &Opt::multicoreExport},
    {"volumetricFast", &Opt::volumetricFast}, {"volumetricFastExport", &Opt::volumetricFastExport},
    {"videoExport", &Opt::videoExport}, {"fastExport", &Opt::fastExport}, {"exportPreview", &Opt::exportPreview}
};

static bool* FindBool(const char* name)
{
    for (const auto& b : kLiveBools)
        if (name && strcmp(name, b.name) == 0)
            return b.flag;
    return nullptr;
}

// Settings menu reads whats running from here, -1 = not a live option
extern "C" __declspec(dllexport) int Optifilm_GetOption(const char* name)
{
    if (const bool* flag = FindBool(name))
        return *flag ? 1 : 0;
    if (name && strcmp(name, "videoQuality") == 0)
        return Opt::videoQuality;
    if (name && strcmp(name, "smartKeyDrag_minMs") == 0)
        return Opt::smartKeyDrag_minMs;
    if (name && strcmp(name, "pathPulseHz") == 0)
        return Opt::pathPulseHz;
    if (name && strcmp(name, "uiPlaybackCapHz") == 0)
        return Opt::uiPlaybackCapHz;
    if (name && strcmp(name, "aoResolution") == 0)
        return Opt::aoResolution;
    if (name && strcmp(name, "elementViewerCapHz") == 0)
        return Opt::elementViewerCapHz;
    if (name && strcmp(name, "controlSliderCapHz") == 0)
        return Opt::controlSliderCapHz;
    if (name && strcmp(name, "cameraMouseSpeed") == 0)
        return Opt::cameraMouseSpeed;
    if (name && strcmp(name, "cameraMouseSmoothMs") == 0)
        return Opt::cameraMouseSmoothMs;
    return -1;
}

// ------------------ Handle the 1ms timer resolution (timerResolution1ms) ------------------
// SFM's loop sleeps/waits on timers, how fast those wake up depends on the windows timer resolution
// windows only goes to 1ms if some app asks for it (browsers, discord...), otherwise ~15.6ms
// so SFM's pacing changed depending on what else was open, now we ask for 1ms ourselves
static void ApplyTimerResolution()
{
    static bool active = false;
    if (Opt::timerResolution1ms == active)
        return;
    if (Opt::timerResolution1ms)
        timeBeginPeriod(1);
    else
        timeEndPeriod(1);
    active = Opt::timerResolution1ms;
    LOG("1ms timer resolution %s\n", active ? "ON" : "OFF");
}

// ------------------ Handle other apps stealing SFM's fps (sfmPriority) ------------------
// SFM's frame leans on the GPU + compositor way more than games do (GDI copies of every Qt panel)
// so a browser/steam page animating on another monitor, or SFM not being the focused window, costs a lot
// 1. GPU scheduling priority above normal, windows' GPU scheduler runs SFM's work ahead of other apps
// 2. opt out of power throttling, otherwise unfocused SFM can land on slow cores + get lazy timers
// 3. process priority above normal
#ifndef PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION
#define PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION 0x4
#endif

static void ApplyPriority()
{
    static int active = -1;
    if (active == int(Opt::sfmPriority))
        return;
    active = Opt::sfmPriority;

    // D3DKMT_SCHEDULINGPRIORITYCLASS: 2 = normal, 3 = above normal (higher needs admin)
    using fnGpuPriority = LONG(APIENTRY*)(HANDLE process, int priority);
    if (auto gpuPriority = (fnGpuPriority)GetProcAddress(GetModuleHandleA("gdi32.dll"), "D3DKMTSetProcessSchedulingPriorityClass"))
        gpuPriority(GetCurrentProcess(), active ? 3 : 2);

    // ControlMask = what we decide, StateMask 0 = never throttle, ControlMask 0 = let windows decide again
    PROCESS_POWER_THROTTLING_STATE state = {};
    state.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    state.ControlMask = active ? PROCESS_POWER_THROTTLING_EXECUTION_SPEED | PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION : 0;
    state.StateMask = 0;
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &state, sizeof(state));

    SetPriorityClass(GetCurrentProcess(), active ? ABOVE_NORMAL_PRIORITY_CLASS : NORMAL_PRIORITY_CLASS);
    LOG("SFM priority boost %s\n", active ? "ON" : "OFF");
}

// ------------------ Handle the engine slowing down when SFM isn't focused (unfocusedFullSpeed) ------------------
// CEngine::Frame starts with: if (!game->IsActiveApp()) inputsystem->SleepUntilInput(50)
// so every engine frame waits up to 50ms for a new window message while the engine thinks SFM is in the background
// that flag (CGame+52) is set by WM_ACTIVATEAPP on the engine's hidden window, and also forced off
// whenever the engine detaches its input (simulation off), even while SFM is focused
// the jnz that skips the sleep becomes a jmp
static const uintptr_t kFocusSleepJump = 0x1CF368; // jnz short (IsActiveApp) -> jmp short
static const uintptr_t kGameObject = 0x40BD70; // the CGame object, +52 = bool active app

static void ApplyUnfocusedFullSpeed()
{
    BYTE* jump = reinterpret_cast<BYTE*>(engine_base + kFocusSleepJump);
    // test al,al right before, push 32h (the 50ms) where the sleep is
    static const bool ok = engine_base && jump[-2] == 0x84 && jump[-1] == 0xC0 && (jump[0] == 0x75 || jump[0] == 0xEB) &&
                           jump[1] == 0x1A && jump[0x18] == 0x6A && jump[0x19] == 0x32;
    if (!ok)
    {
        static bool logged = false;
        if (!logged)
            LOG("unfocused full speed: engine.dll doesn't match, not applied\n");
        logged = true;
        return;
    }
    BYTE op = Opt::unfocusedFullSpeed ? 0xEB : 0x75;
    if (jump[0] != op)
        Patch::WriteBytes(jump, &op, 1);
}

static void InstallUnfocusedFullSpeed()
{
    ApplyUnfocusedFullSpeed();
    LOG("unfocused full speed installed (now %s), engine thinks SFM is %s\n", Opt::unfocusedFullSpeed ? "ON" : "OFF",
        engine_base && reinterpret_cast<BYTE*>(engine_base + kGameObject)[52] ? "active" : "inactive");
}

// ------------------ Handle the camera FOV lagging a frame behind (cameraFovSync) ------------------
// during playback / scrubbing the fov a frame renders with is the one from the previous render,
// the position is current, so a move + zoom together wobbles. stepping hides it, the paused view re-renders and catches up
// CMovieDoc::SetupRenderState evaluates the scene with one g_pDmElementFramework->Operate() pass,
// something in the fov's chain runs before what feeds it, so the camera's fieldOfView only catches up next pass
// a second Operate right after only reruns operators whose inputs changed in the first, that brings the fov up to date
static const uintptr_t kAfterOperate = 0x2AE7CF; // SetupRenderState, right after the Operate() call
static const uintptr_t kElementFramework = 0xE9CCF8; // ifm's g_pDmElementFramework, vtable +2Ch = Operate()
static SafetyHookMid g_operateHook;

static void OnAfterOperate(safetyhook::Context&)
{
    if (!Opt::cameraFovSync)
        return;
    void* framework = *reinterpret_cast<void**>(ifm_base + kElementFramework);
    if (!framework)
        return;
    using fnOperate = void(__thiscall*)(void*);
    (*reinterpret_cast<fnOperate**>(framework))[0x2C / 4](framework);
}

static void InstallCameraFovSync()
{
    // mov ecx,[fw]; mov edx,[ecx]; mov eax,[edx+2Ch]; call eax | mov ecx,[g_VProfCurrentProfile]
    const BYTE* site = reinterpret_cast<const BYTE*>(ifm_base + kAfterOperate);
    static const BYTE kCall[] = {0x8B, 0x11, 0x8B, 0x42, 0x2C, 0xFF, 0xD0, 0x8B, 0x0D};
    if (memcmp(site - 7, kCall, sizeof(kCall)) != 0 || site[-13] != 0x8B || site[-12] != 0x0D ||
        *reinterpret_cast<const uintptr_t*>(site - 11) != ifm_base + kElementFramework)
    {
        LOG("camera fov sync: ifm.dll doesn't match, not installed\n");
        return;
    }
    g_operateHook = safetyhook::create_mid(reinterpret_cast<void*>(ifm_base + kAfterOperate), OnAfterOperate);
    atexit([] { ForgetIfTargetUnloaded(g_operateHook); });
    LOG("camera fov sync %s (now %s)\n", g_operateHook ? "installed" : "failed", Opt::cameraFovSync ? "ON" : "OFF");
}

static bool g_f6AllOn = true; // false = F6 turned everything off, the cfg values coming back resets it

// ------------------ Handle hooks only being there while they're needed ------------------
// every feature installs at boot, then this takes out every hook whose option(s) are off and puts back the ones
// that are on, so a setting turned off in Settings leaves SFM's original code, no restart
// boot, Settings (Optifilm_ApplyConfig) and F6 all end up here, all on SFM's main thread
static void RefreshF6Key();

static void RefreshHooks()
{
    MulticoreTakeOver(); // some of these free textures the second thread could be drawing with
    Switch(g_QPaintDeviceHook, Opt::memclear);
    Switch(g_QPaintDeviceHook_Asset, Opt::memclear);
    Switch(g_ProcessAnimHook, Opt::stopMDLCrash);
    Switch(g_QWidgetUpdateHook, Opt::timelineFPSBoost); // removes itself once it found the timestrips
    Switch(g_operateHook, Opt::cameraFovSync);
    RefreshSmartKeyDragHooks();
    RefreshPathBatchHooks();
    RefreshPathThrottleHook();
    RefreshRepaintFixHooks();
    RefreshCameraMouseHook();
    RefreshAOHalfResHooks();
    RefreshVolumetricSinglePassHooks();
    RefreshVolumetricCutFixHooks();
    RefreshPlayheadRepaintHooks();
    RefreshMotionCurvesHooks();
    RefreshMulticoreRender();
    RefreshScreenFlushHooks();
    RefreshPlaybackFpsHook();
    RefreshAttrNameCacheHook();
    RefreshExprParseHook();
    RefreshPickerScan();
    RefreshWindowCallHooks();
    RefreshImageExportHooks();
    RefreshMovieSoundHooks();
    RefreshF6Key();
}

// Export Movie controls and test scripts. The caller handles persistence.
extern "C" __declspec(dllexport) void Optifilm_SetOption(const char* name, int value)
{
    if (name && strcmp(name, "videoQuality") == 0)
    {
        Opt::videoQuality = (std::clamp)(value, 0, 100);
        return;
    }
    if (bool* flag = FindBool(name))
    {
        *flag = value != 0;
        RefreshHooks();
    }
}

// Settings menu calls this (ctypes) after saving the cfg
extern "C" __declspec(dllexport) void Optifilm_ApplyConfig()
{
    Config cfg;
    if (!cfg.Load("optifilm.cfg"))
        return;
    const bool timeline = Opt::timelineFPSBoost;
    ReadOptions(cfg);
    g_f6AllOn = true;
    if (Opt::timelineFPSBoost != timeline)
        ApplyTimelineBoost();
    ApplyTimerResolution();
    ApplyPriority();
    ApplyUnfocusedFullSpeed();
    RefreshHooks();
    LOG("options reapplied from the Settings menu\n");
}

// ------------------ Handle F6 all options on/off (f6AllToggle, for comparing) ------------------
// first press turns everything off, next turns everything on, only while SFM is the focused window
// used to poll the key every 50 ms from a thread timer, but WM_TIMER only comes when SFM's message queue is empty,
// so while it was busy (playback, a drag) the timer barely ran and a quick tap fell between two looks = missed.
// now a message hook on SFM's main thread (WH_GETMESSAGE, only that thread, only while the option is on) sees the
// key messages it takes in (only SFM's own, so only while it's focused) and posts the toggle to a message-only window:
// runs from the message loop, not from inside whatever PeekMessage call the key came through.
// WH_KEYBOARD would be called less often, but only for real keyboard input, so it couldnt be tested hidden
// doesnt touch the cfg, any Settings change or a restart puts the real values back
static void SetAllOptions(bool on)
{
    MulticoreTakeOver(); // finish queued draws before changing flags the render thread reads
    for (const auto& option : kLiveBools)
    {
        // keep the hotkey, FPS counter and chosen output format independent of the comparison.
        if (option.flag == &Opt::f6AllToggle || option.flag == &Opt::avgFpsCounter || option.flag == &Opt::videoExport)
            continue;
        // raw and temporal AO are mutually exclusive. All on uses temporal.
        *option.flag = on && option.flag != &Opt::aoHalfResRaw;
    }
    ApplyTimelineBoost();
    ApplyTimerResolution();
    ApplyPriority();
    ApplyUnfocusedFullSpeed();
    RefreshHooks();
    ResetPlaybackFpsAverage();
    LOG("F6: live options %s\n", on ? "ON" : "OFF");
}

constexpr UINT kF6Toggle = WM_APP + 6;
static HHOOK g_f6Hook = nullptr;
static HWND g_f6Wnd = nullptr;

static LRESULT CALLBACK F6WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    if (msg == kF6Toggle)
    {
        if (Opt::f6AllToggle)
        {
            wchar_t title[64] = {};
            GetWindowTextW(GetActiveWindow(), title, _countof(title));
            if (ExportInProgress() || wcsncmp(title, L"Export Movie", 12) == 0)
            {
                LOG("F6: ignored during export setup or rendering\n");
                return 0;
            }
            g_f6AllOn = !g_f6AllOn;
            SetAllOptions(g_f6AllOn);
        }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

// PM_REMOVE = the message is really taken out (not just peeked at), lParam bit 30 = was already down (auto repeat)
static LRESULT CALLBACK F6KeyHook(int code, WPARAM removed, LPARAM lParam)
{
    const MSG* m = reinterpret_cast<const MSG*>(lParam);
    if (code == HC_ACTION && removed == PM_REMOVE && m->message == WM_KEYDOWN && m->wParam == VK_F6 && !(m->lParam & (1 << 30)))
        PostMessageW(g_f6Wnd, kF6Toggle, 0, 0);
    return CallNextHookEx(g_f6Hook, code, removed, lParam);
}

// only while the option is on, main thread (RefreshHooks)
static void RefreshF6Key()
{
    if (!g_f6Wnd)
    {
        WNDCLASSW wc = {};
        wc.lpfnWndProc = F6WndProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"OptifilmF6";
        RegisterClassW(&wc);
        g_f6Wnd = CreateWindowExW(0, wc.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, wc.hInstance, nullptr);
    }
    if (Opt::f6AllToggle && !g_f6Hook && g_f6Wnd)
        g_f6Hook = SetWindowsHookExW(WH_GETMESSAGE, F6KeyHook, nullptr, GetCurrentThreadId());
    else if (!Opt::f6AllToggle && g_f6Hook)
    {
        UnhookWindowsHookEx(g_f6Hook);
        g_f6Hook = nullptr;
    }
}

bool CPlugin_Optifilm::Load(CreateInterfaceFn interfaceFactory, CreateInterfaceFn gameServerFactory)
{
    LOG("Optifilm Patch loading...\n");
    if (ifm_base == NULL)
    {
        LOG("Failed to find ifm\n");
        return false;
    }

    ConnectOptifilmTier1(interfaceFactory);
    cleanupPlugins(std::string(PLUGIN_NAME));
    Config cfg;
    cfg.Load("optifilm.cfg");

    ifm_base = (uintptr_t)GetModuleHandleW(L"ifm.dll");

    // hooks always go in, the flags decide if they do anything
    ReadOptions(cfg);
    InstallQPaintDeviceHook();
    InstallQPaintDeviceHookAsset();
    InstallSmartKeyDrag();
    InstallMotionPathBatching();
    InstallMotionPathPulseLimit();
    InstallViewportEditorRepaintFix();
    InstallViewportPaintDedupe();
    InstallElementViewerCap();
    InstallControlSliderCap();
    InstallLockColumnRepaintFix();
    InstallPlayheadRepaintTrim();
    InstallMotionCurves();
    InstallMulticoreRender();
    InstallCameraMouseFix();
    InstallAOHalfRes();
    InstallVolumetricSinglePass();
    InstallVolumetricCutFix();
    InstallScreenFlushDeferral();
    InstallPathResampleThrottle();
    InstallQWidgetUpdateHook();
    ApplyTimelineBoost();
    InstallProcessAnimHook();
    InstallPlaybackFps();
    InstallAttrNameCache();
    InstallExprParseFix();
    InstallPickerScan();
    ApplyTimerResolution();
    ApplyPriority();
    InstallWindowCallFixes();
    InstallUnfocusedFullSpeed();
    InstallCameraFovSync();
    InstallImageExport();
    InstallMovieSound();
    InstallExportWindow();

    // only matters at boot, restart only
    if (cfg.GetBool("skipResMsg")) {
        BYTE patch[] = { 0x90, 0x90, 0x8B, 0xCE, 0xE8, 0x12,
            0x8C, 0x6D, 0x00, 0x3B, 0x86, 0x2C, 0x04, 0x00,
             0x00 , 0xE9 , 0x8C , 0x00 , 0x00 , 0x00 , 0x90};
        Patch::WriteBytes((void*)(ifm_base + 0x2BE0A5), patch, sizeof(patch));
    }

    // clean out options that dont exist anymore, keep this after the last cfg.Get
    cfg.PruneUnused();

    // Optifilm menu next to Help
    InstallOptifilmMenu((std::filesystem::current_path() / "workshop" / "addons" / "config" / "optifilm.cfg").string());

    // hooks for options that are off come back out (F6's timer too, it's only there while f6AllToggle is on)
    RefreshHooks();

    return true;
}
