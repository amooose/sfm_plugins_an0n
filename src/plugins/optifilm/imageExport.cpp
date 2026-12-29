#include <windows.h>
#include <intrin.h>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <map>
#include "plugin.h"
#include "safetyhook.hpp"
#include "hookLifetime.h"
#include "hookSwitch.h"
#include "imageExport.h"
#include "frameReadback.h"
#include "playbackFps.h"
#include "encoderProtocol.h"
#include "encoderVersion.h"
#include "liveOptions.h"

extern uintptr_t ifm_base;

constexpr uintptr_t kWriteFrame = 0x2B6610; // CMovieDoc export frame write, calls QImage::save for png / jpg
constexpr uintptr_t kWriteFrameSize = 0xFA8;
constexpr uintptr_t kEndLayoff = 0x2B5190; // CMovieDoc::EndLayoff, finished or cancelled
constexpr size_t kBudget = 160u << 20; // bytes of queued + compressing images inside SFM
constexpr int kMaxWorkers = 8;
constexpr int kFastQuality = 85; // Qt maps png quality 0..100 to zlib level 9..0, 85 = level 1
constexpr int kFormatRGB888 = 13; // QImage::Format_RGB888, what SFM's export uses
constexpr int kFormatRGB32 = 4; // QImage::Format_RGB32, how frames come off the graphics card (frameReadback.cpp)
constexpr DWORD kEncoderStallMs = 120000; // frames waiting and no answer for this long = the encoder hangs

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

using fnCopy = void*(__thiscall*)(const void* self, void* ret, const QRectRaw* rect);
using fnDtor = void(__thiscall*)(void* self);
using fnInt = int(__thiscall*)(const void* self);
using fnBits = const unsigned char*(__thiscall*)(const void* self);
using fnFreeData = void(__cdecl*)(void* data);
using fnFromData = void*(__thiscall*)(void* self, const unsigned char* data, int width, int height, int bytesPerLine, int format);
using fnSave = bool(__thiscall*)(const void* image, void* const* name, const char* format, int quality);

static fnCopy QImage_copy = nullptr;
static fnDtor QImage_dtor = nullptr;
static fnInt QImage_byteCount = nullptr;
static fnInt QImage_width = nullptr;
static fnInt QImage_height = nullptr;
static fnInt QImage_bytesPerLine = nullptr;
static fnInt QImage_format = nullptr;
static fnBits QImage_bits = nullptr;
static fnFreeData QString_free = nullptr;
static fnFromData QImage_fromData = nullptr; // QImage(const uchar*, w, h, bytesPerLine, format), doesnt copy the pixels

static SafetyHookInline g_saveHook;
static SafetyHookInline g_endLayoffHook;

static fnSave g_saveOriginal = nullptr;

// written on the main thread between exports, also read by the readback sender
static bool g_async = false, g_external = false, g_fastPng = false, g_wantVideo = false;
static bool g_finishing = false;

static SRWLOCK g_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE g_haveJob = CONDITION_VARIABLE_INIT;
static CONDITION_VARIABLE g_spaceOrDone = CONDITION_VARIABLE_INIT;

// ---- in-SFM workers (Qt's writer) ----
struct Job
{
    QImageBox image;
    void* name; // QString::Data*, we hold one reference
    int quality;
    size_t bytes;
};

constexpr int kSlots = 64;
static Job g_jobs[kSlots];
static int g_head = 0, g_tail = 0, g_queued = 0;
static int g_running = 0; // jobs being compressed
static size_t g_inFlight = 0; // bytes queued + compressing
static int g_workers = 0;
static HANDLE g_threads[kMaxWorkers];
static bool g_stopWorkers = false, g_workersTried = false;
static volatile LONG g_failed = 0; // frames that didnt make it to disk this export

// ---- optifilm_encoder.exe ----
static HANDLE g_encoder = nullptr; // process
static HANDLE g_requests = nullptr; // pipe, we write
static HANDLE g_replies = nullptr; // pipe, we read
static HANDLE g_reader = nullptr; // the thread reading the replies
static std::atomic<bool> g_encoderOk{false}; // running and answering
static bool g_encoderTried = false; // start attempted this export (a broken exe isn't retried every frame), StopEncoder resets it
static uint32_t g_nextId = 0;
static int g_extPending = 0;
static uint64_t g_extBytes = 0;
static uint64_t g_extBudget = 0;
static int g_recovering = 0; // frames the encoder didnt write, being written in here
static DWORD g_lastAnswer = 0; // tick of the encoder's last reply (or of the first frame sent to an idle encoder)
constexpr int kMaxPending = 2048;

