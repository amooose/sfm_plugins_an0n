#include <windows.h>
#include <cstdint>
#include <cstring>
#include <cmath>
#include "plugin.h"
#include <TrampolineHook.h>
#include "hookSwitch.h"
#include "smartKeyDrag.h"
#include "graphKeyRelease.h"
#include "liveOptions.h"

// ------------------ Handle smarter graph editor key dragging (smartKeyDrag) ------------------
// SFM redoes the whole drag from the start on every mouse move (undo last move, re-apply, refresh viewport)
// so we only keep the newest mouse pos and apply it at most every interval, a timer applies the last one
// release + redo are left alone so the final key positions are always exact

extern uintptr_t ifm_base;

constexpr uintptr_t kMouseMoveEvent = 0xD3C60;
constexpr uintptr_t kMouseReleaseEvent = 0xD3B90;
constexpr uint32_t kDragMode = 0x168; // int, 0 = not dragging
constexpr uint32_t kAnchorX = 0x1AC; // drag start, pixels
constexpr uint32_t kAnchorY = 0x1B0;
constexpr size_t kMouseEventSize = 40; // sizeof(QMouseEvent), Qt 4.8 (SFM allocates 40)
constexpr UINT_PTR kTimerId = 1;

// Key drags actually go through CMoveGraphEditorKeysOperation Move/End, not mouseMoveEvent
// op+0x14 = window's ICSFMOperationWidget (window+0x24), window+0x98 = CQGraphEditorView
constexpr uintptr_t kOpMove = 0x197050;
constexpr uint32_t kOpWidget = 0x14;
constexpr uint32_t kWidgetToWnd = 0x24;
constexpr uint32_t kWndView = 0x98;
constexpr uintptr_t kViewVtable = 0xAAE45C; // CQGraphEditorView main vtable

using fnOpMove = void(__thiscall*)(void* op, int* pos, int modifiers);
static fnOpMove oOpMove = nullptr;
static TrampolineHook g_opMoveHook;

using fnMouseEvent = void(__thiscall*)(void* view, void* event);
static fnMouseEvent oMouseMove = nullptr;
static fnMouseEvent oMouseRelease = nullptr;
static TrampolineHook g_moveHook;
static TrampolineHook g_releaseHook;

struct PendingMove
{
    bool pending = false;
    void* view = nullptr;
    int mode = 0, anchorX = 0, anchorY = 0; // which drag it belongs to
    unsigned char event[kMouseEventSize];
    // op move instead of a mouse event (op != nullptr)
    void* op = nullptr;
    uintptr_t opVtable = 0;
    int pos[2] = {};
    int modifiers = 0;
};
static PendingMove g_pend;

static LARGE_INTEGER g_freq = {};
static double g_lastApply = -1e9;
static double g_lastCost = 0.0;
static HWND g_timerWnd = nullptr;
static bool g_timerArmed = false;

static double Now()
{
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return double(t.QuadPart) / double(g_freq.QuadPart);
}

static int ReadInt(void* view, uint32_t off)
{
    return *reinterpret_cast<int*>(static_cast<char*>(view) + off);
}

// checks the memory first so a bad pointer never raises an exception
// (other plugins' crash handlers see those even when we catch them and write a dump)
static bool Readable(uintptr_t addr)
{
    MEMORY_BASIC_INFORMATION mbi{};
    if (addr < 0x10000 || !VirtualQuery(reinterpret_cast<void*>(addr), &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT ||
        (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)))
        return false;
    return reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize - addr >= sizeof(uintptr_t);
}

