#pragma once

// movie export to PNG / MP4: the finished picture is picked up a frame or two later, so SFM never waits for the
// graphics card, and everything after that happens off the main thread. on/off = Opt::fastExport

struct ReadbackFrame
{
    const unsigned char* pixels; // BGRX, only valid while in the callback
    int stride, width, height;
    void* name; // QString::Data* of the .png, one reference held for the callback's caller
    int quality;
};

// ready = main thread, asked once per frame: is there somewhere to send frames to
// send = the readback's own thread, in frame order
bool InstallFrameReadback(bool (*ready)(), void (*send)(const ReadbackFrame& frame), void (*releaseName)(void* name));
void RefreshFrameReadbackHooks();

// main thread, from QImage::save inside the export: true = this frame's pixels are still on the graphics card, it's taken care of
bool ReadbackTookFrame(void* name, int quality);
// main thread: everything taken so far has been through send
void FinishReadback();
// main thread: the export ended or got cancelled, SFM's windows work normally again
void ReadbackExportOver();