// ---- one .mp4 instead of PNG files (videoExport) ----
constexpr uintptr_t kFrameRateVarInit = 0xF32534; // bit 0 = the export looked host_framerate up
constexpr uintptr_t kFrameRateVar = 0xF32530; // host_framerate's ConVar*, +0x2C = its float value, the export's frame rate
static std::atomic<bool> g_videoOn{false}; // this export's frames go to a video
static bool g_videoTried = false; // decided once per export, at its first frame
static wchar_t g_videoPath[EncoderProtocol::kMaxPath], g_videoWav[EncoderProtocol::kMaxPath];
static uint32_t g_videoNum = 0, g_videoDen = 0;
static uint32_t g_videoQuality = EncoderProtocol::kDefaultVideoQuality;
static FILETIME g_videoStart = {}; // an older wav with the same name isn't this export's sound
static std::atomic<bool> g_videoIncomplete{false}, g_videoDead{false};

// a frame the encoder has, until it answers
struct Sent
{
    HANDLE section; // our own handle, the pixels stay alive even if the encoder dies
    int width, height, channels;
    void* name; // QString::Data*, we hold one reference
    int quality;
    size_t bytes;
};
static std::map<uint32_t, Sent> g_sent; // by request id, g_lock

static void ReleaseName(void* d)
{
    if (d && InterlockedDecrement(reinterpret_cast<volatile LONG*>(d)) == 0)
        QString_free(d);
}

static void FrameFailed(const char* what)
{
    if (InterlockedIncrement(&g_failed) <= 3)
        LOG("image export: %s\n", what);
}

static DWORD WINAPI Worker(LPVOID)
{
    for (;;)
    {
        AcquireSRWLockExclusive(&g_lock);
        while (!g_queued && !g_stopWorkers)
            SleepConditionVariableSRW(&g_haveJob, &g_lock, INFINITE, 0);
        if (!g_queued)
        {
            ReleaseSRWLockExclusive(&g_lock);
            return 0;
        }
        Job job = g_jobs[g_head];
        g_head = (g_head + 1) % kSlots;
        --g_queued;
        ++g_running;
        ReleaseSRWLockExclusive(&g_lock);

        void* name = job.name;
        if (!g_saveOriginal(job.image.raw, &name, nullptr, job.quality))
            FrameFailed("a frame failed to save");
        QImage_dtor(job.image.raw);
        ReleaseName(job.name);

        AcquireSRWLockExclusive(&g_lock);
        --g_running;
        g_inFlight -= job.bytes;
        ReleaseSRWLockExclusive(&g_lock);
        WakeAllConditionVariable(&g_spaceOrDone);
    }
}

static void StartWorkers()
{
    if (g_workersTried)
        return;
    g_workersTried = true;
    const int cores = int(GetActiveProcessorCount(ALL_PROCESSOR_GROUPS));
    const int wanted = cores - 1 < 1 ? 1 : cores - 1 > kMaxWorkers ? kMaxWorkers : cores - 1;
    for (int i = 0; i < wanted; ++i)
        if (HANDLE t = CreateThread(nullptr, 0, Worker, nullptr, 0, nullptr))
        {
            SetThreadPriority(t, THREAD_PRIORITY_BELOW_NORMAL);
            g_threads[g_workers++] = t;
        }
    LOG("image export: %d encoder threads\n", g_workers);
}

// the sender has finished and every job has been written
static void StopWorkers()
{
    AcquireSRWLockExclusive(&g_lock);
    g_stopWorkers = true;
    ReleaseSRWLockExclusive(&g_lock);
    WakeAllConditionVariable(&g_haveJob);
    for (int i = 0; i < g_workers; ++i)
    {
        WaitForSingleObject(g_threads[i], INFINITE);
        CloseHandle(g_threads[i]);
    }
    g_workers = 0;
    g_stopWorkers = g_workersTried = false;
}

// The main thread drains the sender before switching to a direct save, so there's
// only one producer. Wait for space before copying a large frame into the Win32 heap.
static void QueueInProcess(const void* image, void* nameData, int quality)
{
    StartWorkers();
    Job job = {};
    if (g_workers)
    {
        const size_t bytes = size_t(QImage_byteCount(image));
        AcquireSRWLockExclusive(&g_lock);
        while (g_queued == kSlots || (g_inFlight && uint64_t(g_inFlight) + bytes > kBudget) || g_queued >= g_workers)
            SleepConditionVariableSRW(&g_spaceOrDone, &g_lock, INFINITE, 0);
        ReleaseSRWLockExclusive(&g_lock);

        QRectRaw full = {0, 0, -1, -1}; // null rect = deep copy of the whole image
        QImage_copy(image, job.image.raw, &full);
        job.bytes = size_t(QImage_byteCount(job.image.raw));
        if (!job.bytes)
            QImage_dtor(job.image.raw);
    }
    if (!job.bytes) // no worker or no memory for a copy: the original pixels are still valid here
    {
        if (!g_saveOriginal(image, &nameData, nullptr, quality))
            FrameFailed("a frame failed to save synchronously");
        return;
    }
    job.name = nameData;
    job.quality = quality;
    if (nameData)
        InterlockedIncrement(reinterpret_cast<volatile LONG*>(nameData));

    AcquireSRWLockExclusive(&g_lock);
    g_jobs[g_tail] = job;
    g_tail = (g_tail + 1) % kSlots;
    ++g_queued;
    g_inFlight += job.bytes;
    ReleaseSRWLockExclusive(&g_lock);
    WakeConditionVariable(&g_haveJob);
}

