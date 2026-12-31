#include "optifilmTier1.h"
#include <cstring>
#include <tier1/tier1.h>

void ConnectOptifilmTier1(CreateInterfaceFn interfaceFactory)
{
    ConnectTier1Libraries(&interfaceFactory, 1);
}

void DisconnectOptifilmTier1()
{
    DisconnectTier1Libraries();
}

bool HasRebuiltStudioMarker(HMODULE studio)
{
    if (!studio || !g_pCVar)
        return false;

    // A plugin declaring the same ConVar must not disable Valve's morph workaround.
    const ConVar* marker = g_pCVar->FindVar("studiorender_build_fp");
    MEMORY_BASIC_INFORMATION info{};
    if (!marker || !VirtualQuery(marker, &info, sizeof(info)) || info.AllocationBase != studio)
        return false;

    // declared default is independent of user edits and the build's version format.
    const char* fingerprint = marker->GetDefault();
    return fingerprint && fingerprint[std::strspn(fingerprint, " \t\r\n")] != '\0';
}
