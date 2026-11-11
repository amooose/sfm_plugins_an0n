#include <windows.h>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <vector>
#include "fpng.h"
#include "encoderProtocol.h"

// ------------------ Handle encoding SFM's export frames (optifilm_encoder.exe, started by optifilm) ------------------

namespace {

using EncoderProtocol::Reply;
using EncoderProtocol::Request;

HANDLE               g_requests = nullptr, g_replies = nullptr;
SRWLOCK              g_lock     = SRWLOCK_INIT, g_replyLock = SRWLOCK_INIT;
CONDITION_VARIABLE   g_haveJob  = CONDITION_VARIABLE_INIT;
std::deque<Request*> g_queue;
bool                 g_closing = false;

bool ReadAll(HANDLE h, void* buf, DWORD size)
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

void SendReply(uint32_t id, bool ok)
{
    const Reply r = {id, ok ? 1u : 0u};
    DWORD       written = 0;
    AcquireSRWLockExclusive(&g_replyLock);
    WriteFile(g_replies, &r, sizeof(r), &written, nullptr);
    ReleaseSRWLockExclusive(&g_replyLock);
}

bool Encode(const Request& r, std::vector<uint8_t>& png)
{
    HANDLE section = reinterpret_cast<HANDLE>(uintptr_t(r.sectionLo) | uintptr_t(r.sectionHi) << 32);
    const size_t bytes = size_t(r.width) * r.height * r.channels;
    bool         ok    = false;
    if (const void* pixels = MapViewOfFile(section, FILE_MAP_READ, 0, 0, bytes))
    {
        const uint32_t flags = r.flags & EncoderProtocol::kFlagFast ? 0 : fpng::FPNG_ENCODE_SLOWER;
        ok = fpng::fpng_encode_image_to_memory(pixels, r.width, r.height, r.channels, png, flags);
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

DWORD WINAPI Worker(LPVOID)
{
    std::vector<uint8_t> png;
    for (;;)
    {
        AcquireSRWLockExclusive(&g_lock);
        while (g_queue.empty() && !g_closing)
            SleepConditionVariableSRW(&g_haveJob, &g_lock, INFINITE, 0);
        if (g_queue.empty())
        {
            ReleaseSRWLockExclusive(&g_lock);
            return 0;
        }
        Request* r = g_queue.front();
        g_queue.pop_front();
        ReleaseSRWLockExclusive(&g_lock);

        SendReply(r->id, Encode(*r, png));
        delete r;
    }
}

} // namespace

int wmain(int argc, wchar_t** argv)
{
    if (argc < 3)
        return 1;
    g_requests = reinterpret_cast<HANDLE>(uintptr_t(wcstoull(argv[1], nullptr, 16)));
    g_replies  = reinterpret_cast<HANDLE>(uintptr_t(wcstoull(argv[2], nullptr, 16)));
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
        AcquireSRWLockExclusive(&g_lock);
        g_queue.push_back(r);
        ReleaseSRWLockExclusive(&g_lock);
        WakeConditionVariable(&g_haveJob);
    }

    AcquireSRWLockExclusive(&g_lock);
    g_closing = true;
    ReleaseSRWLockExclusive(&g_lock);
    WakeAllConditionVariable(&g_haveJob);
    WaitForMultipleObjects(DWORD(workers.size()), workers.data(), TRUE, INFINITE);
    return 0;
}