// ---- optifilm_encoder.exe ----

// writes a frame the encoder didnt with Qt's writer, straight out of its section (g_recovering already counts it)
static void WriteHere(const Sent& f)
{
    const int stride = f.width * f.channels;
    bool ok = false;
    if (void* view = QImage_fromData ? MapViewOfFile(f.section, FILE_MAP_READ, 0, 0, f.bytes) : nullptr)
    {
        QImageBox image = {};
        QImage_fromData(image.raw, static_cast<const unsigned char*>(view), f.width, f.height, stride,
                         f.channels == 4 ? kFormatRGB32 : kFormatRGB888);
        void* name = f.name;
        ok = g_saveOriginal(image.raw, &name, nullptr, f.quality);
        QImage_dtor(image.raw);
        UnmapViewOfFile(view);
    }
    if (!ok)
        FrameFailed("a frame the encoder didn't write couldn't be written in here either");
    CloseHandle(f.section);
    ReleaseName(f.name);
    AcquireSRWLockExclusive(&g_lock);
    --g_recovering;
    ReleaseSRWLockExclusive(&g_lock);
    WakeAllConditionVariable(&g_spaceOrDone);
}

// encoder dead or gone: the frames it still had get written in here, new ones take the in-SFM workers
static void EncoderLost(const char* why)
{
    std::map<uint32_t, Sent> left;
    AcquireSRWLockExclusive(&g_lock);
    const bool was = g_encoderOk;
    g_encoderOk = false;
    left.swap(g_sent);
    std::erase_if(left, [](const auto& f) { return !f.second.section; }); // the end of a video
    if (was && g_videoOn)
        g_videoDead = true;
    g_recovering += int(left.size());
    g_extPending = 0;
    g_extBytes = 0;
    ReleaseSRWLockExclusive(&g_lock);
    WakeAllConditionVariable(&g_spaceOrDone);
    if (was)
        LOG("image export: optifilm_encoder.exe %s, writing the %d frame(s) it still had with SFM's own png writer\n", why,
            int(left.size()));
    for (auto& [id, f] : left)
        WriteHere(f);
}

// g_lock held, from the waits: frames waiting and the encoder went quiet = kill it, the reply reader notices
// and those frames get written in here
static void CheckEncoderStall()
{
    if (!g_encoderOk || !g_extPending || GetTickCount() - g_lastAnswer < kEncoderStallMs)
        return;
    g_lastAnswer = GetTickCount();
    LOG("image export: optifilm_encoder.exe hasn't answered for %u s, stopping it\n", unsigned(kEncoderStallMs / 1000));
    TerminateProcess(g_encoder, 1);
}

static DWORD WINAPI ReplyReader(LPVOID)
{
    for (;;)
    {
        EncoderProtocol::Reply r = {};
        DWORD got = 0, total = 0;
        while (total < sizeof(r))
        {
            if (!ReadFile(g_replies, reinterpret_cast<char*>(&r) + total, sizeof(r) - total, &got, nullptr) || !got)
            {
                EncoderLost("stopped");
                return 0;
            }
            total += got;
        }
        Sent f = {};
        bool known = false;
        AcquireSRWLockExclusive(&g_lock);
        g_lastAnswer = GetTickCount();
        auto it = g_sent.find(r.id);
        if (it != g_sent.end())
        {
            f = it->second;
            known = true;
            g_sent.erase(it);
            --g_extPending;
            g_extBytes -= f.bytes;
            if (!r.ok && f.section)
                ++g_recovering;
            if (!r.ok && g_videoOn)
                g_videoIncomplete = true;
        }
        ReleaseSRWLockExclusive(&g_lock);
        if (known && (r.ok || !f.section)) // no section = the end of a video, nothing to write
        {
            if (f.section)
                CloseHandle(f.section);
            ReleaseName(f.name);
        }
        else if (known)
            WriteHere(f); // the encoder couldnt write it, one more try with Qt's writer
        WakeAllConditionVariable(&g_spaceOrDone);
    }
}

// workshop/addons/optifilm_resources/optifilm_encoder.exe, next to this dll
static bool EncoderPath(wchar_t* out, DWORD size)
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

// the exe's first file version number, 0 = it has no version (the first encoders)
#pragma comment(lib, "version.lib")
static int EncoderVersion(const wchar_t* exe)
{
    DWORD unused = 0;
    const DWORD size = GetFileVersionInfoSizeW(exe, &unused);
    if (!size)
        return 0;
    int version = 0;
    void* info = HeapAlloc(GetProcessHeap(), 0, size);
    VS_FIXEDFILEINFO* fixed = nullptr;
    UINT len = 0;
    if (info && GetFileVersionInfoW(exe, 0, size, info) && VerQueryValueW(info, L"\\", reinterpret_cast<void**>(&fixed), &len) &&
        fixed && len >= sizeof(*fixed))
        version = HIWORD(fixed->dwFileVersionMS);
    if (info)
        HeapFree(GetProcessHeap(), 0, info);
    return version;
}

