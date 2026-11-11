#include <windows.h>
#include <intrin.h>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include "plugin.h"
#include "safetyhook.hpp"
#include "hookLifetime.h"
#include "hookSwitch.h"
#include "imageExport.h"
#include "encoderProtocol.h"
#include "liveOptions.h"

// ------------------ Handle slow PNG / JPG exports (asyncImageExport, fastPngCompression, externalPngEncoder) ------------------
// SFM writes every exported frame with QImage::save on the main thread, profiled: PNG compression was 97% of a 4K export
// (4s a frame, rendering the 8 samples took 70ms). the save from SFM's frame write gets handed off instead:
// 1. externalPngEncoder + optifilm_resources/optifilm_encoder.exe there: PNGs go to that 64 bit process (fpng, every core),
//    frames wait in its memory, not SFM's 32 bit address space
// 2. otherwise (or JPG, or the encoder died): a copy is queued for worker threads in here using Qt's own writer,
//    capped at kBudget since it all sits in SFM's address space
// EndLayoff waits until every frame is on disk. TGA exports dont go through QImage::save, they're untouched

extern uintptr_t ifm_base;

namespace {

constexpr uintptr_t kWriteFrame     = 0x2B6610; // CMovieDoc export frame write, calls QImage::save for png / jpg
constexpr uintptr_t kWriteFrameSize = 0xFA8;
constexpr uintptr_t kEndLayoff      = 0x2B5190; // CMovieDoc::EndLayoff, finished or cancelled
constexpr size_t    kBudget         = 160u << 20; // bytes of queued + compressing images inside SFM
constexpr int       kMaxWorkers     = 8;
constexpr int       kFastQuality    = 85; // Qt maps png quality 0..100 to zlib level 9..0, 85 = level 1
constexpr int       kFormatRGB888   = 13; // QImage::Format_RGB888, what SFM's export uses

// Qt types we only pass around: QImage is vptr + painters + d (12 bytes), QString is its Data*
// QString::Data: atomic ref, alloc, size, ushort* data, ...
struct QImageBox
{
    alignas(8) unsigned char raw[32];
};
struct QRectRaw
{
    int x1, y1, x2, y2;
};

using fnCopy     = void*(__thiscall*)(const void* self, void* ret, const QRectRaw* rect);
using fnDtor     = void(__thiscall*)(void* self);
using fnInt      = int(__thiscall*)(const void* self);
using fnBits     = const unsigned char*(__thiscall*)(const void* self);
using fnFreeData = void(__cdecl*)(void* data);

fnCopy     QImage_copy         = nullptr;
fnDtor     QImage_dtor         = nullptr;
fnInt      QImage_byteCount    = nullptr;
fnInt      QImage_width        = nullptr;
fnInt      QImage_height       = nullptr;
fnInt      QImage_bytesPerLine = nullptr;
fnInt      QImage_format       = nullptr;
fnBits     QImage_bits         = nullptr;
fnFreeData QString_free        = nullptr;

SafetyHookInline g_saveHook;
SafetyHookMid    g_endLayoffHook;

SRWLOCK            g_lock        = SRWLOCK_INIT;
CONDITION_VARIABLE g_haveJob     = CONDITION_VARIABLE_INIT;
CONDITION_VARIABLE g_spaceOrDone = CONDITION_VARIABLE_INIT;

// ---- in-SFM workers (Qt's writer) ----
struct Job
{
    QImageBox image;
    void*     name; // QString::Data*, we hold one reference
    int       quality;
    size_t    bytes;
};

constexpr int kSlots = 64;
Job           g_jobs[kSlots];
int           g_head = 0, g_tail = 0, g_queued = 0;
int           g_running  = 0; // jobs being compressed
size_t        g_inFlight = 0; // bytes queued + compressing
int           g_workers  = 0;
volatile LONG g_failed   = 0;

// ---- optifilm_encoder.exe ----
HANDLE   g_encoder    = nullptr; // process
HANDLE   g_requests   = nullptr; // pipe, we write
HANDLE   g_replies    = nullptr; // pipe, we read
bool     g_encoderOk  = false;   // running and answering
bool     g_encoderTried = false; // started once this session (don't keep retrying a missing / broken exe)
uint32_t g_nextId     = 0;
int      g_extPending = 0;
size_t   g_extBytes   = 0;
size_t   g_extBudget  = 0;
constexpr uint32_t kIds = 4096;
size_t   g_extSize[kIds]; // bytes per request id (id % kIds), pending stays far below kIds

void ReleaseName(void* d)
{
    if (d && InterlockedDecrement(reinterpret_cast<volatile LONG*>(d)) == 0)
        QString_free(d);
}

DWORD WINAPI Worker(LPVOID)
{
    for (;;)
    {
        AcquireSRWLockExclusive(&g_lock);
        while (!g_queued)
            SleepConditionVariableSRW(&g_haveJob, &g_lock, INFINITE, 0);
        Job job = g_jobs[g_head];
        g_head  = (g_head + 1) % kSlots;
        --g_queued;
        ++g_running;
        ReleaseSRWLockExclusive(&g_lock);

        void* name = job.name;
        if (!g_saveHook.thiscall<bool>(job.image.raw, &name, static_cast<const char*>(nullptr), job.quality) &&
            InterlockedIncrement(&g_failed) <= 3)
            LOG("image export: a frame failed to save\n");
        QImage_dtor(job.image.raw);
        ReleaseName(job.name);

        AcquireSRWLockExclusive(&g_lock);
        --g_running;
        g_inFlight -= job.bytes;
        ReleaseSRWLockExclusive(&g_lock);
        WakeAllConditionVariable(&g_spaceOrDone);
    }
}

void StartWorkers()
{
    if (g_workers)
        return;
    const int cores = int(GetActiveProcessorCount(ALL_PROCESSOR_GROUPS));
    g_workers       = cores - 1 < 1 ? 1 : cores - 1 > kMaxWorkers ? kMaxWorkers : cores - 1;
    for (int i = 0; i < g_workers; ++i)
        if (HANDLE t = CreateThread(nullptr, 0, Worker, nullptr, 0, nullptr))
        {
            SetThreadPriority(t, THREAD_PRIORITY_BELOW_NORMAL);
            CloseHandle(t);
        }
    LOG("image export: %d encoder threads\n", g_workers);
}

// queues a copy, waits while the workers are a memory budget behind (always lets one through)
void QueueInProcess(const void* image, void* nameData, int quality)
{
    StartWorkers();
    Job job       = {};
    QRectRaw full = {0, 0, -1, -1}; // null rect = deep copy of the whole image
    QImage_copy(image, job.image.raw, &full);
    job.bytes   = size_t(QImage_byteCount(job.image.raw));
    job.name    = nameData;
    job.quality = quality;
    if (nameData)
        InterlockedIncrement(reinterpret_cast<volatile LONG*>(nameData));

    AcquireSRWLockExclusive(&g_lock);
    while (g_queued == kSlots || (g_inFlight && g_inFlight + job.bytes > kBudget) || g_queued >= g_workers)
        SleepConditionVariableSRW(&g_spaceOrDone, &g_lock, INFINITE, 0);
    g_jobs[g_tail] = job;
    g_tail         = (g_tail + 1) % kSlots;
    ++g_queued;
    g_inFlight += job.bytes;
    ReleaseSRWLockExclusive(&g_lock);
    WakeConditionVariable(&g_haveJob);
}

// ---- optifilm_encoder.exe ----

// encoder dead or gone: drop what it had, nothing waits on it anymore
void EncoderLost(const char* why)
{
    AcquireSRWLockExclusive(&g_lock);
    const bool was    = g_encoderOk;
    const int  missed = g_extPending;
    g_encoderOk       = false;
    g_extPending      = 0;
    g_extBytes        = 0;
    ReleaseSRWLockExclusive(&g_lock);
    WakeAllConditionVariable(&g_spaceOrDone);
    if (was)
        LOG("image export: optifilm_encoder.exe %s, %d frame(s) may be missing, using SFM's own png writer now\n", why, missed);
}

DWORD WINAPI ReplyReader(LPVOID)
{
    for (;;)
    {
        EncoderProtocol::Reply r = {};
        DWORD                  got = 0, total = 0;
        while (total < sizeof(r))
        {
            if (!ReadFile(g_replies, reinterpret_cast<char*>(&r) + total, sizeof(r) - total, &got, nullptr) || !got)
            {
                EncoderLost("stopped");
                return 0;
            }
            total += got;
        }
        if (!r.ok && InterlockedIncrement(&g_failed) <= 3)
            LOG("image export: optifilm_encoder.exe failed to write a frame\n");
        AcquireSRWLockExclusive(&g_lock);
        if (g_extPending)
        {
            --g_extPending;
            g_extBytes -= g_extSize[r.id % kIds];
        }
        ReleaseSRWLockExclusive(&g_lock);
        WakeAllConditionVariable(&g_spaceOrDone);
    }
}

// workshop/addons/optifilm_resources/optifilm_encoder.exe, next to this dll
bool EncoderPath(wchar_t* out, DWORD size)
{
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&EncoderPath), &self);
    if (!GetModuleFileNameW(self, out, size))
        return false;
    wchar_t* slash = wcsrchr(out, L'\\');
    if (!slash)
        return false;
    *slash = 0;
    return wcscat_s(out, size, L"\\optifilm_resources\\optifilm_encoder.exe") == 0 && GetFileAttributesW(out) != INVALID_FILE_ATTRIBUTES;
}

