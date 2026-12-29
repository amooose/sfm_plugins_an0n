#include <windows.h>
#include <d3d9.h>
#include <cstdint>
#include <cstring>
#include <deque>
#include <vector>
#include "plugin.h"
#include "safetyhook.hpp"
#include "hookLifetime.h"
#include "hookSwitch.h"
#include "frameReadback.h"
#include "liveOptions.h"
#include "playbackFps.h"
#include "pythonBridge.h"

// ------------------ Handle waiting for the graphics card in movie exports (fastExport) ------------------
// SFM draws a frame, copies it out of the graphics card right away (= waits until it's completely drawn), converts it twice,
// then scales the whole thing into the progress window. in light scenes that was most of the export
// we let SFM start the copy but keep the surface instead of reading it, and come back for it once the card is done
// nothing gets shown while it runs either: no viewport, SFM's main window stands still, and the progress window is small
// and has no picture unless its Show preview box is checked (exportPreview)

extern uintptr_t ifm_base;

// CMovieDoc's export frame write (0x2B6610)
constexpr uintptr_t kBeforeRead = 0x2B67A2; // about to call ReadPixels, ebp-0x314 = videoTarget, esi = the document
// lea ecx,[ecx*3]; cmp ecx,eax: red/blue swap of ecx bytes, ecx = 0 skips it. the loop itself starts 7 bytes on, the hook's
// 5 bytes must not reach it
constexpr uintptr_t kSwapLoop = 0x2B6EA9;
constexpr uintptr_t kProgressWindow = 0x14F9D0; // its constructor (parent, title, document, w, h)
constexpr uintptr_t kPreview = 0x14F7A0; // progress window: show these pixels (BGR, w, h)
constexpr uintptr_t kProgress = 0x14F860; // progress window: bar + time left (0 - 1)
constexpr uintptr_t kViewportPaint = 0x1AAD30; // CQViewportArea::paintEvent, presents the viewport
constexpr int kVideoTargetPng = 5;
// what SFM asks before it burns the shot name into the picture
constexpr uintptr_t kRenderSettings = 0x28BEE0;
constexpr uintptr_t kFindAttr = 0x35DD50;
constexpr uintptr_t kAttrBool = 0x58790;
constexpr uintptr_t kHardwareSyncVar = 0x105BD4; // materialsystem, ConVar* of mat_forcehardwaresync, BeginFrame reads it
// shaderapidx9
constexpr uintptr_t kCreateOffscreen = 0xDC90; // device wrapper's CreateOffscreenPlainSurface
constexpr uintptr_t kReadSurface = 0x13E90; // locks the surface, converts it into the caller's buffer

constexpr DWORD kProgressMs = 100;
constexpr DWORD kPreviewMs = 100;
constexpr int kSlots = 5; // surfaces
constexpr int kSlotsBig = 3; // over 16 MB each, SFM only has so much address space
constexpr int kMaxOnCard = 2; // frames we leave the card to finish


enum class State { Free, Current, OnCard, Sending, Sent };
struct Slot
{
    IDirect3DSurface9* surface = nullptr;
    UINT width = 0, height = 0;
    D3DFORMAT format = D3DFMT_UNKNOWN;
    State state = State::Free; // Sending -> Sent is the sender thread's, everything else the main thread's
    ReadbackFrame frame = {};
};
static Slot g_slots[kSlots];
static std::deque<Slot*> g_onCard; // main thread, oldest first
static std::deque<Slot*> g_toSend; // g_lock
static SRWLOCK g_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE g_haveFrame = CONDITION_VARIABLE_INIT, g_frameSent = CONDITION_VARIABLE_INIT;
static HANDLE g_sender = nullptr;

static bool g_armed = false; // inside SFM's ReadPixels for a frame we want
static Slot* g_current = nullptr; // the frame being written, its pixels aren't in SFM's buffer
static DWORD g_lastProgress = 0, g_lastPreview = 0;
static void* g_window = nullptr; // progress window, for the frame being written