// 0 = there and current, 1 = missing, 2 = out of date. looked up every time, so swapping the exe needs no restart
static int EncoderFileState(wchar_t* exe, DWORD size)
{
    if (!EncoderPath(exe, size))
        return 1;
    return EncoderVersion(exe) < OPTIFILM_ENCODER_VERSION ? 2 : 0;
}

// the Export Movie window's note asks this (ctypes): 0 = nothing to say (the encoder isn't switched on in Settings),
// 1 = optifilm_encoder.exe is missing, 2 = it's out of date, 3 = it's there and gets used
extern "C" __declspec(dllexport) int Optifilm_EncoderState()
{
    if (!Opt::asyncImageExport || !Opt::externalPngEncoder || !g_saveHook)
        return 0;
    wchar_t exe[MAX_PATH];
    const int state = EncoderFileState(exe, MAX_PATH);
    return state ? state : 3;
}

// the Export Movie window's MP4 format asks this (ctypes): 0 = optifilm_encoder.exe isn't there / on, 1 = still checking,
// 2 = this PC can't make H.265, 3 = yes. optifilm_encoder.exe tries it once per SFM start, in the background
extern "C" __declspec(dllexport) int Optifilm_VideoState()
{
    if (Optifilm_EncoderState() != 3)
        return 0;
    static HANDLE check = nullptr;
    static int state = 0;
    if (!state)
    {
        wchar_t exe[MAX_PATH], cmd[MAX_PATH + 32];
        STARTUPINFOW si = {sizeof(si)};
        PROCESS_INFORMATION pi = {};
        if (!EncoderPath(exe, MAX_PATH) || swprintf_s(cmd, L"\"%s\" -canencode", exe) < 0 ||
            !CreateProcessW(exe, cmd, nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
            return 0;
        CloseHandle(pi.hThread);
        check = pi.hProcess;
        state = 1;
    }
    if (state == 1 && WaitForSingleObject(check, 0) == WAIT_OBJECT_0)
    {
        DWORD code = 1;
        GetExitCodeProcess(check, &code);
        CloseHandle(check);
        state = code == 0 ? 3 : 2;
        LOG("image export: H.265 encoding %s\n", state == 3 ? "works on this PC" : "isn't available on this PC");
    }
    return state;
}

static bool StartEncoder()
{
    if (g_encoderOk)
        return true;
    if (g_encoderTried)
        return false;
    // missing / out of date isn't remembered, a new exe dropped in gets used by the next export
    wchar_t exe[MAX_PATH];
    if (const int state = EncoderFileState(exe, MAX_PATH))
    {
        static int logged = 0;
        if (logged != state)
            LOG("image export: optifilm_resources\\optifilm_encoder.exe %s, using SFM's own png writer\n",
                state == 1 ? "not found" : "is out of date");
        logged = state;
        return false;
    }
    g_encoderTried = true;
    // child ends inheritable, ours not, and only those two go to the child
    SECURITY_ATTRIBUTES sa = {sizeof(sa), nullptr, TRUE};
    HANDLE reqRead = nullptr, reqWrite = nullptr, repRead = nullptr, repWrite = nullptr;
    if (!CreatePipe(&reqRead, &reqWrite, &sa, 1 << 16))
        return false;
    if (!CreatePipe(&repRead, &repWrite, &sa, 1 << 12))
    {
        CloseHandle(reqRead);
        CloseHandle(reqWrite);
        return false;
    }
    SetHandleInformation(reqWrite, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(repRead, HANDLE_FLAG_INHERIT, 0);

    SIZE_T attrSize = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attrSize);
    auto* attrs = static_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(HeapAlloc(GetProcessHeap(), 0, attrSize));
    HANDLE inherit[] = {reqRead, repWrite};
    bool started = false;
    PROCESS_INFORMATION pi = {};
    if (attrs && InitializeProcThreadAttributeList(attrs, 1, 0, &attrSize) &&
        UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, sizeof(inherit), nullptr, nullptr))
    {
        STARTUPINFOEXW si = {};
        si.StartupInfo.cb = sizeof(si);
        si.lpAttributeList = attrs;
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
    g_encoder = pi.hProcess;
    g_requests = reqWrite;
    g_replies = repRead;

    // frames waiting in the encoder sit in system memory, keep it to a quarter of the RAM (4GB at most)
    MEMORYSTATUSEX mem = {sizeof(mem)};
    GlobalMemoryStatusEx(&mem);
    const uint64_t quarter = mem.ullTotalPhys / 4;
    g_extBudget = quarter < (4ull << 30) ? quarter : (4ull << 30);
    g_encoderOk = true; // publish before the reader can see a dead encoder
    HANDLE reader = CreateThread(nullptr, 0, ReplyReader, nullptr, 0, nullptr);
    if (!reader)
    {
        // nobody to hear its answers
        g_encoderOk = false;
        TerminateProcess(g_encoder, 1);
        CloseHandle(g_encoder);
        CloseHandle(g_requests);
        CloseHandle(g_replies);
        g_encoder = g_requests = g_replies = nullptr;
        LOG("image export: couldn't start optifilm_encoder.exe, using SFM's own png writer\n");
        return false;
    }
    g_reader = reader;
    LOG("image export: optifilm_encoder.exe started (fpng, up to %u MB of frames waiting)\n", unsigned(g_extBudget >> 20));
    return true;
}

// the encoder only lives for one export: started by its first png, told to go when the export is over
// (finished or cancelled), so nothing sits around idle. main thread, nothing is waiting on it anymore
// SFM going away without this (crash, killed) closes the pipe too, the encoder ends itself on that
static void StopEncoder()
{
    g_encoderTried = false;
    if (!g_encoder)
        return;
    AcquireSRWLockExclusive(&g_lock);
    g_encoderOk = false; // the reply reader sees the pipe close next, it has nothing to report
    ReleaseSRWLockExclusive(&g_lock);
    CloseHandle(g_requests); // end of requests = the encoder exits
    if (WaitForSingleObject(g_encoder, 5000) != WAIT_OBJECT_0)
        TerminateProcess(g_encoder, 1);
    if (g_reader)
    {
        WaitForSingleObject(g_reader, INFINITE); // it ends once the encoder's side of the reply pipe is gone
        CloseHandle(g_reader);
    }
    CloseHandle(g_replies);
    CloseHandle(g_encoder);
    g_encoder = g_requests = g_replies = g_reader = nullptr;
    LOG("image export: optifilm_encoder.exe closed\n");
}

// absolute file name out of the QString, false if it isn't a .png
static bool PngPath(void* nameData, wchar_t* out, DWORD size)
{
    if (!nameData)
        return false;
    const int len = *reinterpret_cast<const int*>(static_cast<char*>(nameData) + 8);
    const wchar_t* data = *reinterpret_cast<const wchar_t* const*>(static_cast<char*>(nameData) + 12);
    if (len < 5 || len >= int(EncoderProtocol::kMaxPath) || _wcsnicmp(data + len - 4, L".png", 4) != 0)
        return false;
    wchar_t name[EncoderProtocol::kMaxPath];
    wmemcpy(name, data, len);
    name[len] = 0;
    const DWORD n = GetFullPathNameW(name, size, out, nullptr);
    return n && n < size;
}

// 23.976 and friends are really 24000 / 1001
static bool FrameRate(uint32_t& num, uint32_t& den)
{
    if (!(*reinterpret_cast<const BYTE*>(ifm_base + kFrameRateVarInit) & 1))
        return false;
    const char* var = *reinterpret_cast<const char* const*>(ifm_base + kFrameRateVar);
    const float fps = var ? *reinterpret_cast<const float*>(var + 0x2C) : 0.0f;
    if (!(fps >= 1.0f && fps <= 1000.0f))
        return false;
    const uint32_t whole = uint32_t(fps + 0.5f);
    const float off = fps - float(whole);
    if (off > -0.0005f && off < 0.0005f)
        num = whole, den = 1;
    else if (const float ntsc = fps - whole * 1000.0f / 1001.0f; whole % 6 == 0 && ntsc > -0.006f && ntsc < 0.006f)
        num = whole * 1000, den = 1001;
    else
        num = uint32_t(fps * 1000.0f + 0.5f), den = 1000;
    return true;
}

// first frame of an export: name000000.png becomes name.mp4, or name (2).mp4 ... when there already is one (SFM only asks
// about overwriting the PNG). its sound is name.wav
static bool StartVideo(const wchar_t* png)
{
    g_videoTried = true;
    if (!FrameRate(g_videoNum, g_videoDen))
    {
        LOG("image export: no frame rate found, saving PNG files instead of a video\n");
        return false;
    }
    wchar_t name[EncoderProtocol::kMaxPath];
    wcscpy_s(name, png);
    size_t len = wcslen(name) - 4; // .png
    for (int i = 0; i < 6 && len && name[len - 1] >= L'0' && name[len - 1] <= L'9'; ++i)
        --len;
    name[len] = 0;
    if (swprintf_s(g_videoWav, L"%s.wav", name) < 0)
        return false;
    while (len && (name[len - 1] == L'_' || name[len - 1] == L'-' || name[len - 1] == L'.' || name[len - 1] == L' '))
        name[--len] = 0;
    if (!len || name[len - 1] == L'\\')
        wcscat_s(name, L"movie");
    if (wcslen(name) + 32 > EncoderProtocol::kMaxPath)
        return false;
    swprintf_s(g_videoPath, L"%s.mp4", name);
    for (int i = 2; GetFileAttributesW(g_videoPath) != INVALID_FILE_ATTRIBUTES && i < 1000; ++i)
        swprintf_s(g_videoPath, L"%s (%d).mp4", name, i);
    GetSystemTimeAsFileTime(&g_videoStart);
    g_videoQuality = Opt::videoQuality;
    LOG("image export: making a H.265 .mp4 at %u/%u fps, quality %u%%\n", g_videoNum, g_videoDen, g_videoQuality);
    return true;
}

// EndLayoff is through, the wav is complete: tell the encoder to finish the video and wait for it
static void FinishVideo()
{
    if (g_videoOn && g_encoderOk)
    {
        EncoderProtocol::Request req = {};
        req.magic = EncoderProtocol::kMagic;
        req.flags = EncoderProtocol::kFlagVideoEnd;
        WIN32_FILE_ATTRIBUTE_DATA wav = {};
        if (g_videoIncomplete)
            LOG("image export: keeping the .wav separate from the incomplete video\n");
        else if (GetFileAttributesExW(g_videoWav, GetFileExInfoStandard, &wav) && CompareFileTime(&wav.ftLastWriteTime, &g_videoStart) >= 0)
            wcscpy_s(req.path, g_videoWav);
        else
            LOG("image export: no .wav from this export, the video has no sound\n");
        AcquireSRWLockExclusive(&g_lock);
        req.id = g_nextId++;
        g_sent[req.id] = {};
        ++g_extPending;
        ReleaseSRWLockExclusive(&g_lock);
        DWORD written = 0;
        if (!WriteFile(g_requests, &req, sizeof(req), &written, nullptr) || written != sizeof(req))
            EncoderLost("stopped answering");
        // no time limit, a long film takes as long as copying it. the encoder ending by itself ends this too
        AcquireSRWLockExclusive(&g_lock);
        while (g_extPending || g_recovering)
            SleepConditionVariableSRW(&g_spaceOrDone, &g_lock, 1000, 0);
        ReleaseSRWLockExclusive(&g_lock);
        LOG("image export: video %s\n", g_videoIncomplete || g_videoDead ? "has problems" : "finished");
        // the sound is in the video now. anything wrong = the wav stays
        if (req.path[0] && !g_videoIncomplete && !g_videoDead)
            DeleteFileW(g_videoWav);
    }
    // only the encoder knows which temporary files it created
    g_videoOn = g_videoTried = false;
}

// Never append frame N+1 as N. Once one frame falls back, keep the whole tail as a PNG sequence.
static void VideoFallback(void* name)
{
    if (!g_wantVideo || g_videoIncomplete.exchange(true))
        return;
    wchar_t path[EncoderProtocol::kMaxPath];
    LOG("image export: video interrupted at %ls, remaining frames go to PNG, keeping any WAV\n",
        PngPath(name, path, EncoderProtocol::kMaxPath) ? path : L"(unknown frame)");
}

static bool EncoderFull(size_t bytes)
{
    return g_extPending && (g_extBytes + bytes > g_extBudget || g_extPending >= kMaxPending);
}

// hands one frame (3 channels = RGB, 4 = BGRX) to optifilm_encoder.exe, false = do it in here instead
static bool SendToEncoder(const unsigned char* src, int stride, int w, int h, int channels, void* nameData, int quality)
{
    EncoderProtocol::Request req = {};
    if (g_videoIncomplete || !PngPath(nameData, req.path, EncoderProtocol::kMaxPath) || !StartEncoder())
        return false;
    if (w <= 0 || h <= 0 || !src || stride <= 0 || (channels != 3 && channels != 4))
        return false;
    if (uint64_t(w) * channels > uint64_t(stride) || uint64_t(stride) * h > SIZE_MAX)
        return false;
    const size_t row = size_t(w) * channels, bytes = row * h; // bounded by the checked stride above
    if (g_wantVideo && !g_videoTried)
    {
        if (!StartVideo(req.path))
            return false;
        g_videoOn = true;
    }

    // wait for room, the encoder catches up while SFM renders
    AcquireSRWLockExclusive(&g_lock);
    while (g_encoderOk && !g_videoIncomplete && EncoderFull(bytes))
    {
        CheckEncoderStall();
        SleepConditionVariableSRW(&g_spaceOrDone, &g_lock, 1000, 0);
    }
    const bool ok = g_encoderOk && !g_videoIncomplete;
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
    // the encoder gets its own handle, ours stays until it says the frame is written
    HANDLE remote = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), section, g_encoder, &remote, 0, FALSE, DUPLICATE_SAME_ACCESS))
    {
        CloseHandle(section);
        return false;
    }

    req.magic = EncoderProtocol::kMagic;
    req.width = uint32_t(w);
    req.height = uint32_t(h);
    req.channels = uint32_t(channels);
    req.flags = g_fastPng ? EncoderProtocol::kFlagFast : 0;
    if (g_videoOn)
    {
        req.flags = EncoderProtocol::VideoFlags(g_videoQuality);
        req.fpsNum = g_videoNum;
        req.fpsDen = g_videoDen;
        wcscpy_s(req.path, g_videoPath);
    }
    req.sectionLo = uint32_t(reinterpret_cast<uintptr_t>(remote));
    req.sectionHi = 0;
    AcquireSRWLockExclusive(&g_lock);
    if (!g_encoderOk)
    {
        // died while we copied, nothing was sent
        ReleaseSRWLockExclusive(&g_lock);
        CloseHandle(section);
        return false;
    }
    req.id = g_nextId++;
    if (!g_extPending)
        g_lastAnswer = GetTickCount(); // it had nothing to answer until now
    g_sent[req.id] = {section, w, h, channels, nameData, quality, bytes};
    InterlockedIncrement(reinterpret_cast<volatile LONG*>(nameData));
    ++g_extPending;
    g_extBytes += bytes;
    ReleaseSRWLockExclusive(&g_lock);

    DWORD written = 0;
    if (!WriteFile(g_requests, &req, sizeof(req), &written, nullptr) || written != sizeof(req))
    {
        // still in the list = it's ours to write (return false), gone = the reply reader saw the encoder die
        // first and is writing it with the rest
        AcquireSRWLockExclusive(&g_lock);
        const bool ours = g_sent.erase(req.id) != 0;
        if (ours)
        {
            --g_extPending;
            g_extBytes -= bytes;
        }
        ReleaseSRWLockExclusive(&g_lock);
        if (ours)
        {
            CloseHandle(section);
            ReleaseName(nameData);
        }
        EncoderLost("stopped answering");
        return !ours;
    }
    return true;
}