static bool SafeRead(uintptr_t addr, uintptr_t& out)
{
    if (!Readable(addr))
        return false;
    __try
    {
        out = *reinterpret_cast<uintptr_t*>(addr);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

// graph view the op drives, nullptr if it isnt a graph editor op
static void* ViewOfOp(void* op)
{
    uintptr_t widget = 0, view = 0, vtbl = 0;
    if (!SafeRead(reinterpret_cast<uintptr_t>(op) + kOpWidget, widget) || !widget ||
        !SafeRead(widget - kWidgetToWnd + kWndView, view) || !view || !SafeRead(view, vtbl) ||
        vtbl != ifm_base + kViewVtable)
        return nullptr;
    return reinterpret_cast<void*>(view);
}

static bool OpStillValid()
{
    uintptr_t vtbl = 0;
    return SafeRead(reinterpret_cast<uintptr_t>(g_pend.op), vtbl) && vtbl == g_pend.opVtable &&
           ViewOfOp(g_pend.op) == g_pend.view;
}

static double Interval()
{
    const double minInterval = (Opt::smartKeyDrag_minMs > 0 ? Opt::smartKeyDrag_minMs : 1) / 1000.0;
    return g_lastCost > minInterval ? g_lastCost : minInterval;
}

static void Apply()
{
    if (!g_pend.pending)
        return;
    g_pend.pending = false;
    void* view = g_pend.view;
    // only if its still the same drag
    if (ReadInt(view, kDragMode) != g_pend.mode || ReadInt(view, kAnchorX) != g_pend.anchorX ||
        ReadInt(view, kAnchorY) != g_pend.anchorY)
        return;

    const double t0 = Now();
    if (g_pend.op)
    {
        // op gets cleared in End, also make sure its still the same object
        if (!OpStillValid())
            return;
        oOpMove(g_pend.op, g_pend.pos, g_pend.modifiers);
    }
    else
        oMouseMove(view, g_pend.event);
    const double t1 = Now();
    g_lastApply = t1;
    g_lastCost = t1 - t0;
}

static void ArmTimer();

static LRESULT CALLBACK TimerWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    if (msg == WM_TIMER && wParam == kTimerId)
    {
        KillTimer(hwnd, kTimerId);
        g_timerArmed = false;
        if (g_pend.pending)
        {
            if (Now() - g_lastApply >= Interval())
                Apply();
            else
                ArmTimer();
        }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

// timer window is made on the GUI thread so WM_TIMER runs there too
static void ArmTimer()
{
    if (g_timerArmed)
        return;
    if (!g_timerWnd)
    {
        WNDCLASSW wc = {};
        wc.lpfnWndProc = TimerWndProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"optifilm_smartKeyDrag";
        RegisterClassW(&wc);
        g_timerWnd = CreateWindowExW(0, wc.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr,
                                     wc.hInstance, nullptr);
        if (!g_timerWnd)
        {
            Apply(); // no timer, dont leave a move hanging
            return;
        }
    }
    const double wait = Interval() - (Now() - g_lastApply);
    UINT ms = wait > 0.0 ? static_cast<UINT>(std::ceil(wait * 1000.0)) : 1;
    if (SetTimer(g_timerWnd, kTimerId, ms, nullptr))
        g_timerArmed = true;
    else
        Apply();
}

// keep newest move, apply now if interval passed otherwise on the timer
static void Hold(void* view, int mode)
{
    g_pend.view = view;
    g_pend.mode = mode;
    g_pend.anchorX = ReadInt(view, kAnchorX);
    g_pend.anchorY = ReadInt(view, kAnchorY);
    g_pend.pending = true;
    if (Now() - g_lastApply >= Interval())
        Apply();
    else
        ArmTimer();
}

static void __fastcall hkMouseMoveEvent(void* view, void* /*edx*/, void* event)
{
    const int mode = ReadInt(view, kDragMode);
    if (!mode || !event || !Opt::smartKeyDrag)
    {
        oMouseMove(view, event);
        return;
    }
    if (g_pend.pending && (g_pend.view != view || g_pend.op))
        Apply();

    std::memcpy(g_pend.event, event, kMouseEventSize);
    g_pend.op = nullptr;
    Hold(view, mode);
}

static void __fastcall hkOpMove(void* op, void* /*edx*/, int* pos, int modifiers)
{
    void* view = ViewOfOp(op);
    const int mode = view ? ReadInt(view, kDragMode) : 0;
    if (!mode || !pos || !Opt::smartKeyDrag)
    {
        oOpMove(op, pos, modifiers);
        return;
    }
    if (g_pend.pending && (g_pend.view != view || g_pend.op != op))
        Apply();

    SafeRead(reinterpret_cast<uintptr_t>(op), g_pend.opVtable);
    g_pend.op = op;
    g_pend.pos[0] = pos[0];
    g_pend.pos[1] = pos[1];
    g_pend.modifiers = modifiers;
    Hold(view, mode);
}

static void BeforeKeyRelease(void* op)
{
    // End applies the final pos itself so a pending move is stale
    if (g_pend.op == op)
    {
        g_pend.pending = false;
        g_pend.op = nullptr;
    }
}

static void __fastcall hkMouseReleaseEvent(void* view, void* /*edx*/, void* event)
{
    // release applies the final pos itself so a pending move is stale
    if (g_pend.view == view)
        g_pend.pending = false;
    oMouseRelease(view, event);
}

static bool PrologueIs(uintptr_t addr)
{
    static const unsigned char kPrologue[] = {0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x08}; // push ebp; mov ebp,esp; sub esp,8
    return std::memcmp(reinterpret_cast<void*>(addr), kPrologue, sizeof(kPrologue)) == 0;
}

bool InstallSmartKeyDrag()
{
    QueryPerformanceFrequency(&g_freq);

    const uintptr_t move = ifm_base + kMouseMoveEvent;
    const uintptr_t release = ifm_base + kMouseReleaseEvent;
    if (!PrologueIs(move) || !PrologueIs(release))
    {
        LOG("smart key drag: CQGraphEditorView mouse handlers don't match this ifm.dll, not installed\n");
        return false;
    }
    if (!g_releaseHook.Install(release, (void*)&hkMouseReleaseEvent, 6))
        return false;
    oMouseRelease = g_releaseHook.GetOriginal<fnMouseEvent>();
    if (!g_moveHook.Install(move, (void*)&hkMouseMoveEvent, 6))
    {
        g_releaseHook.Remove();
        return false;
    }
    oMouseMove = g_moveHook.GetOriginal<fnMouseEvent>();

    static const unsigned char kOpMovePrologue[] = {0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x18}; // sub esp,18h
    if (std::memcmp(reinterpret_cast<void*>(ifm_base + kOpMove), kOpMovePrologue, 6) != 0 ||
        !GraphKeyRelease::Subscribe(ifm_base, GraphKeyRelease::Phase::Before, &BeforeKeyRelease))
    {
        LOG("smart key drag: mouse events only, key move or shared release unavailable\n");
        return false;
    }
    if (!g_opMoveHook.Install(ifm_base + kOpMove, (void*)&hkOpMove, 6))
    {
        GraphKeyRelease::Unsubscribe();
        LOG("smart key drag: mouse events only, key move hook failed\n");
        return false;
    }
    oOpMove = g_opMoveHook.GetOriginal<fnOpMove>();
    LOG("smart key drag installed (mouse events and key operations, shared key release)\n");
    return true;
}

// a held move goes in before the hooks come out, so the drag never ends up a step behind
void RefreshSmartKeyDragHooks()
{
    if (!Opt::smartKeyDrag && g_pend.pending)
        Apply();
    // The shared release must stay in place for Graphfix, even with smart dragging off.
    for (TrampolineHook* h : {&g_moveHook, &g_releaseHook, &g_opMoveHook})
        Switch(*h, Opt::smartKeyDrag);
}

void ShutdownSmartKeyDrag()
{
    g_pend = {};
    if (g_timerWnd)
    {
        KillTimer(g_timerWnd, kTimerId);
        DestroyWindow(g_timerWnd);
        UnregisterClassW(L"optifilm_smartKeyDrag", GetModuleHandleW(nullptr));
        g_timerWnd = nullptr;
        g_timerArmed = false;
    }
    g_opMoveHook.Remove();
    g_moveHook.Remove();
    g_releaseHook.Remove();
    GraphKeyRelease::Unsubscribe();
}
// -----------------------------------------------------------------------------
