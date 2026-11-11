#pragma once
#include <d3d9.h>

// SFM's own D3D9 device (shaderapidx9's g_pD3DDevice), nullptr if it isnt there yet
// we use this instead of making a throwaway device, other plugins that grab every new device would end up holding our dead one
IDirect3DDevice9* GetSfmDevice();

// runs cb with SFM's device, right away if it exists or from a waiter thread once it shows up
void WhenSfmDeviceReady(void (*cb)(IDirect3DDevice9* dev));
