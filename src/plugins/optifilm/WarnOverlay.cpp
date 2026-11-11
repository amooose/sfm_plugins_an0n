#include "WarnOverlay.h"
#include "liveOptions.h"
#include "pythonBridge.h"

// ------------------ Handle the MDL picker crash warning (warnOverlay) ------------------
// a QLabel inside SFM's own "Select .MDL File" dialog, next to Open/Cancel, so it moves + closes with the dialog
// a 100ms main thread timer shows it while faults keep coming and hides it 250ms after they stop,
// python only runs when it flips, not every fault

extern volatile ULONG g_lastFaultTick;

namespace {

const char* kShow = R"PY(
def _of_mdl_warn():
    from PySide import QtGui
    for d in QtGui.QApplication.topLevelWidgets():
        if d.isVisible() and d.windowTitle().lower().startswith('select .mdl'):
            l = d.findChild(QtGui.QLabel, 'optifilmMdlWarn')
            if l is None:
                l = QtGui.QLabel('This MDL will crash SFM if loaded!', d)
                l.setObjectName('optifilmMdlWarn')
                l.setStyleSheet('color: #ff5050; font-weight: bold;')
            l.adjustSize()
            l.move(16, d.height() - l.height() - 24)
            l.show()
            l.raise_()
_of_mdl_warn()
)PY";

const char* kHide = R"PY(
def _of_mdl_warn():
    from PySide import QtGui
    for d in QtGui.QApplication.topLevelWidgets():
        l = d.findChild(QtGui.QLabel, 'optifilmMdlWarn')
        if l is not None:
            l.hide()
_of_mdl_warn()
)PY";

bool g_shown = false;

void CALLBACK Tick(HWND, UINT, UINT_PTR, DWORD)
{
    const bool want = Opt::warnOverlay && g_lastFaultTick && GetTickCount() - g_lastFaultTick < 250;
    if (want == g_shown)
        return;
    g_shown = want;
    RunPythonString(want ? kShow : kHide);
}

} // namespace

WarnOverlay& WarnOverlay::Get()
{
    static WarnOverlay s_instance;
    return s_instance;
}

void WarnOverlay::Start()
{
    static bool started = false;
    if (started)
        return;
    started = true;
    InitPythonBridge();
    SetTimer(nullptr, 0, 100, &Tick); // thread timer, SFM's main thread message pump runs it (dialogs included)
}

void WarnOverlay::NotifyFault()
{
    g_lastFaultTick = GetTickCount();
}
// -----------------------------------------------------------------------------
