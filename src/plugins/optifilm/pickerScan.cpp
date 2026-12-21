#include <windows.h>
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>
#include "safetyhook.hpp"
#include "hookLifetime.h"
#include "hookSwitch.h"
#include "plugin.h"
#include "liveOptions.h"
#include "pickerScan.h"

// ------------------ Handle the slow first fill of the model picker (fastModelPicker) ------------------
// SFM's asset pickers (models, and every other picker built the same way) walk the files a slice at a time, 25 ms per
// frame. for every model the walk asks the filesystem for its full path, only to see which mod it's in, and the
// filesystem tries each search path in turn for that. 34784 models here: 8.5 s on the first open, 4.75 s of it that
// lookup, 0.8 s FindNext, ~1.3 s frames between the slices (2026-12-21, gelab pk_time.py)
// SFM's own loop stays, so the folder tree, the order, the duplicates and the mod per model come out the way SFM makes
// them. only the filesystem it asks is ours while a scan runs: one plain walk of the search paths answers FindFirst,
// FindNext, FindIsDirectory, FindClose and RelativePathToFullPath. SFM's 25 ms slices stay too (one go = a frozen
// window for a second and no count going up), they just get through a lot more files each
// search paths with pack files (vpk) aren't walked, those scans stay SFM's own
// OPTIFILM_PICKER_CHECK=<log file>: lab only, asks the real filesystem too and writes down every answer that differs

constexpr uintptr_t kContinueScan = 0x4A3C60; // CAssetCache::ContinueSearchForAssets, thiscall(list, float seconds), true = done
constexpr uintptr_t kFileSystem = 0xF4C76C; // ifm.dll, IFileSystem* g_pFullFileSystem
constexpr uintptr_t kPathId = 0x44; // CAssetCache, const char* path id ("GAME")
// where the scan has just loaded g_pFullFileSystem into ecx and is about to read its vtable
constexpr uintptr_t kSites[] = {0x4A3D01, 0x4A3D1F, 0x4A3D6B, 0x4A3059, 0x4A308A, 0x4A3136, 0x4A32D9};
constexpr uintptr_t kRescanClose = 0x4A334D; // CAssetCache::BeginAssetScan(list, rescan), FindClose of the open find, eax = handle

// IFileSystem slots
constexpr int kRelativePathToFullPath = 15, kGetSearchPath = 16, kFindNext = 31, kFindIsDirectory = 32, kFindClose = 33,
              kFindFirstEx = 34;
constexpr int kFakeHandle = 0x7F000000; // ours are this + slot, the filesystem's own are small numbers

static uintptr_t g_ifm = 0;
static SafetyHookInline g_scanHook;
static SafetyHookMid g_siteHooks[std::size(kSites)], g_rescanHook;
static void* g_realFs = nullptr;
static FILE* g_check = nullptr;
static int g_checkDiffs = 0;

struct Entry
{
    std::string name;
    bool dir;
};

// one folder of the picker's tree, every search path's listing of it one after another, like the filesystem
struct Folder
{
    std::vector<Entry> entries;
    std::unordered_map<std::string, int> firstFile; // lowercase name -> search path it comes from first
    std::unordered_map<std::string, bool> folders; // lowercase names of the subfolders listed so far
    std::vector<int> inPaths; // search paths that have it, known once its parent was listed
    bool pathsKnown = false, listed = false;
};

// one asset list being scanned. SFM scans a slice per frame (so the count goes up while you watch), this lives
// until the scan says it's done
struct Scan
{
    std::vector<std::string> paths; // search paths, with their trailing slash
    std::unordered_map<std::string, Folder> folders; // lowercase relative path, backslashes
    DWORD start = 0, busy = 0;
};
static std::unordered_map<int, Scan> g_scans; // by list handle
static Scan* g_cur = nullptr; // the one whose slice is running

struct Find
{
    const Folder* folder = nullptr;
    size_t at = 0;
    int real = -1; // check mode: the filesystem's own handle for the same find
    bool used = false;
};
static std::vector<Find> g_finds;

template <class R, class... A>
static R CallFs(int slot, A... args)
{
    using Fn = R(__thiscall*)(void*, A...);
    return reinterpret_cast<Fn>((*reinterpret_cast<void***>(g_realFs))[slot])(g_realFs, args...);
}

static std::string Lower(std::string s)
{
    for (char& c : s)
        if (c >= 'A' && c <= 'Z')
            c = char(c + 32);
    return s;
}

static std::string Slashes(std::string s)
{
    std::replace(s.begin(), s.end(), '/', '\\');
    while (!s.empty() && s.back() == '\\')
        s.pop_back();
    return s;
}

