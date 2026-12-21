#pragma once

// fast first fill of SFM's model picker (and the other asset pickers), on/off = Opt::fastModelPicker
bool InstallPickerScan();
void RefreshPickerScan(); // hooked only while it's on