static bool (*g_ready)() = nullptr;
static void (*g_send)(const ReadbackFrame&) = nullptr;
static void (*g_releaseName)(void*) = nullptr;

static SafetyHookMid g_beforeReadHook, g_swapHook;
static SafetyHookInline g_windowHook, g_viewportHook, g_progressHook, g_previewHook, g_createHook, g_readHook;

static DWORD WINAPI Sender(LPVOID)
{
    for (;;)
    {
        AcquireSRWLockExclusive(&g_lock);
        while (g_toSend.empty())
            SleepConditionVariableSRW(&g_haveFrame, &g_lock, INFINITE, 0);
        Slot* s = g_toSend.front();
        g_toSend.pop_front();
        ReleaseSRWLockExclusive(&g_lock);

        g_send(s->frame);
        g_releaseName(s->frame.name);

        AcquireSRWLockExclusive(&g_lock);
        s->state = State::Sent;
        ReleaseSRWLockExclusive(&g_lock);
        WakeAllConditionVariable(&g_frameSent);
    }
}

// a finished frame for the progress window, 10 times a second
static void ShowPreview(const ReadbackFrame& f)
{
    const DWORD now = GetTickCount();
    if (!Opt::exportPreview || !g_window || now - g_lastPreview < kPreviewMs)
        return;
    const int w = f.width & ~3; // SFM hands it to Qt without a row size, so rows have to be whole dwords
    if (w <= 0 || f.height <= 0)
        return;
    g_lastPreview = now;
    std::vector<unsigned char> bgr(size_t(w) * f.height * 3);
    unsigned char* out = bgr.data();
    for (int y = 0; y < f.height; ++y)
    {
        const unsigned char* in = f.pixels + size_t(f.stride) * y;
        for (int x = 0; x < w; ++x, in += 4, out += 3)
        {
            out[0] = in[0];
            out[1] = in[1];
            out[2] = in[2];
        }
    }
    g_previewHook.thiscall<void>(g_window, static_cast<const unsigned char*>(bgr.data()), w, f.height); // Qt copies it
}

// all but the newest `keep` frames go to the sender, the card has had time to finish those. asking whether it has instead
// (D3DLOCK_DONOTWAIT) costs 3 ms a frame with DXVK, it waits for its own thread first
static void Collect(size_t keep)
{
    while (g_onCard.size() > keep)
    {
        Slot* s = g_onCard.front();
        D3DLOCKED_RECT r = {};
        const HRESULT hr = s->surface->LockRect(&r, nullptr, D3DLOCK_READONLY);
        g_onCard.pop_front();
        if (FAILED(hr))
        {
            LOG("export readback: a frame couldn't be read (%08X)\n", unsigned(hr));
            s->frame.pixels = nullptr; // the sender counts it as missing
        }
        else
        {
            s->frame.pixels = static_cast<const unsigned char*>(r.pBits);
            s->frame.stride = r.Pitch;
            ShowPreview(s->frame);
        }
        AcquireSRWLockExclusive(&g_lock);
        s->state = State::Sending;
        g_toSend.push_back(s);
        ReleaseSRWLockExclusive(&g_lock);
        WakeConditionVariable(&g_haveFrame);
    }
}

// sent frames' surfaces can be used again (D3D calls stay on the main thread)
static void Recycle()
{
    for (Slot& s : g_slots)
    {
        AcquireSRWLockShared(&g_lock);
        const bool sent = s.state == State::Sent;
        ReleaseSRWLockShared(&g_lock);
        if (!sent)
            continue;
        if (s.frame.pixels)
            s.surface->UnlockRect();
        s.frame = {};
        s.state = State::Free;
    }
}

static bool Sending()
{
    for (const Slot& s : g_slots)
        if (s.state == State::Sending)
            return true;
    return false;
}