bool StartEncoder()
{
    if (g_encoderOk)
        return true;
    if (g_encoderTried)
        return false;
    g_encoderTried = true;
    wchar_t exe[MAX_PATH];
    if (!EncoderPath(exe, MAX_PATH))
    {
        LOG("image export: optifilm_resources\\optifilm_encoder.exe not found, using SFM's own png writer\n");
        return false;
    }
    // child ends inheritable, ours not, and only those two go to the child
    SECURITY_ATTRIBUTES sa = {sizeof(sa), nullptr, TRUE};
    HANDLE reqRead = nullptr, reqWrite = nullptr, repRead = nullptr, repWrite = nullptr;
    if (!CreatePipe(&reqRead, &reqWrite, &sa, 1 << 16) || !CreatePipe(&repRead, &repWrite, &sa, 1 << 12))
        return false;
    SetHandleInformation(reqWrite, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(repRead, HANDLE_FLAG_INHERIT, 0);

    SIZE_T attrSize = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attrSize);
    auto*  attrs     = static_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(HeapAlloc(GetProcessHeap(), 0, attrSize));
    HANDLE inherit[] = {reqRead, repWrite};
    bool   started   = false;
    PROCESS_INFORMATION pi = {};
    if (attrs && InitializeProcThreadAttributeList(attrs, 1, 0, &attrSize) &&
        UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, sizeof(inherit), nullptr, nullptr))
    {
        STARTUPINFOEXW si          = {};
        si.StartupInfo.cb          = sizeof(si);
        si.lpAttributeList         = attrs;
        wchar_t cmd[MAX_PATH + 64] = {};
        swprintf_s(cmd, L"\"%s\" %IX %IX", exe, reinterpret_cast<uintptr_t>(reqRead), reinterpret_cast<uintptr_t>(repWrite));
        started = CreateProcessW(exe, cmd, nullptr, nullptr, TRUE, EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW,
                                 nullptr, nullptr, &si.StartupInfo, &pi) != FALSE;
        DeleteProcThreadAttributeList(attrs);
    }
    if (attrs)
        HeapFree(GetProcessHeap(), 0, attrs);
    CloseHandle(reqRead);
    CloseHandle(repWrite);
    if (!started)
    {
        CloseHandle(reqWrite);
        CloseHandle(repRead);
        LOG("image export: couldn't start optifilm_encoder.exe, using SFM's own png writer\n");
        return false;
    }
    CloseHandle(pi.hThread);
    g_encoder  = pi.hProcess;
    g_requests = reqWrite;
    g_replies  = repRead;

    // frames waiting in the encoder sit in system memory, keep it to a quarter of the RAM (4GB at most)
    MEMORYSTATUSEX mem = {sizeof(mem)};
    GlobalMemoryStatusEx(&mem);
    const uint64_t quarter = mem.ullTotalPhys / 4;
    g_extBudget            = size_t(quarter < (4ull << 30) ? quarter : (4ull << 30) - 1);
    g_encoderOk            = true;
    CloseHandle(CreateThread(nullptr, 0, ReplyReader, nullptr, 0, nullptr));
    LOG("image export: optifilm_encoder.exe started (fpng, up to %u MB of frames waiting)\n", unsigned(g_extBudget >> 20));
    return true;
}