static bool __fastcall hkSave(const void* image, void*, void* const* name, const char* format, int quality)
{
    const uintptr_t from = reinterpret_cast<uintptr_t>(_ReturnAddress()) - ifm_base;
    if (from - kWriteFrame >= kWriteFrameSize || !g_async || format)
        return g_saveHook.thiscall<bool>(image, name, format, quality);
    if (g_fastPng && quality < 0)
        quality = kFastQuality;
    if (ReadbackTookFrame(*name, quality))
        return true;
    if (g_external && QImage_format(image) == kFormatRGB888 &&
        SendToEncoder(QImage_bits(image), QImage_bytesPerLine(image), QImage_width(image), QImage_height(image), 3, *name, quality))
        return true;
    VideoFallback(*name);
    QueueInProcess(image, *name, quality);
    return true;
}

// ---- frames that come off the graphics card later (frameReadback.cpp) ----
static bool ReadbackReady()
{
    return g_async && g_external && QImage_fromData && StartEncoder();
}

static void SendReadback(const ReadbackFrame& f)
{
    if (f.pixels && SendToEncoder(f.pixels, f.stride, f.width, f.height, 4, f.name, f.quality))
        return;
    VideoFallback(f.name);
    if (!f.pixels)
        return FrameFailed("a frame couldn't be read from the graphics card");
    QImageBox image = {};
    QImage_fromData(image.raw, f.pixels, f.width, f.height, f.stride, kFormatRGB32);
    QueueInProcess(image.raw, f.name, f.quality); // copies it
    QImage_dtor(image.raw);
}

