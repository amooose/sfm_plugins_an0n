#pragma once

// override materials keep their own colors with multicore on, part of multicoreRender.cpp
bool InstallMulticoreMaterials(bool (*queueing)()); // false = dlls don't match
void RefreshMulticoreMaterials(bool on); // main thread, nothing queued
void MulticoreMaterialsKeep(bool keep); // true while we switch to one thread ourselves
void MulticoreWait(); // multicoreRender.cpp, until the second thread is done with the frame before this one
