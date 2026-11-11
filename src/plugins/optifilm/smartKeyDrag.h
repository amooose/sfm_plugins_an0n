#pragma once

// smart key drag, min time between drag updates = Opt::smartKeyDrag_minMs
bool InstallSmartKeyDrag();
void RefreshSmartKeyDragHooks(); // hooked only while Opt::smartKeyDrag is on
