#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <codecapi.h>
#include <strmif.h>
#include <wrl/client.h>
#include <cstring>
#include <cmath>
#include "encoderProtocol.h"
#include <string>
#include <vector>
#include "videoWriter.h"

#pragma comment(lib, "delayimp.lib") // both dlls are loaded on first use, see the vcxproj
#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")

// ------------------ Handle writing the export as one H.265 .mp4 ------------------
// windows' media foundation does the work: it uses the encoder in the graphics card (nvidia, amd, intel) and writes the mp4
// SFM only finishes its wav after the last frame. Keep the picture and the mux in private
// files beside the destination. Publish by rename only after the writer has finished.

using Microsoft::WRL::ComPtr;

constexpr UINT32 kAudioBytesPerSecond = 24000; // aac 192 kbit, the most windows' encoder does

static ComPtr<IMFSinkWriter> g_writer;
static DWORD g_stream = 0;
static std::wstring g_path, g_temp;
static int g_width = 0, g_height = 0; // even
static uint32_t g_num = 0, g_den = 0;
static int64_t g_frames = 0;

static int Even(int v)
{
    return (v + 1) & ~1;
}

static int64_t FrameTime(int64_t n) // 100 ns units, from the frame number so it never drifts
{
    return n * 10000000ll * g_den / g_num;
}

bool Video::Start()
{
    // windows N without the media feature pack doesn't have them
    static const bool ok = LoadLibraryW(L"mfplat.dll") && LoadLibraryW(L"mfreadwrite.dll") &&
                           SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)) &&
                           SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE));
    return ok;
}

// ---- picture ----
size_t Video::FrameBytes(int width, int height)
{
    return size_t(Even(width)) * Even(height) * 3 / 2;
}

// BT.709, video range, 16 bit fixed point. odd sizes repeat their last row / column
template <int kSize, int kRed, int kBlue>
static void Convert(const uint8_t* rgb, int width, int height, uint8_t* nv12)
{
    const int w = Even(width), h = Even(height);
    uint8_t* uv = nv12 + size_t(w) * h;
    for (int y = 0; y < h; y += 2)
    {
        const uint8_t* row[2] = {rgb + size_t(width) * kSize * y, rgb + size_t(width) * kSize * (y + 1 < height ? y + 1 : y)};
        uint8_t* out[2] = {nv12 + size_t(w) * y, nv12 + size_t(w) * (y + 1)};
        for (int x = 0; x < w; x += 2)
        {
            const int x1 = x + 1 < width ? x + 1 : x;
            int r = 0, g = 0, b = 0;
            for (int j = 0; j < 2; ++j)
            {
                const uint8_t* p = row[j] + x * kSize;
                const uint8_t* q = row[j] + x1 * kSize;
                out[j][x] = uint8_t((11966 * p[kRed] + 40254 * p[1] + 4064 * p[kBlue] + (16 << 16) + 32768) >> 16);
                out[j][x + 1] = uint8_t((11966 * q[kRed] + 40254 * q[1] + 4064 * q[kBlue] + (16 << 16) + 32768) >> 16);
                r += p[kRed] + q[kRed];
                g += p[1] + q[1];
                b += p[kBlue] + q[kBlue];
            }
            uv[x] = uint8_t((-6596 * r - 22189 * g + 28784 * b + (128 << 18) + 131072) >> 18);
            uv[x + 1] = uint8_t((28784 * r - 26145 * g - 2639 * b + (128 << 18) + 131072) >> 18);
        }
        uv += w;
    }
}

void Video::ToNv12(const uint8_t* pixels, bool bgrx, int width, int height, uint8_t* nv12)
{
    bgrx ? Convert<4, 2, 0>(pixels, width, height, nv12) : Convert<3, 0, 2>(pixels, width, height, nv12);
}

