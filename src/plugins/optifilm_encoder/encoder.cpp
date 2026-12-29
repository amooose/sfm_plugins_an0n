#include <windows.h>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <map>
#include <vector>
#include "fpng.h"
#include "encoderProtocol.h"
#include "videoWriter.h"

// ------------------ Handle encoding SFM's export frames (optifilm_encoder.exe, started by optifilm) ------------------

using EncoderProtocol::Reply;
using EncoderProtocol::Request;

static HANDLE g_requests = nullptr, g_replies = nullptr;
static SRWLOCK g_lock = SRWLOCK_INIT, g_replyLock = SRWLOCK_INIT;
static CONDITION_VARIABLE g_haveJob = CONDITION_VARIABLE_INIT;

struct Job
{
    Request* r;
    uint32_t seq; // video: its place in the film
};
static std::deque<Job> g_queue;
static bool g_closing = false;

// video: the workers convert frames in any order, one thread writes them in the right one
struct VideoFrame
{
    Request* r;
    std::vector<uint8_t> nv12; // empty = it couldn't be read
};
constexpr size_t kMaxReady = 24; // converted frames waiting for the video encoder
static std::map<uint32_t, VideoFrame> g_ready;
static std::vector<std::vector<uint8_t>> g_spare; // used buffers, new ones cost page faults
static CONDITION_VARIABLE g_haveReady = CONDITION_VARIABLE_INIT;
static HANDLE g_videoThread = nullptr;
static uint32_t g_videoSeq = 0;
static bool g_videoClosing = false;

static bool ReadAll(HANDLE h, void* buf, DWORD size)
{
    auto* p = static_cast<char*>(buf);
    while (size)
    {
        DWORD got = 0;
        if (!ReadFile(h, p, size, &got, nullptr) || !got)
            return false;
        p += got;
        size -= got;
    }
    return true;
}

static void SendReply(uint32_t id, bool ok)
{
    const Reply r = {id, ok ? 1u : 0u};
    DWORD written = 0;
    AcquireSRWLockExclusive(&g_replyLock);
    WriteFile(g_replies, &r, sizeof(r), &written, nullptr);
    ReleaseSRWLockExclusive(&g_replyLock);
}

static HANDLE Section(const Request& r)
{
    return reinterpret_cast<HANDLE>(uintptr_t(r.sectionLo) | uintptr_t(r.sectionHi) << 32);
}

static bool Encode(const Request& r, std::vector<uint8_t>& png, std::vector<uint8_t>& rgb)
{
    HANDLE section = Section(r);
    const size_t bytes = size_t(r.width) * r.height * r.channels;
    bool ok = false;
    if (const void* pixels = MapViewOfFile(section, FILE_MAP_READ, 0, 0, bytes))
    {
        const uint32_t flags = r.flags & EncoderProtocol::kFlagFast ? 0 : fpng::FPNG_ENCODE_SLOWER;
        const void* from = pixels;
        if (r.channels == 4)
        {
            // BGRX, straight off the graphics card
            rgb.resize(size_t(r.width) * r.height * 3);
            const auto* p = static_cast<const uint8_t*>(pixels);
            uint8_t* out = rgb.data();
            for (size_t i = size_t(r.width) * r.height; i; --i, p += 4, out += 3)
            {
                out[0] = p[2];
                out[1] = p[1];
                out[2] = p[0];
            }
            from = rgb.data();
        }
        ok = fpng::fpng_encode_image_to_memory(from, r.width, r.height, 3, png, flags);
        UnmapViewOfFile(pixels);
    }
    CloseHandle(section);
    if (!ok)
        return false;

    wchar_t path[EncoderProtocol::kMaxPath];
    memcpy(path, r.path, sizeof(path));
    path[EncoderProtocol::kMaxPath - 1] = 0;
    HANDLE file = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return false;
    DWORD written = 0;
    ok = WriteFile(file, png.data(), DWORD(png.size()), &written, nullptr) && written == png.size();
    CloseHandle(file);
    if (!ok)
        DeleteFileW(path);
    return ok;
}

// ---- video ----
static void Ready(uint32_t seq, VideoFrame&& f)
{
    AcquireSRWLockExclusive(&g_lock);
    g_ready.emplace(seq, std::move(f));
    ReleaseSRWLockExclusive(&g_lock);
    WakeConditionVariable(&g_haveReady);
}

static void Convert(const Job& job)
{
    VideoFrame f = {job.r};
    AcquireSRWLockExclusive(&g_lock);
    if (!g_spare.empty())
    {
        f.nv12 = std::move(g_spare.back());
        g_spare.pop_back();
    }
    ReleaseSRWLockExclusive(&g_lock);
    const Request& r = *job.r;
    HANDLE section = Section(r);
    const void* pixels = MapViewOfFile(section, FILE_MAP_READ, 0, 0, size_t(r.width) * r.height * r.channels);
    f.nv12.resize(pixels ? Video::FrameBytes(r.width, r.height) : 0);
    if (pixels)
    {
        Video::ToNv12(static_cast<const uint8_t*>(pixels), r.channels == 4, r.width, r.height, f.nv12.data());
        UnmapViewOfFile(pixels);
    }
    CloseHandle(section);
    Ready(job.seq, std::move(f));
}

