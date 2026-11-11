#include <windows.h>
#include <atomic>
#include <mutex>
#include <string>
#include "pythonBridge.h"

// PyGILState_STATE is a small enum in the real Python headers; the actual CPython ABI passes/
// returns it as a plain int-sized value, so a bare int here is binary-compatible without needing
// Python.h.
using fnPy_IsInitialized = int(__cdecl*)();
using fnPyGILState_Ensure = int(__cdecl*)();
using fnPyGILState_Release = void(__cdecl*)(int);
using fnPyRun_SimpleString = int(__cdecl*)(const char*);

static fnPy_IsInitialized Py_IsInitialized_ = nullptr;
static fnPyGILState_Ensure PyGILState_Ensure_ = nullptr;
static fnPyGILState_Release PyGILState_Release_ = nullptr;
static fnPyRun_SimpleString PyRun_SimpleString_ = nullptr;

bool InitPythonBridge()
{
    if (Py_IsInitialized_ && PyGILState_Ensure_ && PyGILState_Release_ && PyRun_SimpleString_)
        return true; // already resolved

    HMODULE hPython = GetModuleHandleW(L"python27.dll");
    if (!hPython)
    {
        OutputDebugStringA("[SFM] InitPythonBridge: python27.dll not loaded yet\n");
        return false;
    }

    Py_IsInitialized_ = reinterpret_cast<fnPy_IsInitialized>(GetProcAddress(hPython, "Py_IsInitialized"));
    PyGILState_Ensure_ = reinterpret_cast<fnPyGILState_Ensure>(GetProcAddress(hPython, "PyGILState_Ensure"));
    PyGILState_Release_ = reinterpret_cast<fnPyGILState_Release>(GetProcAddress(hPython, "PyGILState_Release"));
    PyRun_SimpleString_ = reinterpret_cast<fnPyRun_SimpleString>(GetProcAddress(hPython, "PyRun_SimpleString"));

    if (!Py_IsInitialized_ || !PyGILState_Ensure_ || !PyGILState_Release_ || !PyRun_SimpleString_)
    {
        OutputDebugStringA("[SFM] InitPythonBridge: failed to resolve one or more CPython exports\n");
        Py_IsInitialized_ = nullptr;
        PyGILState_Ensure_ = nullptr;
        PyGILState_Release_ = nullptr;
        PyRun_SimpleString_ = nullptr;
        return false;
    }

    OutputDebugStringA("[SFM] Python bridge initialized (python27.dll)\n");
    return true;
}

bool RunPythonString(const char* code)
{
    if (!InitPythonBridge())
        return false;

    if (!Py_IsInitialized_())
    {
        OutputDebugStringA("[SFM] RunPythonString: interpreter not initialized\n");
        return false;
    }

    int gstate = PyGILState_Ensure_();
    int result = PyRun_SimpleString_(code);
    PyGILState_Release_(gstate);

    if (result != 0)
        OutputDebugStringA("[SFM] RunPythonString: script raised an exception (see SFM's own console/stdout)\n");

    return result == 0;
}

static std::mutex g_pendingMutex;
static std::string g_pendingCode;
static std::atomic<bool> g_hasPending{ false };

void RequestPythonString(const char* code)
{
    std::lock_guard<std::mutex> lock(g_pendingMutex);
    g_pendingCode = code;
    g_hasPending.store(true);
}

void PumpPendingPythonRequests()
{
    if (!g_hasPending.load())
        return;

    std::string code;
    {
        std::lock_guard<std::mutex> lock(g_pendingMutex);
        code = g_pendingCode;
        g_hasPending.store(false);
    }

    RunPythonString(code.c_str());
}