static HRESULT VideoType(IMFMediaType** out, const GUID& subtype)
{
    ComPtr<IMFMediaType> t;
    HRESULT hr = MFCreateMediaType(&t);
    if (FAILED(hr))
        return hr;
    t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    t->SetGUID(MF_MT_SUBTYPE, subtype);
    t->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    MFSetAttributeSize(t.Get(), MF_MT_FRAME_SIZE, g_width, g_height);
    MFSetAttributeRatio(t.Get(), MF_MT_FRAME_RATE, g_num, g_den);
    MFSetAttributeRatio(t.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    t->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
    t->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
    t->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
    t->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
    *out = t.Detach();
    return S_OK;
}

static HRESULT MakeWriter(const wchar_t* path, IMFSinkWriter** out)
{
    ComPtr<IMFAttributes> a;
    HRESULT hr = MFCreateAttributes(&a, 4);
    if (FAILED(hr))
        return hr;
    a->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
    a->SetGUID(MF_TRANSCODE_CONTAINERTYPE, MFTranscodeContainerType_MPEG4);
    return MFCreateSinkWriterFromURL(path, nullptr, a.Get(), out);
}

static HRESULT OpenWriter(const wchar_t* path, uint32_t quality)
{
    ComPtr<IMFMediaType> coded, raw;
    ComPtr<IMFAttributes> params;
    HRESULT hr = MakeWriter(path, &g_writer);
    if (FAILED(hr) || FAILED(hr = VideoType(&coded, MFVideoFormat_HEVC)) || FAILED(hr = VideoType(&raw, MFVideoFormat_NV12)))
        return hr;
    // Some encoders only honor the bitrate. Preserve the old target at 85% and
    // double it per 15 points, with the same 400 Mbps ceiling.
    const double bits = double(g_width) * g_height * g_num / g_den * 0.25;
    const double scale = std::exp2((double(quality) - EncoderProtocol::kDefaultVideoQuality) / 15.0);
    const double target = (bits < 4e6 ? 4e6 : bits > 4e8 ? 4e8 : bits) * scale;
    coded->SetUINT32(MF_MT_AVG_BITRATE, UINT32(target > 4e8 ? 4e8 : target));
    coded->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH265VProfile_Main_420_8);
    raw->SetUINT32(MF_MT_DEFAULT_STRIDE, g_width);
    if (FAILED(hr = g_writer->AddStream(coded.Get(), &g_stream)) || FAILED(hr = MFCreateAttributes(&params, 4)))
        return hr;
    params->SetUINT32(CODECAPI_AVEncCommonRateControlMode, eAVEncCommonRateControlMode_Quality);
    params->SetUINT32(CODECAPI_AVEncCommonQuality, quality);
    params->SetUINT32(CODECAPI_AVEncMPVGOPSize, (g_num + g_den / 2) / g_den); // a full picture every second, for scrubbing in editors
    if (FAILED(hr = g_writer->SetInputMediaType(g_stream, raw.Get(), params.Get())))
        return hr;
    return g_writer->BeginWriting();
}

bool Video::IsOpen()
{
    return g_writer != nullptr;
}

