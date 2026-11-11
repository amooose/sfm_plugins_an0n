#pragma once

// Lets injected C++ code run Python strings through SFM's OWN, already-running embedded Python
// interpreter (python27.dll -- confirmed live in the process at
// G:\...\SourceFilmmaker\game\bin\python27.dll), the same interpreter instance the in-app script
// console uses. Deliberately uses only the standard, public CPython C API (Py_IsInitialized,
// PyGILState_Ensure/Release, PyRun_SimpleString) resolved via GetProcAddress against the module
// SFM has already loaded and initialized -- no reverse-engineered SFM-internal offsets, no
// guessing at internal pipeline functions. This is the safest capability added this session:
// nothing here touches SFM's own code paths directly, just a stable, documented API surface.

// Resolves the CPython API functions from the already-loaded python27.dll. Safe to call multiple
// times (idempotent). Returns false if python27.dll isn't loaded yet or a required export is
// missing -- call again later if this returns false early during plugin load, since SFM may not
// have finished its own Python init yet.
bool InitPythonBridge();

// Runs a string of Python code in the interpreter's __main__ module namespace -- the same
// execution context SFM's own script console uses, so it has full access to the sfm/sfmApp
// module bindings and current DME session state.
//
// MUST be called from SFM's own main thread, confirmed via live testing this session: calling it
// from a separately-created background thread (optifilm.cpp's KeyMonitorThread) hung that thread
// permanently inside this call (the rest of SFM stayed responsive -- only the calling thread got
// stuck). PyGILState_Ensure() is documented as safe from a thread Python doesn't know about, but
// SFM likely has its own locking/assumptions around when Python gets called that a raw cross-
// thread GIL acquisition bypasses -- use RequestPythonString/PumpPendingPythonRequests below
// instead of calling this directly from any thread that isn't confirmed to be SFM's main one
// (i.e. one already running inside a hook injected into real SFM code, not a thread this plugin
// created itself).
//
// Returns false if the bridge isn't initialized, Python isn't initialized, or the code raised an
// exception (PyRun_SimpleString itself prints the traceback to SFM's own stdout/console in that
// case -- this only reports success/failure, it doesn't capture the exception text).
bool RunPythonString(const char* code);

// Thread-safe: queues code to run on the next PumpPendingPythonRequests() call instead of running
// it immediately. Call this from any thread (e.g. KeyMonitorThread) instead of RunPythonString
// directly. Only the single most recently queued string is kept -- if called again before the
// previous request is pumped, the earlier one is dropped.
void RequestPythonString(const char* code);

// Call every tick from a hook confirmed to run on SFM's own main thread (e.g. graphEditor_
// Stability.cpp's onFrameTick). If a request is pending (from RequestPythonString), runs it via
// RunPythonString and clears the pending flag. No-op if nothing is pending.
void PumpPendingPythonRequests();
