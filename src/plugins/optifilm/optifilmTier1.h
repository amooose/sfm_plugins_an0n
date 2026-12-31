#pragma once

#include <windows.h>
#include <interface.h>

void ConnectOptifilmTier1(CreateInterfaceFn interfaceFactory);
void DisconnectOptifilmTier1();
bool HasRebuiltStudioMarker(HMODULE studio);
