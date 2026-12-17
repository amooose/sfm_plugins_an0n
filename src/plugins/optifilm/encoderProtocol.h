#pragma once
#include <cstdint>

// ------------------ Handle optifilm <-> optifilm_encoder.exe messages ------------------
// optifilm (32 bit, inside SFM) puts each frame in its own pagefile backed section, duplicates the handle into the
// encoder (64 bit, own memory) and sends a request down a pipe, the encoder answers every request with a reply
// optifilm_encoder.exe <request pipe read handle> <reply pipe write handle>, both hex, inherited
// PNG: every frame is its own file. video: all frames go into one .mp4 in the order they were sent, a kFlagVideoEnd request
// finishes it. a frame answered with ok = 0 isn't on disk, optifilm writes it as a PNG itself
// optifilm_encoder.exe -canencode = only says if this PC can make H.265, exit code 0 = yes
// only fixed size uint32 fields so the 32 and 64 bit builds agree on the layout
namespace EncoderProtocol {

constexpr uint32_t kMagic = 0x4E45464F; // "OFEN"
constexpr uint32_t kMaxPath = 520;
constexpr uint32_t kFlagFast = 1; // fpng's fastest mode, else FPNG_ENCODE_SLOWER (smaller files)
constexpr uint32_t kFlagVideo = 2; // path = the .mp4
constexpr uint32_t kFlagVideoEnd = 4; // no section, path = the .wav that goes in, empty = no sound

struct Request
{
    uint32_t magic;
    uint32_t id;
    uint32_t sectionLo, sectionHi; // section HANDLE, valid in the encoder process, it closes it
    uint32_t width, height, channels; // tightly packed rows, RGB (3) or BGRX (4, the last byte is ignored)
    uint32_t flags;
    uint32_t fpsNum, fpsDen; // video only
    wchar_t path[kMaxPath]; // absolute, zero terminated
};

struct Reply
{
    uint32_t id;
    uint32_t ok;
};

} // namespace EncoderProtocol
// -----------------------------------------------------------------------------
