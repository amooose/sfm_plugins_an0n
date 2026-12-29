#pragma once
#include <cstdint>

// one .mp4 (H.265) out of the export's frames, see videoWriter.cpp
namespace Video {

bool Start(); // media foundation, once per process
bool CanEncode(); // a graphics card (or windows itself) that can make H.265 is there, tries it for real
bool Open(const wchar_t* path, int width, int height, uint32_t fpsNum, uint32_t fpsDen, uint32_t quality);
bool IsOpen();
size_t FrameBytes(int width, int height); // what ToNv12 fills
void ToNv12(const uint8_t* pixels, bool bgrx, int width, int height, uint8_t* nv12); // bgrx = 4 bytes, else RGB. any thread
bool WriteFrame(const uint8_t* nv12); // in order, one thread
bool Close(const wchar_t* wav); // finishes the file, wav = its sound, empty / missing = silent

}
// -----------------------------------------------------------------------------