// absolute file name out of the QString, false if it isn't a .png
bool PngPath(void* nameData, wchar_t* out, DWORD size)
{
    if (!nameData)
        return false;
    const int       len  = *reinterpret_cast<const int*>(static_cast<char*>(nameData) + 8);
    const wchar_t*  data = *reinterpret_cast<const wchar_t* const*>(static_cast<char*>(nameData) + 12);
    if (len < 5 || len >= int(EncoderProtocol::kMaxPath) || _wcsnicmp(data + len - 4, L".png", 4) != 0)
        return false;
    wchar_t name[EncoderProtocol::kMaxPath];
    wmemcpy(name, data, len);
    name[len] = 0;
    const DWORD n = GetFullPathNameW(name, size, out, nullptr);
    return n && n < size;
}

// hands one RGB888 frame to optifilm_encoder.exe, false = do it in here instead
bool SendToEncoder(const void* image, void* nameData)
{
    if (QImage_format(image) != kFormatRGB888)
        return false;
    EncoderProtocol::Request req = {};
    if (!PngPath(nameData, req.path, EncoderProtocol::kMaxPath) || !StartEncoder())
        return false;
    const int    w = QImage_width(image), h = QImage_height(image), stride = QImage_bytesPerLine(image);
    const size_t row = size_t(w) * 3, bytes = row * h;
    const unsigned char* src = QImage_bits(image);
    if (w <= 0 || h <= 0 || !src || stride < int(row))
        return false;

    // wait for room, the encoder catches up while SFM renders
    AcquireSRWLockExclusive(&g_lock);
    while (g_encoderOk && g_extPending && (g_extBytes + bytes > g_extBudget || g_extPending >= int(kIds) / 2))
        SleepConditionVariableSRW(&g_spaceOrDone, &g_lock, INFINITE, 0);
    const bool ok = g_encoderOk;
    ReleaseSRWLockExclusive(&g_lock);
    if (!ok)
        return false;

    // own section per frame, only mapped here for the copy so it never stays in SFM's address space
    HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, DWORD(uint64_t(bytes) >> 32),
                                        DWORD(bytes), nullptr);
    if (!section)
        return false;
    void* view = MapViewOfFile(section, FILE_MAP_WRITE, 0, 0, bytes);
    if (!view)
    {
        CloseHandle(section);
        return false;
    }
    for (int y = 0; y < h; ++y)
        memcpy(static_cast<unsigned char*>(view) + row * y, src + size_t(stride) * y, row);
    UnmapViewOfFile(view);
    HANDLE remote = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), section, g_encoder, &remote, 0, FALSE,
                         DUPLICATE_SAME_ACCESS | DUPLICATE_CLOSE_SOURCE))
    {
        CloseHandle(section);
        return false;
    }

    req.magic     = EncoderProtocol::kMagic;
    req.width     = uint32_t(w);
    req.height    = uint32_t(h);
    req.channels  = 3;
    req.flags     = Opt::fastPngCompression ? EncoderProtocol::kFlagFast : 0;
    req.sectionLo = uint32_t(reinterpret_cast<uintptr_t>(remote));
    req.sectionHi = 0;
    AcquireSRWLockExclusive(&g_lock);
    req.id                   = g_nextId++;
    g_extSize[req.id % kIds] = bytes;
    ++g_extPending;
    g_extBytes += bytes;
    ReleaseSRWLockExclusive(&g_lock);

    DWORD written = 0;
    if (!WriteFile(g_requests, &req, sizeof(req), &written, nullptr) || written != sizeof(req))
    {
        EncoderLost("stopped answering");
        return false; // this one gets written in here, the section leaks into a dead process
    }
    return true;
}

