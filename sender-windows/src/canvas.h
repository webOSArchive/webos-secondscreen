#pragma once
#include <windows.h>

#include <algorithm>
#include <cmath>

/// The receiver stretches every frame to its 1024×768 screen, so every
/// frame is exactly that size: the display aspect-fit inside it, centred on
/// black. Touch mapping and (later) cursor positions use the same rect.
constexpr int kCanvasW = 1024;
constexpr int kCanvasH = 768;

/// Where a w×h display lands on the canvas. Even sizes, as on the Mac.
inline RECT fitRect(int w, int h) {
    if (w <= 0 || h <= 0) return RECT{0, 0, kCanvasW, kCanvasH};
    double s = std::min(double(kCanvasW) / w, double(kCanvasH) / h);
    int ow = std::min(kCanvasW, int(std::lround(w * s)) & ~1);
    int oh = std::min(kCanvasH, int(std::lround(h * s)) & ~1);
    int x = (kCanvasW - ow) / 2, y = (kCanvasH - oh) / 2;
    return RECT{x, y, x + ow, y + oh};
}
