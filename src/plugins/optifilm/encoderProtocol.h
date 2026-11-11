#pragma once
#include <cstdint>

// ------------------ Handle optifilm <-> optifilm_encoder.exe messages ------------------
// optifilm (32 bit, inside SFM) puts each frame in its own pagefile backed section, duplicates the handle into the
// encoder (64 bit, own memory) and sends a request down a pipe, the encoder answers every request with a reply
// optifilm_encoder.exe <request pipe read handle> <reply pipe write handle>, both hex, inherited
// only fixed size uint32 fields so the 32 and 64 bit builds agree on the layout
namespace EncoderProtocol {

constexpr uint32_t kMagic    = 0x4E45464F; // "OFEN"
constexpr uint32_t kMaxPath  = 520;
constexpr uint32_t kFlagFast = 1; // fpng's fastest mode, else FPNG_ENCODE_SLOWER (smaller files)

struct Request
{
    uint32_t magic;
    uint32_t id;
    uint32_t sectionLo, sectionHi; // section HANDLE, valid in the encoder process, it closes it
    uint32_t width, height, channels; // tightly packed rows, RGB (3) or RGBA (4)
    uint32_t flags;
    wchar_t  path[kMaxPath]; // absolute, zero terminated
};

struct Reply
{
    uint32_t id;
    uint32_t ok;
};

} // namespace EncoderProtocol
// -----------------------------------------------------------------------------