static std::wstring Wide(const std::string& s)
{
    std::wstring w(MultiByteToWideChar(CP_ACP, 0, s.c_str(), -1, nullptr, 0), L'\0');
    MultiByteToWideChar(CP_ACP, 0, s.c_str(), -1, w.data(), int(w.size()));
    w.pop_back();
    return w;
}

static std::string Narrow(const wchar_t* w)
{
    std::string s(WideCharToMultiByte(CP_ACP, 0, w, -1, nullptr, 0, nullptr, nullptr), '\0');
    WideCharToMultiByte(CP_ACP, 0, w, -1, s.data(), int(s.size()), nullptr, nullptr);
    s.pop_back();
    return s;
}

// the search paths for this id, false when one of them is a pack file (vpk / zip) we can't walk
static bool ReadSearchPaths(const char* pathId, std::vector<std::string>& paths)
{
    std::vector<char> buf(1 << 16);
    const int n = CallFs<int>(kGetSearchPath, pathId, true, buf.data(), int(buf.size()));
    if (n <= 0 || n >= int(buf.size()))
        return false;
    for (const char* p = buf.data(); *p;)
    {
        const char* end = strchr(p, ';');
        std::string path(p, end ? end - p : strlen(p));
        if (!path.empty())
        {
            if (path.back() != '\\' && path.back() != '/')
                return false; // a pack file
            paths.push_back(path);
        }
        if (!end)
            break;
        p = end + 1;
    }
    return !paths.empty();
}