static Slot* FreeSlot(UINT w, UINT h, D3DFORMAT format)
{
    const int count = w * h * 4 > (16u << 20) ? kSlotsBig : kSlots;
    for (;;)
    {
        Recycle();
        Slot* empty = nullptr;
        for (int i = 0; i < count; ++i)
        {
            Slot& s = g_slots[i];
            if (s.state != State::Free)
                continue;
            if (s.surface && s.width == w && s.height == h && s.format == format)
                return &s;
            empty = &s;
        }
        if (empty)
        {
            if (empty->surface)
                empty->surface->Release();
            *empty = {};
            return empty;
        }
        // all in use: the oldest one has to come off the card, or the sender has to finish one
        AcquireSRWLockExclusive(&g_lock);
        const bool sending = Sending();
        if (sending)
            SleepConditionVariableSRW(&g_frameSent, &g_lock, 1000, 0);
        ReleaseSRWLockExclusive(&g_lock);
        if (!sending)
            Collect(g_onCard.empty() ? 0 : g_onCard.size() - 1);
    }
}

void FinishReadback()
{
    Collect(0);
    AcquireSRWLockExclusive(&g_lock);
    while (Sending())
        SleepConditionVariableSRW(&g_frameSent, &g_lock, 1000, 0);
    ReleaseSRWLockExclusive(&g_lock);
    Recycle();
    for (Slot& s : g_slots)
    {
        if (s.surface)
            s.surface->Release();
        s = {};
    }
    g_current = nullptr;
}

// ---- shaderapidx9 ----
// SFM makes a new surface for every single frame, ours get used over and over
static HRESULT __fastcall hkCreateOffscreen(void* self, void*, UINT w, UINT h, D3DFORMAT format, D3DPOOL pool,
                                            IDirect3DSurface9** out, HANDLE* shared)
{
    if (!g_armed || g_current || pool != D3DPOOL_SYSTEMMEM || shared || !out ||
        (format != D3DFMT_A8R8G8B8 && format != D3DFMT_X8R8G8B8))
        return g_createHook.thiscall<HRESULT>(self, w, h, format, pool, out, shared);
    Slot* s = FreeSlot(w, h, format);
    if (!s->surface)
    {
        HRESULT hr = g_createHook.thiscall<HRESULT>(self, w, h, format, pool, &s->surface, shared);
        if (FAILED(hr))
        {
            // out of memory: give back what we hold and let SFM do this one its own way
            s->surface = nullptr;
            FinishReadback();
            return g_createHook.thiscall<HRESULT>(self, w, h, format, pool, out, shared);
        }
        s->width = w;
        s->height = h;
        s->format = format;
    }
    s->state = State::Current;
    g_current = s;
    s->surface->AddRef(); // the caller's
    *out = s->surface;
    return D3D_OK;
}

struct RectXywh
{
    int x, y, w, h;
};

static void __fastcall hkReadSurface(void* self, void*, IDirect3DSurface9* surface, const RectXywh* rect, void* data,
                                     int surfaceFormat, int dataFormat, int stride)
{
    if (g_armed && g_current && g_current->surface == surface && rect && !rect->x && !rect->y &&
        rect->w == int(g_current->width) && rect->h == int(g_current->height))
    {
        g_armed = false; // taken, ReadbackTookFrame puts it in line
        return;
    }
    g_readHook.thiscall<void>(self, surface, rect, data, surfaceFormat, dataFormat, stride);
}

// ---- windows ----
using fnFind = void*(__cdecl*)(HWND window);
using fnSetUpdates = void(__thiscall*)(void* widget, bool on);
using fnUpdatesEnabled = bool(__thiscall*)(void* widget);
static fnFind QWidget_find = nullptr;
static fnSetUpdates QWidget_setUpdatesEnabled = nullptr;
static fnUpdatesEnabled QWidget_updatesEnabled = nullptr;
struct Frozen
{
    HWND hwnd;
    void* widget;
};
static std::vector<Frozen> g_frozen;
static int* g_syncValue = nullptr; // mat_forcehardwaresync's int, while it's ours
static int g_syncWas = 0;
static bool g_quiet = false;
static bool g_fastExport = false;

