#pragma once
#include <windows.h>
#include <cstdint>
#include <utility>

// safetyhook unhooks in its destructors on unload, but SFM has usually unloaded ifm/Qt by then
// and writing to that memory crashes on exit (process hangs), so hooks whose target is gone get leaked instead
// call from an atexit handler registered after the hooks are made

inline bool HookTargetLoaded(uintptr_t address)
{
    HMODULE module = nullptr;
    return address &&
           GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                              reinterpret_cast<LPCSTR>(address), &module);
}

template <class Hook>
void ForgetIfTargetUnloaded(Hook& hook)
{
    if (hook && !HookTargetLoaded(hook.target_address()))
        new Hook(std::move(hook));
}