// frames that never made it to disk, shown once SFM is back in its message loop (not from inside EndLayoff)
static LONG g_failedShown = 0;
static void CALLBACK FailedTimer(HWND, UINT, UINT_PTR id, DWORD)
{
    KillTimer(nullptr, id);
    wchar_t text[256];
    swprintf_s(text, L"%d exported frame(s) could not be written and are missing from the image sequence.\n\n"
                     L"Check the free disk space and that the export folder isn't open in another program, then export again.",
               int(g_failedShown));
    MessageBoxW(GetActiveWindow(), text, L"Optifilm", MB_OK | MB_ICONWARNING);
}

static bool g_videoDeadShown = false;
static void CALLBACK VideoTimer(HWND, UINT, UINT_PTR id, DWORD)
{
    KillTimer(nullptr, id);
    MessageBoxW(GetActiveWindow(),
                g_videoDeadShown ? L"The encoder stopped during export. Earlier video frames may be lost. "
                                   L"Check the PNG files and any WAV, then export again."
                                 : L"The H.265 export is incomplete. Check the output folder for a partial video, "
                                   L"fallback PNGs and any separate WAV. Please export again.",
                L"Optifilm", MB_OK | MB_ICONWARNING);
}

// every queued frame on disk before SFM wraps up the export (and quits, with -sfm_autolayoff), its wav is only complete
// after that, so the video gets finished last
static void __fastcall hkEndLayoff(void* self, void*, int arg)
{
    g_finishing = true;
    ReadbackExportOver();
    AcquireSRWLockExclusive(&g_lock);
    while (g_queued || g_running || g_extPending || g_recovering)
    {
        CheckEncoderStall();
        SleepConditionVariableSRW(&g_spaceOrDone, &g_lock, 1000, 0);
    }
    ReleaseSRWLockExclusive(&g_lock);
    StopWorkers();
    g_endLayoffHook.thiscall<void>(self, arg);
    FinishVideo();
    StopEncoder();
    g_finishing = false;
    RefreshImageExportHooks();

    const bool unattended = wcsstr(GetCommandLineW(), L"-sfm_autolayoff") != nullptr;
    if (g_videoIncomplete || g_videoDead)
    {
        LOG("image export: incomplete H.265 export, check the output folder\n");
        g_videoDeadShown = g_videoDead;
        if (!unattended)
            SetTimer(nullptr, 0, 300, &VideoTimer);
    }
    g_videoIncomplete = g_videoDead = false;
    if (const LONG failed = InterlockedExchange(&g_failed, 0))
    {
        LOG("image export: %d frame(s) could not be written, the image sequence has gaps\n", int(failed));
        // unattended exports (-sfm_autolayoff quits when done) only get the log line, a box would hold them up
        if (!unattended)
        {
            g_failedShown = failed;
            SetTimer(nullptr, 0, 300, &FailedTimer);
        }
    }
}