static BOOL CALLBACK FreezeWindow(HWND hwnd, LPARAM progress)
{
    void* w = QWidget_find(hwnd);
    if (!w || w == reinterpret_cast<void*>(progress) || !IsWindowVisible(hwnd) || !QWidget_updatesEnabled(w))
        return TRUE;
    QWidget_setUpdatesEnabled(w, false);
    g_frozen.push_back({hwnd, w});
    return TRUE;
}

// every SFM window but the progress window stops drawing, and the engine stops waiting for the graphics card every frame
static void GoQuiet(void* progress)
{
    if (g_quiet)
        return;
    g_quiet = true;
    if (QWidget_find && QWidget_setUpdatesEnabled && QWidget_updatesEnabled)
        EnumThreadWindows(GetCurrentThreadId(), FreezeWindow, reinterpret_cast<LPARAM>(progress));
    if (const uintptr_t ms = reinterpret_cast<uintptr_t>(GetModuleHandleA("materialsystem.dll")))
    {
        const uintptr_t var = *reinterpret_cast<const uintptr_t*>(ms + kHardwareSyncVar);
        g_syncValue = reinterpret_cast<int*>(var + 0x30);
        g_syncWas = *g_syncValue;
        *g_syncValue = 0;
    }
}

static void EndQuiet()
{
    if (!g_quiet)
        return;
    g_quiet = false;
    for (const Frozen& f : g_frozen)
        if (QWidget_find(f.hwnd) == f.widget) // still there
            QWidget_setUpdatesEnabled(f.widget, true);
    g_frozen.clear();
    if (g_syncValue)
        *g_syncValue = g_syncWas;
    g_syncValue = nullptr;
}

// ---- ifm's frame write ----
static bool ShotNameInPicture(uintptr_t doc)
{
    const uintptr_t settings = reinterpret_cast<uintptr_t(__thiscall*)(uintptr_t)>(ifm_base + kRenderSettings)(doc);
    if (!settings)
        return false;
    const uintptr_t attr =
        reinterpret_cast<uintptr_t(__thiscall*)(uintptr_t, const char*)>(ifm_base + kFindAttr)(settings, "showShotIDOverlay");
    return attr && *reinterpret_cast<const bool*(__thiscall*)(uintptr_t)>(ifm_base + kAttrBool)(attr);
}

static void DropCurrent()
{
    if (g_current && g_current->state == State::Current)
        g_current->state = State::Free;
    g_current = nullptr;
}

static void BeforeRead(SafetyHookContext& ctx)
{
    DropCurrent();
    g_window = nullptr;
    g_armed = g_fastExport && SfmExportingMovie() && *reinterpret_cast<const int*>(ctx.ebp - 0x314) == kVideoTargetPng &&
              !ShotNameInPicture(ctx.esi) && g_ready();
}

// no pixels in SFM's buffer, nothing to swap
static void BeforeSwap(SafetyHookContext& ctx)
{
    if (g_armed) // it never got to reading the surface
        DropCurrent();
    g_armed = false;
    if (g_current)
        ctx.ecx = 0;
}

static bool Quiet()
{
    return g_fastExport && SfmExportingMovie();
}

static void __fastcall hkPreview(void* window, void*, const unsigned char* pixels, int w, int h)
{
    if (Quiet())
    {
        GoQuiet(window);
        if (!Opt::exportPreview)
            return;
        if (g_current && !g_armed)
        {
            g_window = window; // these pixels aren't here yet, ShowPreview does it with a frame that is
            return;
        }
        const DWORD now = GetTickCount();
        if (now - g_lastPreview < kPreviewMs)
            return;
        g_lastPreview = now;
    }
    g_previewHook.thiscall<void>(window, pixels, w, h);
}

