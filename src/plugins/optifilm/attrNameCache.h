#pragma once

// cache attribute name -> id for ifm's string literals, on/off = Opt::attrNameCache
bool InstallAttrNameCache();
void RefreshAttrNameCacheHook(); // vtable slot points at us only while it's on
