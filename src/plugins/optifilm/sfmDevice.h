#pragma once
#include <d3d9.h>

// SFM's own D3D9 device (shaderapidx9's g_pD3DDevice), nullptr if it isnt there yet
// we use this instead of making a throwaway device, other plugins that grab every new device would end up holding our dead one
IDirect3DDevice9* GetSfmDevice();

// runs cb with SFM's device, right away if it exists or from a waiter thread once it shows up
void WhenSfmDeviceReady(void (*cb)(IDirect3DDevice9* dev));

// Reset + DrawIndexedPrimitive are hooked once in here and shared: two safetyhook hooks on one function cant be
// switched on their own, turning the older one off puts SFM's bytes back and takes the newer one out with it
// draw returns true = it drew that call itself, reset = let go of D3DPOOL_DEFAULT stuff before the device resets
using DeviceDrawFn = bool (*)(IDirect3DDevice9* dev, D3DPRIMITIVETYPE type, INT base, UINT minIndex, UINT numVerts,
                              UINT startIndex, UINT primCount);
using DeviceResetFn = void (*)(IDirect3DDevice9* dev);

// Install time (main thread), returns the id for SetDeviceUser, users start off
int AddDeviceUser(DeviceDrawFn draw, DeviceResetFn reset);
// main thread, the hooks are only in SFM's code while some user is on
void SetDeviceUser(int id, bool on);
// SFM's own DrawIndexedPrimitive, for the users' draws
HRESULT SfmDrawIndexed(IDirect3DDevice9* dev, D3DPRIMITIVETYPE type, INT base, UINT minIndex, UINT numVerts, UINT startIndex,
                       UINT primCount);
