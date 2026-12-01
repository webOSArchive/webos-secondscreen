#pragma once
/* Native-size BGRX frame → baseline JPEG, letterboxed onto a black
 * 1024×768 canvas so the receiver (which stretches every frame
 * fullscreen) never distorts the aspect ratio. WIC only. */
#include "capture.h"

#include <wincodec.h>
#include <windows.h>
#include <wrl/client.h>

#include <cstdint>
#include <unordered_map>
#include <vector>

class JpegEncoder {
public:
    JpegEncoder() = default;
    ~JpegEncoder();
    JpegEncoder(const JpegEncoder&) = delete;
    JpegEncoder& operator=(const JpegEncoder&) = delete;

    /// Call on a thread with COM initialised.
    bool init(double quality);

    /// bakeCursor: draw the system pointer into the frame (a receiver that
    /// can't draw its own — protocol v2).
    bool encode(const Frame& f, bool bakeCursor, std::vector<uint8_t>& out);

private:
    bool ensureDib(int w, int h);
    void drawCursor(const Frame& f);

    Microsoft::WRL::ComPtr<IWICImagingFactory> wic_;
    float quality_ = 0.6f;
    std::vector<uint8_t> canvas_;  // kCanvasW × kCanvasH BGRX
    HDC dc_ = nullptr;
    HBITMAP dib_ = nullptr;
    HGDIOBJ oldBmp_ = nullptr;
    void* dibBits_ = nullptr;
    int dibW_ = 0, dibH_ = 0;
    std::unordered_map<HCURSOR, POINT> hotspots_;
};