static DWORD WINAPI VideoThread(LPVOID)
{
    bool failed = false; // the rest goes back to optifilm, what's in the video so far stays
    for (uint32_t next = 0;; ++next)
    {
        AcquireSRWLockExclusive(&g_lock);
        while (!g_ready.count(next) && !g_videoClosing)
            SleepConditionVariableSRW(&g_haveReady, &g_lock, INFINITE, 0);
        auto it = g_ready.find(next);
        if (it == g_ready.end())
        {
            // SFM went away without saying it's done, what it got to is still a film
            ReleaseSRWLockExclusive(&g_lock);
            Video::Close(nullptr);
            return 0;
        }
        VideoFrame f = std::move(it->second);
        g_ready.erase(it);
        ReleaseSRWLockExclusive(&g_lock);
        WakeAllConditionVariable(&g_haveJob); // room for more

        Request& r = *f.r;
        r.path[EncoderProtocol::kMaxPath - 1] = 0;
        bool ok = !failed;
        if (r.flags & EncoderProtocol::kFlagVideoEnd)
        {
            ok = Video::Close(r.path) && ok;
            failed = false;
        }
        else
        {
            ok = ok && !f.nv12.empty() &&
                 (Video::IsOpen() || Video::Open(r.path, r.width, r.height, r.fpsNum, r.fpsDen, EncoderProtocol::VideoQuality(r.flags))) &&
                 Video::WriteFrame(f.nv12.data());
            failed = !ok;
            AcquireSRWLockExclusive(&g_lock);
            g_spare.push_back(std::move(f.nv12));
            ReleaseSRWLockExclusive(&g_lock);
        }
        SendReply(r.id, ok);
        delete f.r;
    }
}

static DWORD WINAPI Worker(LPVOID)
{
    std::vector<uint8_t> png, rgb;
    for (;;)
    {
        AcquireSRWLockExclusive(&g_lock);
        // video frames only get taken while there's room, the next one the video needs is always already out
        while (g_queue.empty() ? !g_closing : (g_queue.front().r->flags & EncoderProtocol::kFlagVideo) && g_ready.size() >= kMaxReady)
            SleepConditionVariableSRW(&g_haveJob, &g_lock, INFINITE, 0);
        if (g_queue.empty())
        {
            ReleaseSRWLockExclusive(&g_lock);
            return 0;
        }
        const Job job = g_queue.front();
        g_queue.pop_front();
        ReleaseSRWLockExclusive(&g_lock);

        if (job.r->flags & EncoderProtocol::kFlagVideo)
        {
            Convert(job);
            continue;
        }
        SendReply(job.r->id, Encode(*job.r, png, rgb));
        delete job.r;
    }
}

int wmain(int argc, wchar_t** argv)
{
    if (argc == 2 && wcscmp(argv[1], L"-canencode") == 0)
        return Video::CanEncode() ? 0 : 2;
    if (argc < 3)
        return 1;
    g_requests = reinterpret_cast<HANDLE>(uintptr_t(wcstoull(argv[1], nullptr, 16)));
    g_replies = reinterpret_cast<HANDLE>(uintptr_t(wcstoull(argv[2], nullptr, 16)));
    SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS);
    fpng::fpng_init();

    // leave a couple of threads for SFM's main thread and the GPU driver
    SYSTEM_INFO si = {};
    GetSystemInfo(&si);
    const int threads = int(si.dwNumberOfProcessors) > 3 ? int(si.dwNumberOfProcessors) - 2 : 1;
    std::vector<HANDLE> workers;
    for (int i = 0; i < threads && i < 32; ++i)
        if (HANDLE t = CreateThread(nullptr, 0, Worker, nullptr, 0, nullptr))
            workers.push_back(t);

    for (;;)
    {
        auto* r = new Request;
        if (!ReadAll(g_requests, r, sizeof(*r)) || r->magic != EncoderProtocol::kMagic)
        {
            delete r;
            break;
        }
        uint32_t seq = 0;
        if (r->flags & (EncoderProtocol::kFlagVideo | EncoderProtocol::kFlagVideoEnd))
        {
            if (!g_videoThread)
                g_videoThread = CreateThread(nullptr, 0, VideoThread, nullptr, 0, nullptr);
            seq = g_videoSeq++;
        }
        if (r->flags & EncoderProtocol::kFlagVideoEnd)
        {
            Ready(seq, {r});
            continue;
        }
        AcquireSRWLockExclusive(&g_lock);
        g_queue.push_back({r, seq});
        ReleaseSRWLockExclusive(&g_lock);
        WakeConditionVariable(&g_haveJob);
    }

    AcquireSRWLockExclusive(&g_lock);
    g_closing = true;
    ReleaseSRWLockExclusive(&g_lock);
    WakeAllConditionVariable(&g_haveJob);
    WaitForMultipleObjects(DWORD(workers.size()), workers.data(), TRUE, INFINITE);
    if (g_videoThread)
    {
        AcquireSRWLockExclusive(&g_lock);
        g_videoClosing = true;
        ReleaseSRWLockExclusive(&g_lock);
        WakeConditionVariable(&g_haveReady);
        WaitForSingleObject(g_videoThread, INFINITE);
    }
    return 0;
}