// lists one folder in the search paths that have it (all of them when its parent wasn't listed by us)
static void List(const std::string& rel, Folder& folder)
{
    std::vector<int> all;
    if (!folder.pathsKnown)
        for (int i = 0; i < int(g_cur->paths.size()); ++i)
            all.push_back(i);
    for (int i : folder.pathsKnown ? folder.inPaths : all)
    {
        WIN32_FIND_DATAW fd;
        const HANDLE h = FindFirstFileExW(Wide(g_cur->paths[i] + rel + "\\*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch,
                                          nullptr, FIND_FIRST_EX_LARGE_FETCH);
        if (h == INVALID_HANDLE_VALUE)
            continue;
        do
        {
            Entry e{Narrow(fd.cFileName), (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0};
            if (e.dir && e.name != "." && e.name != "..")
            {
                Folder& child = g_cur->folders[Lower(rel + "\\" + e.name)];
                child.pathsKnown = true;
                child.inPaths.push_back(i);
            }
            // a folder or file that's in several search paths is listed once, the first one, like the filesystem does
            // folders listed again also make SFM walk them again with everything in it, per level, until its folder tree overflows (CUtlNTree overflow)
            if (e.dir ? !folder.folders.emplace(Lower(e.name), true).second : !folder.firstFile.emplace(Lower(e.name), i).second)
                continue;
            folder.entries.push_back(std::move(e));
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
}

static const Folder* FolderOf(const std::string& rel)
{
    Folder& folder = g_cur->folders[Lower(rel)];
    if (!folder.listed)
    {
        folder.listed = true;
        List(rel, folder);
    }
    return &folder;
}

static void Diff(const char* what, const char* ours, const char* real)
{
    if (++g_checkDiffs <= 40)
        fprintf(g_check, "%s: ours '%s' real '%s'\n", what, ours ? ours : "(null)", real ? real : "(null)");
}

static void Same(const char* what, const char* ours, const char* real)
{
    if (!g_check)
        return;
    if ((ours == nullptr) != (real == nullptr) || (ours && strcmp(ours, real) != 0))
        Diff(what, ours, real);
}

static Find* FindOf(int handle)
{
    const int i = handle - kFakeHandle;
    return i >= 0 && i < int(g_finds.size()) && g_finds[i].used ? &g_finds[i] : nullptr;
}

static const char* Current(Find& f)
{
    return f.at < f.folder->entries.size() ? f.folder->entries[f.at].name.c_str() : nullptr;
}

// the fake filesystem: same slots, thiscall, only what the scan calls
static const char* __fastcall fsFindFirstEx(void*, void*, const char* wildcard, const char* pathId, int* handle)
{
    std::string dir = Slashes(wildcard);
    const bool all = dir.size() >= 2 && dir.compare(dir.size() - 2, 2, "\\*") == 0;
    const Folder* folder = all ? FolderOf(dir.substr(0, dir.size() - 2)) : nullptr;
    if (!all)
        return CallFs<const char*>(kFindFirstEx, wildcard, pathId, handle); // not a folder listing, the filesystem's own
    int real = -1;
    const char* realName = g_check ? CallFs<const char*>(kFindFirstEx, wildcard, pathId, &real) : nullptr;
    if (!folder || folder->entries.empty())
    {
        Same("FindFirstEx", nullptr, realName);
        if (g_check && real != -1)
            CallFs<void>(kFindClose, real);
        *handle = -1;
        return nullptr;
    }
    size_t slot = 0;
    while (slot < g_finds.size() && g_finds[slot].used)
        ++slot;
    if (slot == g_finds.size())
        g_finds.emplace_back();
    g_finds[slot] = {folder, 0, real, true};
    *handle = kFakeHandle + int(slot);
    Same("FindFirstEx", Current(g_finds[slot]), realName);
    return Current(g_finds[slot]);
}

static const char* __fastcall fsFindNext(void*, void*, int handle)
{
    Find* f = FindOf(handle);
    if (!f)
        return CallFs<const char*>(kFindNext, handle);
    ++f->at;
    if (g_check && f->real != -1)
        Same("FindNext", Current(*f), CallFs<const char*>(kFindNext, f->real));
    return Current(*f);
}

static bool __fastcall fsFindIsDirectory(void*, void*, int handle)
{
    Find* f = FindOf(handle);
    if (!f)
        return CallFs<bool>(kFindIsDirectory, handle);
    const bool dir = f->at < f->folder->entries.size() && f->folder->entries[f->at].dir;
    if (g_check && f->real != -1 && CallFs<bool>(kFindIsDirectory, f->real) != dir)
        Diff("FindIsDirectory", Current(*f), dir ? "real says file" : "real says folder");
    return dir;
}

static void __fastcall fsFindClose(void*, void*, int handle)
{
    Find* f = FindOf(handle);
    if (!f)
    {
        if (handle != -1)
            CallFs<void>(kFindClose, handle);
        return;
    }
    if (g_check && f->real != -1)
        CallFs<void>(kFindClose, f->real);
    f->used = false;
}

static const char* __fastcall fsRelativePathToFullPath(void*, void*, const char* file, const char* pathId, char* out, int size, int filter,
                                                       int* type)
{
    const std::string rel = Slashes(file);
    const size_t cut = rel.find_last_of('\\');
    const Folder* folder = filter == 0 && !type && cut != std::string::npos ? FolderOf(rel.substr(0, cut)) : nullptr;
    auto it = folder ? folder->firstFile.find(Lower(rel.substr(cut + 1))) : decltype(folder->firstFile.end()){};
    if (!folder || it == folder->firstFile.end() || int(g_cur->paths[it->second].size() + rel.size()) >= size)
        return CallFs<const char*>(kRelativePathToFullPath, file, pathId, out, size, filter, type);
    const std::string full = g_cur->paths[it->second] + rel;
    memcpy(out, full.c_str(), full.size() + 1);
    if (g_check)
    {
        std::vector<char> real(size);
        Same("RelativePathToFullPath", out, CallFs<const char*>(kRelativePathToFullPath, file, pathId, real.data(), size, filter, type)
                                                ? real.data()
                                                : nullptr);
    }
    return out;
}

static void* g_fakeVtable[64];
static void* g_fakeFs = g_fakeVtable;

static void OnSite(safetyhook::Context32& ctx)
{
    if (g_cur && ctx.ecx == reinterpret_cast<uintptr_t>(g_realFs))
        ctx.ecx = reinterpret_cast<uintptr_t>(&g_fakeFs);
}

// the Rescan button closes the list's open find right away: ours when one of our scans is halfway
// the scan starts over after, so what we listed for it goes too
static void OnRescanClose(safetyhook::Context32& ctx)
{
    if (!FindOf(int(ctx.eax)) || ctx.ecx != reinterpret_cast<uintptr_t>(g_realFs))
        return;
    ctx.ecx = reinterpret_cast<uintptr_t>(&g_fakeFs);
    g_scans.erase(int(*reinterpret_cast<uint16_t*>(ctx.ebp + 8)));
}

static bool __fastcall hkContinueScan(void* cache, void*, int list, float seconds)
{
    g_realFs = *reinterpret_cast<void**>(g_ifm + kFileSystem);
    auto it = g_scans.find(list);
    if (it == g_scans.end())
    {
        Scan scan;
        const char* pathId = *reinterpret_cast<const char**>(reinterpret_cast<uintptr_t>(cache) + kPathId);
        if (!Opt::fastModelPicker || !g_realFs || !ReadSearchPaths(pathId, scan.paths))
            return g_scanHook.unsafe_thiscall<bool>(cache, list, seconds);
        scan.start = GetTickCount();
        it = g_scans.emplace(list, std::move(scan)).first;
    }
    const DWORD start = GetTickCount();
    if (const char* log = getenv("OPTIFILM_PICKER_CHECK"))
        g_check = fopen(log, "a");
    g_cur = &it->second;
    // SFM's own slice length, the window keeps drawing. except the first one: SFM asks for 250 ms there (25 ms after), and
    // the window is only drawn after that tick, empty (white) until then.
    const bool done = g_scanHook.unsafe_thiscall<bool>(cache, list, (std::min)(seconds, 0.025f));
    g_cur = nullptr;
    it->second.busy += GetTickCount() - start;
    if (g_check)
    {
        fprintf(g_check, "slice: %d differences so far\n", g_checkDiffs);
        fclose(g_check);
        g_check = nullptr;
    }
    if (done)
    {
        LOG("model picker: scan done, %lu ms working, %lu ms in all, %zu folders\n", it->second.busy, GetTickCount() - it->second.start,
            it->second.folders.size());
        g_scans.erase(it); // the next scan (Rescan button) walks the disk again
    }
    return done;
}

bool InstallPickerScan()
{
    g_ifm = reinterpret_cast<uintptr_t>(GetModuleHandleW(L"ifm.dll"));
    if (!g_ifm)
        return false;
    static const BYTE kScanStart[] = {0x55, 0x8B, 0xEC, 0x81, 0xEC, 0x18, 0x01, 0x00, 0x00, 0xA1};
    if (memcmp(reinterpret_cast<void*>(g_ifm + kContinueScan), kScanStart, sizeof(kScanStart)) != 0)
    {
        LOG("model picker scan: ifm.dll doesn't match, not installed\n");
        return false;
    }
    // each site: mov ecx,[g_pFullFileSystem] right before, then mov eax/edx,[ecx]
    for (uintptr_t site : {kSites[0], kSites[1], kSites[2], kSites[3], kSites[4], kSites[5], kSites[6], kRescanClose})
    {
        const BYTE* p = reinterpret_cast<const BYTE*>(g_ifm + site);
        if (p[-6] != 0x8B || p[-5] != 0x0D || *reinterpret_cast<const uintptr_t*>(p - 4) != g_ifm + kFileSystem || p[0] != 0x8B ||
            (p[1] != 0x01 && p[1] != 0x11))
        {
            LOG("model picker scan: call site %X doesn't match, not installed\n", unsigned(site));
            return false;
        }
    }
    g_fakeVtable[kFindFirstEx] = reinterpret_cast<void*>(&fsFindFirstEx);
    g_fakeVtable[kFindNext] = reinterpret_cast<void*>(&fsFindNext);
    g_fakeVtable[kFindIsDirectory] = reinterpret_cast<void*>(&fsFindIsDirectory);
    g_fakeVtable[kFindClose] = reinterpret_cast<void*>(&fsFindClose);
    g_fakeVtable[kRelativePathToFullPath] = reinterpret_cast<void*>(&fsRelativePathToFullPath);
    const auto off = safetyhook::InlineHook::StartDisabled;
    g_scanHook = safetyhook::create_inline(reinterpret_cast<void*>(g_ifm + kContinueScan), reinterpret_cast<void*>(&hkContinueScan), off);
    bool ok = bool(g_scanHook);
    for (size_t i = 0; i < std::size(kSites); ++i)
    {
        g_siteHooks[i] = safetyhook::create_mid(reinterpret_cast<void*>(g_ifm + kSites[i]), OnSite, safetyhook::MidHook::StartDisabled);
        ok = ok && bool(g_siteHooks[i]);
    }
    g_rescanHook = safetyhook::create_mid(reinterpret_cast<void*>(g_ifm + kRescanClose), OnRescanClose, safetyhook::MidHook::StartDisabled);
    ok = ok && bool(g_rescanHook);
    atexit([] {
        ForgetIfTargetUnloaded(g_rescanHook);
        ForgetIfTargetUnloaded(g_scanHook);
        for (SafetyHookMid& h : g_siteHooks)
            ForgetIfTargetUnloaded(h);
    });
    if (ok)
        LOG("model picker scan installed\n");
    else
        LOG("model picker scan: hooks failed\n");
    return ok;
}

void RefreshPickerScan()
{
    // a scan that's halfway holds one of our find handles, the hooks stay until it's done (new scans check the option)
    const bool on = Opt::fastModelPicker || !g_scans.empty();
    Switch(g_scanHook, on);
    Switch(g_rescanHook, on);
    for (SafetyHookMid& h : g_siteHooks)
        Switch(h, on);
}
// -----------------------------------------------------------------------------