bool __fastcall hkSave(const void* image, void*, void* const* name, const char* format, int quality)
{
    const uintptr_t from = reinterpret_cast<uintptr_t>(_ReturnAddress()) - ifm_base;
    if (from - kWriteFrame >= kWriteFrameSize || !Opt::asyncImageExport || format)
        return g_saveHook.thiscall<bool>(image, name, format, quality);
    if (Opt::externalPngEncoder && SendToEncoder(image, *name))
        return true;
    if (Opt::fastPngCompression && quality < 0)
        quality = kFastQuality;
    QueueInProcess(image, *name, quality);
    return true;
}

// every queued frame on disk before SFM wraps up the export (and quits, with -sfm_autolayoff)
void OnEndLayoff(safetyhook::Context&)
{
    AcquireSRWLockExclusive(&g_lock);
    while (g_queued || g_running || (g_encoderOk && g_extPending))
        SleepConditionVariableSRW(&g_spaceOrDone, &g_lock, INFINITE, 0);
    ReleaseSRWLockExclusive(&g_lock);
}

template <typename T>
T QtGui(HMODULE m, const char* name)
{
    return reinterpret_cast<T>(GetProcAddress(m, name));
}

} // namespace

bool InstallImageExport()
{
    HMODULE qtGui  = GetModuleHandleA("QtGui4.dll");
    HMODULE qtCore = GetModuleHandleA("QtCore4.dll");
    if (!qtGui || !qtCore)
        return false;
    void* save          = GetProcAddress(qtGui, "?save@QImage@@QBE_NABVQString@@PBDH@Z");
    QImage_copy         = QtGui<fnCopy>(qtGui, "?copy@QImage@@QBE?AV1@ABVQRect@@@Z");
    QImage_dtor         = QtGui<fnDtor>(qtGui, "??1QImage@@UAE@XZ");
    QImage_byteCount    = QtGui<fnInt>(qtGui, "?byteCount@QImage@@QBEHXZ");
    QImage_width        = QtGui<fnInt>(qtGui, "?width@QImage@@QBEHXZ");
    QImage_height       = QtGui<fnInt>(qtGui, "?height@QImage@@QBEHXZ");
    QImage_bytesPerLine = QtGui<fnInt>(qtGui, "?bytesPerLine@QImage@@QBEHXZ");
    QImage_format       = QtGui<fnInt>(qtGui, "?format@QImage@@QBE?AW4Format@1@XZ");
    QImage_bits         = QtGui<fnBits>(qtGui, "?bits@QImage@@QBEPBEXZ");
    QString_free        = QtGui<fnFreeData>(qtCore, "?free@QString@@CAXPAUData@1@@Z");
    // push ebp; mov ebp,esp; sub esp,354h | push ebp; mov ebp,esp; sub esp,0Ch; push ebx; push esi; mov esi,ecx
    static const BYTE kWritePrologue[] = {0x55, 0x8B, 0xEC, 0x81, 0xEC, 0x54, 0x03, 0x00, 0x00};
    static const BYTE kEndPrologue[]   = {0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x0C, 0x53, 0x56, 0x8B, 0xF1};
    const BYTE* write = reinterpret_cast<const BYTE*>(ifm_base + kWriteFrame);
    const BYTE* end   = reinterpret_cast<const BYTE*>(ifm_base + kEndLayoff);
    // the write function is only used for its address range, sfmprofiler may have hooked it already (jmp)
    if (!save || !QImage_copy || !QImage_dtor || !QImage_byteCount || !QImage_width || !QImage_height ||
        !QImage_bytesPerLine || !QImage_format || !QImage_bits || !QString_free ||
        (memcmp(write, kWritePrologue, sizeof(kWritePrologue)) != 0 && write[0] != 0xE9) ||
        memcmp(end, kEndPrologue, sizeof(kEndPrologue)) != 0)
    {
        LOG("image export: ifm.dll / Qt doesn't match, not installed\n");
        return false;
    }
    // the wait goes in first, so a queued frame can never miss it
    g_endLayoffHook = safetyhook::create_mid(const_cast<BYTE*>(end), OnEndLayoff);
    if (!g_endLayoffHook)
    {
        LOG("image export: hook failed, not installed\n");
        return false;
    }
    g_saveHook = safetyhook::create_inline(save, reinterpret_cast<void*>(&hkSave));
    atexit([] {
        ForgetIfTargetUnloaded(g_saveHook);
        ForgetIfTargetUnloaded(g_endLayoffHook);
    });
    LOG("image export %s (background %s, fast png %s, optifilm_encoder.exe %s)\n", g_saveHook ? "installed" : "failed",
        Opt::asyncImageExport ? "ON" : "OFF", Opt::fastPngCompression ? "ON" : "OFF",
        Opt::externalPngEncoder ? "ON" : "OFF");
    return bool(g_saveHook);
}

// new frames take SFM's own path right away, the end of export wait stays until nothing's being written anymore
void RefreshImageExportHooks()
{
    Switch(g_saveHook, Opt::asyncImageExport);
    AcquireSRWLockShared(&g_lock);
    const bool busy = g_queued || g_running || (g_encoderOk && g_extPending);
    ReleaseSRWLockShared(&g_lock);
    if (Opt::asyncImageExport || !busy)
        Switch(g_endLayoffHook, Opt::asyncImageExport);
}
// -----------------------------------------------------------------------------