// Reserve the name first. Neither a previous export nor a user's <name>.video.mp4 is ours to delete.
static bool ReserveTemp(std::wstring& path)
{
    GUID id;
    wchar_t tag[40];
    if (FAILED(CoCreateGuid(&id)) || !StringFromGUID2(id, tag, 40))
        return false;
    const std::wstring candidate = g_path.substr(0, g_path.find_last_of(L"\\/") + 1) + L"optifilm-" + tag + L".mp4";
    HANDLE file = CreateFileW(candidate.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return false;
    CloseHandle(file);
    path = candidate;
    return true;
}

// Another export could have taken the chosen name in the meantime. Never replace it.
static bool Publish(const std::wstring& file)
{
    std::wstring dest = g_path;
    for (int i = 2; ; ++i)
    {
        if (MoveFileW(file.c_str(), dest.c_str()))
            return true;
        const DWORD error = GetLastError();
        if ((error != ERROR_ALREADY_EXISTS && error != ERROR_FILE_EXISTS) || i > 999)
            return false; // leave the finished file for recovery
        dest = g_path.substr(0, g_path.rfind(L'.')) + L" (" + std::to_wstring(i) + L").mp4";
    }
}

bool Video::Open(const wchar_t* path, int width, int height, uint32_t fpsNum, uint32_t fpsDen, uint32_t quality)
{
    if (!Start() || g_writer || !fpsNum || !fpsDen || width <= 0 || height <= 0)
        return false;
    g_width = Even(width);
    g_height = Even(height);
    g_num = fpsNum;
    g_den = fpsDen;
    g_frames = 0;
    g_path = path;
    if (!ReserveTemp(g_temp))
        return false;
    if (SUCCEEDED(OpenWriter(g_temp.c_str(), quality)))
        return true;
    g_writer.Reset();
    DeleteFileW(g_temp.c_str());
    return false;
}

bool Video::WriteFrame(const uint8_t* nv12)
{
    ComPtr<IMFMediaBuffer> buffer;
    ComPtr<IMFSample> sample;
    BYTE* to = nullptr;
    const DWORD bytes = DWORD(FrameBytes(g_width, g_height));
    if (!g_writer || FAILED(MFCreateMemoryBuffer(bytes, &buffer)) || FAILED(buffer->Lock(&to, nullptr, nullptr)))
        return false;
    memcpy(to, nv12, bytes);
    buffer->Unlock();
    buffer->SetCurrentLength(bytes);
    if (FAILED(MFCreateSample(&sample)) || FAILED(sample->AddBuffer(buffer.Get())))
        return false;
    sample->SetSampleTime(FrameTime(g_frames));
    sample->SetSampleDuration(FrameTime(g_frames + 1) - FrameTime(g_frames));
    if (FAILED(g_writer->WriteSample(g_stream, sample.Get())))
        return false;
    ++g_frames;
    return true;
}

// ---- sound ----
// the mp4 writer wants VPS + SPS + PPS up front, windows' mp4 reader doesn't tell them, but the first picture starts with
// them. only those three: with the marker that comes next still in there the writer says it found no header
static bool StreamHeader(IMFSample* first, std::vector<BYTE>& out)
{
    ComPtr<IMFMediaBuffer> buffer;
    BYTE* d = nullptr;
    DWORD n = 0;
    if (FAILED(first->ConvertToContiguousBuffer(&buffer)) || FAILED(buffer->Lock(&d, nullptr, &n)))
        return false;
    for (DWORD i = 0; i + 3 < n; ++i)
        if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1)
        {
            const int type = d[i + 3] >> 1 & 63; // 32 - 34 = VPS, SPS, PPS
            if (type < 32 || type > 34)
            {
                out.assign(d, d + (i && !d[i - 1] ? i - 1 : i));
                break;
            }
        }
    buffer->Unlock();
    return !out.empty();
}