// before it's shown for the first time: smaller, with the Show preview box (optifilmMenu.cpp)
static void* __fastcall hkProgressWindow(void* self, void*, void* parent, const char* title, void* doc, int w, int h)
{
    void* result = g_windowHook.thiscall<void*>(self, parent, title, doc, w, h);
    if (g_fastExport)
        RunPythonString("import __main__\nif hasattr(__main__, '_optifilm_progress'): __main__._optifilm_progress()\n");
    return result;
}

static void __fastcall hkProgress(void* window, void*, float done)
{
    const DWORD now = GetTickCount();
    if (Quiet() && now - g_lastProgress < kProgressMs)
        return;
    g_lastProgress = now;
    g_progressHook.thiscall<void>(window, done);
}

static void __fastcall hkViewportPaint(void* widget, void*, void* event)
{
    if (!Quiet())
        g_viewportHook.thiscall<void>(widget, event);
}

// the driver collects work and only hands it over when it feels like it, or when somebody waits for it. get it going now
static void SubmitFrame(IDirect3DSurface9* surface)
{
    IDirect3DDevice9* device = nullptr;
    IDirect3DQuery9* query = nullptr;
    if (FAILED(surface->GetDevice(&device)))
        return;
    if (SUCCEEDED(device->CreateQuery(D3DQUERYTYPE_EVENT, &query)))
    {
        query->Issue(D3DISSUE_END);
        BOOL done = FALSE;
        query->GetData(&done, sizeof(done), D3DGETDATA_FLUSH);
        query->Release();
    }
    device->Release();
}

bool ReadbackTookFrame(void* name, int quality)
{
    Slot* s = g_current;
    g_current = nullptr;
    if (!s)
    {
        AcquireSRWLockShared(&g_lock);
        const bool sending = Sending();
        ReleaseSRWLockShared(&g_lock);
        if (!g_onCard.empty() || sending)
            FinishReadback(); // this one goes SFM's way, the ones before it first
        return false;
    }
    s->frame = {nullptr, 0, int(s->width), int(s->height), name, quality};
    InterlockedIncrement(static_cast<volatile LONG*>(name));
    s->state = State::OnCard;
    SubmitFrame(s->surface);
    g_onCard.push_back(s);
    Collect(kMaxOnCard);
    return true;
}

void ReadbackExportOver()
{
    FinishReadback();
    g_window = nullptr;
    g_armed = g_fastExport = false; // don't freeze again during SFM's own EndLayoff
    EndQuiet();
}

