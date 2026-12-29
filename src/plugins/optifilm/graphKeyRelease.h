#pragma once
#include <cstdint>

namespace GraphKeyRelease {
enum class Phase : int { Before, After };
using Callback = void(__cdecl*)(void* operation);
bool Subscribe(uintptr_t ifm, Phase phase, Callback callback);
void Unsubscribe();
}
