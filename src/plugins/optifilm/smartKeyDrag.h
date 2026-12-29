#pragma once

// smart key drag, min time between drag updates = Opt::smartKeyDrag_minMs
bool InstallSmartKeyDrag();
void RefreshSmartKeyDragHooks(); // switches move and mouse hooks, shared release stays installed
void ShutdownSmartKeyDrag();