template <typename T>
static T QtGui(HMODULE m, const char* name)
{
    return reinterpret_cast<T>(GetProcAddress(m, name));
}

bool InstallImageExport()
{
    HMODULE qtGui = GetModuleHandleA("QtGui4.dll");
    HMODULE qtCore = GetModuleHandleA("QtCore4.dll");
    if (!qtGui || !qtCore)
        return false;
    void* save = GetProcAddress(qtGui, "?save@QImage@@QBE_NABVQString@@PBDH@Z");
    QImage_copy = QtGui<fnCopy>(qtGui, "?copy@QImage@@QBE?AV1@ABVQRect@@@Z");
    QImage_dtor = QtGui<fnDtor>(qtGui, "??1QImage@@UAE@XZ");
    QImage_byteCount = QtGui<fnInt>(qtGui, "?byteCount@QImage@@QBEHXZ");
    QImage_width = QtGui<fnInt>(qtGui, "?width@QImage@@QBEHXZ");
    QImage_height = QtGui<fnInt>(qtGui, "?height@QImage@@QBEHXZ");
    QImage_bytesPerLine = QtGui<fnInt>(qtGui, "?bytesPerLine@QImage@@QBEHXZ");
    QImage_format = QtGui<fnInt>(qtGui, "?format@QImage@@QBE?AW4Format@1@XZ");
    QImage_bits = QtGui<fnBits>(qtGui, "?bits@QImage@@QBEPBEXZ");
    QString_free = QtGui<fnFreeData>(qtCore, "?free@QString@@CAXPAUData@1@@Z");
    QImage_fromData = QtGui<fnFromData>(qtGui, "??0QImage@@QAE@PBEHHHW4Format@0@@Z");
    // push ebp; mov ebp,esp; sub esp,354h | push ebp; mov ebp,esp; sub esp,0Ch; push ebx; push esi; mov esi,ecx
    static const BYTE kWritePrologue[] = {0x55, 0x8B, 0xEC, 0x81, 0xEC, 0x54, 0x03, 0x00, 0x00};
    static const BYTE kEndPrologue[] = {0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x0C, 0x53, 0x56, 0x8B, 0xF1};
    const BYTE* write = reinterpret_cast<const BYTE*>(ifm_base + kWriteFrame);
    const BYTE* end = reinterpret_cast<const BYTE*>(ifm_base + kEndLayoff);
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
    g_endLayoffHook = safetyhook::create_inline(const_cast<BYTE*>(end), reinterpret_cast<void*>(&hkEndLayoff));
    if (!g_endLayoffHook)
    {
        LOG("image export: hook failed, not installed\n");
        return false;
    }
    g_saveHook = safetyhook::create_inline(save, reinterpret_cast<void*>(&hkSave), SafetyHookInline::StartDisabled);
    if (g_saveHook)
        g_saveOriginal = g_saveHook.original<fnSave>();
    atexit([] {
        ForgetIfTargetUnloaded(g_saveHook);
        ForgetIfTargetUnloaded(g_endLayoffHook);
    });
    LOG("image export %s (background %s, fast png %s, optifilm_encoder.exe %s)\n", g_saveHook ? "installed" : "failed",
        Opt::asyncImageExport ? "ON" : "OFF", Opt::fastPngCompression ? "ON" : "OFF",
        Opt::externalPngEncoder ? "ON" : "OFF");
    if (g_saveHook)
        InstallFrameReadback(&ReadbackReady, &SendReadback, &ReleaseName);
    return bool(g_saveHook);
}

bool ExportInProgress()
{
    return g_finishing || SfmExporting();
}

// EndLayoff stays installed even for synchronous saves. Only it can reliably thaw windows
// and drain GPU slots that haven't reached the encoder yet. Apply F6 / Settings after that.
void RefreshImageExportHooks()
{
    if (!g_saveHook || g_finishing || SfmExportingMovie())
        return;
    Switch(g_saveHook, Opt::asyncImageExport);
    g_async = g_saveHook.enabled() && Opt::asyncImageExport;
    g_external = Opt::externalPngEncoder;
    g_fastPng = Opt::fastPngCompression;
    g_wantVideo = g_async && g_external && Opt::videoExport;
    RefreshFrameReadbackHooks();
}
// -----------------------------------------------------------------------------