bool InstallFrameReadback(bool (*ready)(), void (*send)(const ReadbackFrame& frame), void (*releaseName)(void* name))
{
    g_ready = ready;
    g_send = send;
    g_releaseName = releaseName;
    const uintptr_t shaderApi = reinterpret_cast<uintptr_t>(GetModuleHandleA("shaderapidx9.dll"));
    struct { uintptr_t at; BYTE bytes[8]; } checks[] = {
        {ifm_base + kBeforeRead, {0x50, 0x8B, 0x86, 0x34, 0x02, 0x00, 0x00, 0x6A}},
        {ifm_base + kSwapLoop, {0x8D, 0x0C, 0x49, 0x3B, 0xC8, 0x7E, 0x31, 0x8B}},
        {ifm_base + kProgressWindow, {0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x14, 0x53, 0x56}},
        {ifm_base + kPreview, {0x55, 0x8B, 0xEC, 0x8B, 0x55, 0x0C, 0x83, 0xEC}},
        {ifm_base + kProgress, {0x55, 0x8B, 0xEC, 0x81, 0xEC, 0x0C, 0x01, 0x00}},
        {ifm_base + kViewportPaint, {0x55, 0x8B, 0xEC, 0x81, 0xEC, 0x18, 0x01, 0x00}},
        {shaderApi + kCreateOffscreen, {0x55, 0x8B, 0xEC, 0x56, 0x8B, 0xF1, 0xE8, 0xB5}},
        {shaderApi + kReadSurface, {0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x1C, 0xA1, 0x70}}};
    // the last bytes of the shaderapi ones are the start of an address, it moves with the dll
    for (const auto& c : checks)
        if (!shaderApi || memcmp(reinterpret_cast<const void*>(c.at), c.bytes, 7) != 0)
        {
            LOG("export readback: ifm.dll / shaderapidx9.dll doesn't match, not installed\n");
            return false;
        }
    if (HMODULE qtGui = GetModuleHandleA("QtGui4.dll"))
    {
        QWidget_find = reinterpret_cast<fnFind>(GetProcAddress(qtGui, "?find@QWidget@@SAPAV1@PAUHWND__@@@Z"));
        QWidget_setUpdatesEnabled = reinterpret_cast<fnSetUpdates>(GetProcAddress(qtGui, "?setUpdatesEnabled@QWidget@@QAEX_N@Z"));
        QWidget_updatesEnabled = reinterpret_cast<fnUpdatesEnabled>(GetProcAddress(qtGui, "?updatesEnabled@QWidget@@QBE_NXZ"));
    }
    g_sender = CreateThread(nullptr, 0, Sender, nullptr, 0, nullptr);
    if (!g_sender)
        return false;
    g_createHook = safetyhook::create_inline(reinterpret_cast<void*>(shaderApi + kCreateOffscreen), reinterpret_cast<void*>(&hkCreateOffscreen));
    g_readHook = safetyhook::create_inline(reinterpret_cast<void*>(shaderApi + kReadSurface), reinterpret_cast<void*>(&hkReadSurface));
    g_previewHook = safetyhook::create_inline(reinterpret_cast<void*>(ifm_base + kPreview), reinterpret_cast<void*>(&hkPreview));
    g_windowHook = safetyhook::create_inline(reinterpret_cast<void*>(ifm_base + kProgressWindow), reinterpret_cast<void*>(&hkProgressWindow));
    g_progressHook = safetyhook::create_inline(reinterpret_cast<void*>(ifm_base + kProgress), reinterpret_cast<void*>(&hkProgress));
    g_viewportHook = safetyhook::create_inline(reinterpret_cast<void*>(ifm_base + kViewportPaint), reinterpret_cast<void*>(&hkViewportPaint));
    g_swapHook = safetyhook::create_mid(reinterpret_cast<void*>(ifm_base + kSwapLoop), BeforeSwap);
    if (g_createHook && g_readHook && g_previewHook && g_swapHook) // last, nothing gets taken without the others
        g_beforeReadHook = safetyhook::create_mid(reinterpret_cast<void*>(ifm_base + kBeforeRead), BeforeRead);
    atexit([] {
        ForgetIfTargetUnloaded(g_createHook);
        ForgetIfTargetUnloaded(g_readHook);
        ForgetIfTargetUnloaded(g_previewHook);
        ForgetIfTargetUnloaded(g_viewportHook);
        ForgetIfTargetUnloaded(g_progressHook);
        ForgetIfTargetUnloaded(g_windowHook);
        ForgetIfTargetUnloaded(g_swapHook);
        ForgetIfTargetUnloaded(g_beforeReadHook);
    });
    LOG("export readback %s\n", g_beforeReadHook ? "installed" : "failed");
    return bool(g_beforeReadHook);
}

// main thread, between exports only. preview visibility stays live
void RefreshFrameReadbackHooks()
{
    const bool on = Opt::fastExport && bool(g_beforeReadHook);
    g_fastExport = on;
    Switch(g_createHook, on);
    Switch(g_readHook, on);
    Switch(g_previewHook, on);
    Switch(g_viewportHook, on);
    Switch(g_progressHook, on);
    Switch(g_windowHook, on);
    Switch(g_swapHook, on);
    Switch(g_beforeReadHook, on);
}
// -----------------------------------------------------------------------------
