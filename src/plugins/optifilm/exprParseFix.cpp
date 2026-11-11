#include <windows.h>
#include <cstdint>
#include <cstring>
#include "plugin.h"
#include <TrampolineHook.h>
#include "hookSwitch.h"
#include "exprParseFix.h"
#include "liveOptions.h"

// ------------------ Handle slow expression parsing (fastExprParse) ------------------
// rig expression operators + flex rules reparse their formula text every evaluation, so every frame
// at each token the parser checks keywords (abs, sqrt, sin...) with V_stristr_prefix
// which runs the CRT's locale aware tolower on every char, ~200ms per 6s of heavy playback
// same check with a plain A-Z lowercase instead, SFM runs in the C locale so the result is identical

extern uintptr_t ifm_base;

namespace {

constexpr uintptr_t kStristrPrefix = 0x9752F0; // V_stristr_prefix, cdecl char* (str, prefix)

using fnPrefix = char*(__cdecl*)(char* str, const char* prefix);
fnPrefix       oPrefix = nullptr;
TrampolineHook g_hook;

inline char Lower(char c)
{
    return (c >= 'A' && c <= 'Z') ? char(c + 32) : c;
}

// str starts with prefix (any case) -> pointer just past it, else nullptr
char* __cdecl hkPrefix(char* str, const char* prefix)
{
    if (!Opt::fastExprParse)
        return oPrefix(str, prefix);
    for (; *prefix; ++str, ++prefix)
        if (Lower(*str) != Lower(*prefix))
            return nullptr;
    return str;
}

} // namespace

bool InstallExprParseFix()
{
    // push ebp; mov ebp,esp; push ebx; mov ebx,[ebp+0Ch]
    static const unsigned char kPrologue[] = {0x55, 0x8B, 0xEC, 0x53, 0x8B, 0x5D, 0x0C};
    if (std::memcmp(reinterpret_cast<void*>(ifm_base + kStristrPrefix), kPrologue, sizeof(kPrologue)) != 0)
    {
        LOG("expression parse fix: ifm.dll doesn't match, not installed\n");
        return false;
    }
    if (!g_hook.Install(ifm_base + kStristrPrefix, (void*)&hkPrefix, sizeof(kPrologue)))
        return false;
    oPrefix = g_hook.GetOriginal<fnPrefix>();
    LOG("expression parse fix installed\n");
    return true;
}

void RefreshExprParseHook()
{
    Switch(g_hook, Opt::fastExprParse);
}
// -----------------------------------------------------------------------------
