#pragma once

// ------------------ Handle running python in SFM's own interpreter ------------------
// same python27.dll the script console uses, only the public CPython API (GetProcAddress), no SFM offsets
// main thread only, calling it from a thread we made hangs that thread
// -----------------------------------------------------------------------------

// finds the CPython functions, false if python27.dll isn't loaded yet (fine to call again later)
bool InitPythonBridge();

// python27.dll is loaded and the interpreter is up
bool PythonReady();

// runs code in __main__ like the script console does, false if python isn't up or the code raised
// (the traceback goes to SFM's console)
bool RunPythonString(const char* code);