// copies the picture as it is and puts the wav (as aac) next to it
static HRESULT AddSound(const wchar_t* video, const wchar_t* wav, const wchar_t* out)
{
    ComPtr<IMFSourceReader> pictures, sound;
    ComPtr<IMFSinkWriter> writer;
    ComPtr<IMFMediaType> coded, pcm, pcmFull, aac;
    HRESULT hr;
    constexpr DWORD kVideo = DWORD(MF_SOURCE_READER_FIRST_VIDEO_STREAM), kAudio = DWORD(MF_SOURCE_READER_FIRST_AUDIO_STREAM);
    if (FAILED(hr = MFCreateSourceReaderFromURL(video, nullptr, &pictures)) ||
        FAILED(hr = VideoType(&coded, MFVideoFormat_HEVC)) ||
        FAILED(hr = MFCreateSourceReaderFromURL(wav, nullptr, &sound)) || FAILED(hr = MFCreateMediaType(&pcm)))
        return hr;
    pcm->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    pcm->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
    UINT32 rate = 0, channels = 0;
    if (FAILED(hr = sound->SetCurrentMediaType(kAudio, nullptr, pcm.Get())) ||
        FAILED(hr = sound->GetCurrentMediaType(kAudio, &pcmFull)) ||
        FAILED(hr = pcmFull->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &rate)) ||
        FAILED(hr = pcmFull->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &channels)) || FAILED(hr = MFCreateMediaType(&aac)))
        return hr;
    aac->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    aac->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
    aac->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    aac->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, rate);
    aac->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, channels);
    aac->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, kAudioBytesPerSecond);
    DWORD outVideo = 0, outAudio = 0, flags = 0;
    ComPtr<IMFSample> next; // the first picture, read early for the header
    LONGLONG at[2] = {0, 0}; // picture, sound
    std::vector<BYTE> header;
    if (FAILED(hr = pictures->ReadSample(kVideo, 0, nullptr, &flags, &at[0], &next)))
        return hr;
    if (!next || !StreamHeader(next.Get(), header))
        return E_FAIL;
    coded->SetBlob(MF_MT_MPEG_SEQUENCE_HEADER, header.data(), UINT32(header.size()));
    if (FAILED(hr = MakeWriter(out, &writer)) || FAILED(hr = writer->AddStream(coded.Get(), &outVideo)) ||
        FAILED(hr = writer->SetInputMediaType(outVideo, coded.Get(), nullptr)) ||
        FAILED(hr = writer->AddStream(aac.Get(), &outAudio)) ||
        FAILED(hr = writer->SetInputMediaType(outAudio, pcmFull.Get(), nullptr)) || FAILED(hr = writer->BeginWriting()))
        return hr;

    // whichever is behind goes next, so picture and sound lie next to each other in the file
    if (FAILED(hr = writer->WriteSample(outVideo, next.Get())))
        return hr;
    bool done[2] = {false, false};
    while (!done[0] || !done[1])
    {
        const int i = done[0] ? 1 : done[1] ? 0 : at[1] < at[0] ? 1 : 0;
        ComPtr<IMFSample> sample;
        flags = 0;
        if (FAILED(hr = (i ? sound : pictures)->ReadSample(i ? kAudio : kVideo, 0, nullptr, &flags, &at[i], &sample)))
            return hr;
        if (sample && FAILED(hr = writer->WriteSample(i ? outAudio : outVideo, sample.Get())))
            return hr;
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM)
        {
            done[i] = true;
            writer->NotifyEndOfSegment(i ? outAudio : outVideo);
        }
    }
    return writer->Finalize();
}

static bool FinalizePicture()
{
    if (!g_writer)
        return false;
    const bool ok = SUCCEEDED(g_writer->Finalize()) && g_frames;
    g_writer.Reset();
    if (!ok)
    {
        DeleteFileW(g_temp.c_str());
        return false;
    }
    return true;
}

bool Video::Close(const wchar_t* wav)
{
    if (!FinalizePicture())
        return false;
    if (wav && *wav)
    {
        std::wstring mux;
        if (ReserveTemp(mux))
        {
            if (SUCCEEDED(AddSound(g_temp.c_str(), wav, mux.c_str())))
            {
                DeleteFileW(g_temp.c_str());
                return Publish(mux);
            }
            DeleteFileW(mux.c_str());
        }
        Publish(g_temp); // silent picture, report failure so the WAV stays
        return false;
    }
    return Publish(g_temp);
}

bool Video::CanEncode()
{
    wchar_t dir[MAX_PATH];
    const DWORD n = GetTempPathW(MAX_PATH, dir);
    if (!n || n >= MAX_PATH)
        return false;
    constexpr int w = 640, h = 360;
    if (!Open(dir, w, h, 24, 1, EncoderProtocol::kDefaultVideoQuality))
        return false;
    const std::vector<uint8_t> grey(FrameBytes(w, h), 128);
    bool ok = true;
    for (int i = 0; i < 5; ++i)
        ok = WriteFrame(grey.data()) && ok;
    if (!FinalizePicture())
        return false;
    DeleteFileW(g_temp.c_str());
    return ok;
}
// -----------------------------------------------------------------------------
