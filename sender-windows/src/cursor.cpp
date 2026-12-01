#include "cursor.h"

#include "canvas.h"
#include "log.h"

#include <objbase.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstring>

using Microsoft::WRL::ComPtr;

static constexpr double kPositionHz = 60.0;
static constexpr int kMaxCursor = 64;

CursorRelay::CursorRelay(std::function<RECT()> displayRect, Send send, std::function<bool()> retry,
                         std::function<std::pair<double, int>()> waitStats)
    : displayRect_(std::move(displayRect)),
      send_(std::move(send)),
      retry_(std::move(retry)),
      waitStats_(std::move(waitStats)) {}

CursorRelay::~CursorRelay() { stop(); }

void CursorRelay::start() { thread_ = std::thread(&CursorRelay::loop, this); }

void CursorRelay::stop() {
    stopping_ = true;
    if (thread_.joinable()) thread_.join();
}

// ------------------------------------------------------------------ image

namespace {
struct Dib {
    HBITMAP bmp = nullptr;
    uint32_t* bits = nullptr;
    ~Dib() {
        if (bmp) DeleteObject(bmp);
    }
    bool create(HDC dc, int w, int h) {
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof bi.bmiHeader;
        bi.bmiHeader.biWidth = w;
        bi.bmiHeader.biHeight = -h;  // top row first
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        void* p = nullptr;
        bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &p, nullptr, 0);
        bits = static_cast<uint32_t*>(p);
        return bmp != nullptr;
    }
};
}  // namespace

/// Renders the pointer over black and over white and solves for each
/// pixel's alpha: over black a pixel shows a·C, over white a·C + (1−a)·255,
/// so the difference is (1−a)·255 and the black render is already the
/// premultiplied colour. That one rule covers every kind of Windows pointer
/// — colour with alpha, colour with a mask, monochrome — without decoding
/// their formats.
///
/// Monochrome pointers can also *invert* what is under them (the classic
/// I-beam), which no RGBA image can express: such a pixel is white over
/// black and black over white. Those come out opaque black with a white
/// outline, which stays visible on any background, as an inverting pointer
/// does.
static bool renderPremultiplied(HCURSOR c, int& w, int& h, POINT& hot, std::vector<uint32_t>& px) {
    ICONINFO ii{};
    if (!GetIconInfo(c, &ii)) return false;
    BITMAP bm{};
    if (ii.hbmColor) {
        GetObject(ii.hbmColor, sizeof bm, &bm);
        w = bm.bmWidth;
        h = bm.bmHeight;
    } else {
        GetObject(ii.hbmMask, sizeof bm, &bm);  // AND mask over XOR mask, stacked
        w = bm.bmWidth;
        h = bm.bmHeight / 2;
    }
    hot = POINT{LONG(ii.xHotspot), LONG(ii.yHotspot)};
    if (ii.hbmMask) DeleteObject(ii.hbmMask);
    if (ii.hbmColor) DeleteObject(ii.hbmColor);
    if (w <= 0 || h <= 0 || w > 256 || h > 256) return false;

    HDC dc = CreateCompatibleDC(nullptr);
    if (!dc) return false;
    Dib onBlack, onWhite;
    bool ok = onBlack.create(dc, w, h) && onWhite.create(dc, w, h);
    if (ok) {
        const size_t n = size_t(w) * h;
        std::fill(onBlack.bits, onBlack.bits + n, 0x00000000u);
        std::fill(onWhite.bits, onWhite.bits + n, 0x00FFFFFFu);
        HGDIOBJ old = SelectObject(dc, onBlack.bmp);
        ok = DrawIconEx(dc, 0, 0, c, w, h, 0, nullptr, DI_NORMAL) != 0;
        SelectObject(dc, onWhite.bmp);
        ok = ok && DrawIconEx(dc, 0, 0, c, w, h, 0, nullptr, DI_NORMAL) != 0;
        SelectObject(dc, old);
        GdiFlush();
    }
    if (ok) {
        const size_t n = size_t(w) * h;
        px.assign(n, 0);
        std::vector<uint8_t> inverted(n, 0);
        for (size_t i = 0; i < n; i++) {
            uint32_t b = onBlack.bits[i], wh = onWhite.bits[i];
            int bB = b & 0xFF, bG = b >> 8 & 0xFF, bR = b >> 16 & 0xFF;
            int wB = wh & 0xFF, wG = wh >> 8 & 0xFF, wR = wh >> 16 & 0xFF;
            int d = ((wB - bB) + (wG - bG) + (wR - bR)) / 3;
            if (d < -64) {  // brighter over black than over white: inverting
                inverted[i] = 1;
                px[i] = 0xFF000000u;  // opaque black
                continue;
            }
            int a = std::clamp(255 - d, 0, 255);
            bB = std::min(bB, a);
            bG = std::min(bG, a);
            bR = std::min(bR, a);
            px[i] = uint32_t(a) << 24 | uint32_t(bR) << 16 | uint32_t(bG) << 8 | uint32_t(bB);
        }
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++) {
                if (!inverted[size_t(y) * w + x]) continue;
                for (int dy = -1; dy <= 1; dy++)
                    for (int dx = -1; dx <= 1; dx++) {
                        int nx = x + dx, ny = y + dy;
                        if (nx < 0 || ny < 0 || nx >= w || ny >= h) continue;
                        size_t j = size_t(ny) * w + nx;
                        if (!inverted[j] && (px[j] >> 24) == 0) px[j] = 0xFFFFFFFFu;  // opaque white rim
                    }
            }
    }
    DeleteDC(dc);
    return ok;
}

bool CursorRelay::imagePayload(HCURSOR cursor, double scale, std::vector<uint8_t>& out) {
    int w = 0, h = 0;
    POINT hot{};
    std::vector<uint32_t> px;
    if (!renderPremultiplied(cursor, w, h, hot, px)) return false;

    // The receiver draws the image 1:1 on its 1024×768 canvas, so it must
    // shrink with the display (mirroring 1680 px wide into 1024 is ×0.61).
    scale = std::min(scale, double(kMaxCursor) / std::max(w, h));
    int ow = std::max(1, int(std::lround(w * scale)));
    int oh = std::max(1, int(std::lround(h * scale)));
    int hx = std::clamp(int(std::lround(hot.x * scale)), 0, ow - 1);
    int hy = std::clamp(int(std::lround(hot.y * scale)), 0, oh - 1);

    std::vector<uint32_t> scaled;
    if (ow == w && oh == h) {
        scaled = std::move(px);
    } else {
        // Scale premultiplied, so transparent pixels' colour can't bleed in.
        ComPtr<IWICImagingFactory> wic;
        ComPtr<IWICBitmap> bmp;
        ComPtr<IWICBitmapScaler> sc;
        HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));
        if (SUCCEEDED(hr))
            hr = wic->CreateBitmapFromMemory(UINT(w), UINT(h), GUID_WICPixelFormat32bppPBGRA, UINT(w) * 4,
                                             UINT(px.size() * 4), reinterpret_cast<BYTE*>(px.data()), &bmp);
        if (SUCCEEDED(hr)) hr = wic->CreateBitmapScaler(&sc);
        if (SUCCEEDED(hr)) hr = sc->Initialize(bmp.Get(), UINT(ow), UINT(oh), WICBitmapInterpolationModeFant);
        scaled.assign(size_t(ow) * oh, 0);
        if (SUCCEEDED(hr))
            hr = sc->CopyPixels(nullptr, UINT(ow) * 4, UINT(scaled.size() * 4), reinterpret_cast<BYTE*>(scaled.data()));
        if (FAILED(hr)) {
            logMsg("cursor: scaling the image failed (%s)", hresultText(hr).c_str());
            return false;
        }
    }

    out.clear();
    out.reserve(8 + scaled.size() * 4);
    for (int v : {ow, oh, hx, hy}) {
        out.push_back(uint8_t(v >> 8));
        out.push_back(uint8_t(v));
    }
    for (uint32_t p : scaled) {  // premultiplied BGRA → straight RGBA
        int a = int(p >> 24);
        int r = int(p >> 16 & 0xFF), g = int(p >> 8 & 0xFF), b = int(p & 0xFF);
        if (a == 0) {
            r = g = b = 0;
        } else if (a < 255) {
            r = std::min(255, (r * 255 + a / 2) / a);
            g = std::min(255, (g * 255 + a / 2) / a);
            b = std::min(255, (b * 255 + a / 2) / a);
        }
        out.push_back(uint8_t(r));
        out.push_back(uint8_t(g));
        out.push_back(uint8_t(b));
        out.push_back(uint8_t(a));
    }
    return true;
}

bool CursorRelay::writeSheet(const std::wstring& pngPath) {
    const LPCWSTR ids[] = {IDC_ARROW, IDC_IBEAM, IDC_HAND, IDC_SIZENWSE, IDC_SIZEWE, IDC_SIZEALL,
                           IDC_WAIT,  IDC_CROSS, IDC_NO,   IDC_HELP,     IDC_APPSTARTING};
    const double scales[] = {1.0, 1024.0 / 1680.0};
    const uint32_t backgrounds[] = {0xFF808080, 0xFFFFFFFF, 0xFF000000};
    const int cell = 72;
    const int n = int(ARRAYSIZE(ids));
    const int W = cell * n, H = cell * int(ARRAYSIZE(scales) * ARRAYSIZE(backgrounds));
    std::vector<uint32_t> sheet(size_t(W) * H);
    for (int row = 0; row < int(ARRAYSIZE(scales) * ARRAYSIZE(backgrounds)); row++)
        for (int y = row * cell; y < (row + 1) * cell; y++)
            for (int x = 0; x < W; x++) sheet[size_t(y) * W + x] = backgrounds[row % 3];
    for (int i = 0; i < n; i++) {
        HCURSOR c = LoadCursorW(nullptr, ids[i]);
        for (int si = 0; si < int(ARRAYSIZE(scales)); si++) {
            std::vector<uint8_t> p;
            if (!imagePayload(c, scales[si], p)) continue;
            int w = p[0] << 8 | p[1], h = p[2] << 8 | p[3], hx = p[4] << 8 | p[5], hy = p[6] << 8 | p[7];
            for (int b = 0; b < 3; b++) {
                int row = si * 3 + b;
                int ox = i * cell + 8, oy = row * cell + 8;
                for (int y = 0; y < h; y++)
                    for (int x = 0; x < w; x++) {
                        const uint8_t* s = &p[8 + (size_t(y) * w + x) * 4];
                        uint32_t& d = sheet[size_t(oy + y) * W + ox + x];
                        int a = s[3];
                        int dr = d >> 16 & 0xFF, dg = d >> 8 & 0xFF, db = d & 0xFF;
                        dr = (s[0] * a + dr * (255 - a) + 127) / 255;
                        dg = (s[1] * a + dg * (255 - a) + 127) / 255;
                        db = (s[2] * a + db * (255 - a) + 127) / 255;
                        d = 0xFF000000u | uint32_t(dr) << 16 | uint32_t(dg) << 8 | uint32_t(db);
                    }
                sheet[size_t(oy + hy) * W + ox + hx] = 0xFFFF0000u;  // hotspot, in red
            }
        }
    }
    ComPtr<IWICImagingFactory> wic;
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapEncoder> enc;
    ComPtr<IWICBitmapFrameEncode> fr;
    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));
    if (SUCCEEDED(hr)) hr = wic->CreateStream(&stream);
    if (SUCCEEDED(hr)) hr = stream->InitializeFromFilename(pngPath.c_str(), GENERIC_WRITE);
    if (SUCCEEDED(hr)) hr = wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc);
    if (SUCCEEDED(hr)) hr = enc->Initialize(stream.Get(), WICBitmapEncoderNoCache);
    if (SUCCEEDED(hr)) hr = enc->CreateNewFrame(&fr, nullptr);
    if (SUCCEEDED(hr)) hr = fr->Initialize(nullptr);
    if (SUCCEEDED(hr)) hr = fr->SetSize(UINT(W), UINT(H));
    WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;  // PNG has no 32bppBGR; it would silently pick 24bpp
    if (SUCCEEDED(hr)) hr = fr->SetPixelFormat(&fmt);
    if (SUCCEEDED(hr) && fmt != GUID_WICPixelFormat32bppBGRA) hr = E_FAIL;
    if (SUCCEEDED(hr))
        hr = fr->WritePixels(UINT(H), UINT(W) * 4, UINT(sheet.size() * 4), reinterpret_cast<BYTE*>(sheet.data()));
    if (SUCCEEDED(hr)) hr = fr->Commit();
    if (SUCCEEDED(hr)) hr = enc->Commit();
    return SUCCEEDED(hr);
}

// ------------------------------------------------------------------- loop

namespace {
struct Pos {
    int x = 0, y = 0;
    uint8_t visible = 0;
    bool operator==(const Pos& o) const { return x == o.x && y == o.y && visible == o.visible; }
    bool operator!=(const Pos& o) const { return !(*this == o); }
};
}  // namespace

void CursorRelay::loop() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);  // WIC, for scaling images
    LARGE_INTEGER qf, now;
    QueryPerformanceFrequency(&qf);
    auto seconds = [&] {
        QueryPerformanceCounter(&now);
        return double(now.QuadPart) / double(qf.QuadPart);
    };

    bool havePos = false;
    Pos lastPos;
    HCURSOR lastCursor = nullptr;
    double lastScale = 0;
    std::vector<uint8_t> lastImage, img;
    int sentM = 0, sentI = 0, imagesLogged = 0;
    double statsT0 = seconds();
    const double period = 1.0 / kPositionHz;
    double next = seconds();

    while (!stopping_) {
        // Pointer in canvas coordinates plus the visible flag. Off this
        // display (or hidden) it reads as hidden at (0,0), so the hidden
        // state compares equal however the pointer wanders elsewhere.
        CURSORINFO ci{sizeof ci};
        Pos pos;
        double scale = 1;
        RECT d = displayRect_();
        int dw = d.right - d.left, dh = d.bottom - d.top;
        bool onDisplay = dw > 0 && dh > 0 && GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING) && ci.hCursor &&
                         PtInRect(&d, ci.ptScreenPos);
        if (onDisplay) {
            RECT fit = fitRect(dw, dh);
            int fw = fit.right - fit.left, fh = fit.bottom - fit.top;
            scale = double(fw) / dw;
            pos.x = std::clamp(int(fit.left + std::floor(double(ci.ptScreenPos.x - d.left) * fw / dw)), 0, kCanvasW - 1);
            pos.y = std::clamp(int(fit.top + std::floor(double(ci.ptScreenPos.y - d.top) * fh / dh)), 0, kCanvasH - 1);
            pos.visible = 1;
        }

        // Image first, so a shape change lands before the move that carries
        // the pointer onto whatever changed it. Only while the pointer is on
        // our display: elsewhere the receiver isn't drawing it, and the
        // shape churns for nothing. Checking is free here (the handle
        // changes with the shape), so it runs every tick rather than at the
        // Mac's 10 Hz.
        if (onDisplay && (ci.hCursor != lastCursor || scale != lastScale)) {
            if (imagePayload(ci.hCursor, scale, img) && img != lastImage) {
                if (!send_('I', img)) break;
                lastImage = img;
                sentI++;
                // Which shapes, for when images churn (17–29 per 10 s for a
                // plain arrow on one real PC). Capped so a busy session
                // can't fill the log.
                if (++imagesLogged <= 20)
                    logMsg("cursor: image %dx%d hotspot (%d,%d), handle %p%s", img[0] << 8 | img[1],
                           img[2] << 8 | img[3], img[4] << 8 | img[5], img[6] << 8 | img[7],
                           static_cast<void*>(ci.hCursor), imagesLogged == 20 ? " (no more of these this session)" : "");
            }
            lastCursor = ci.hCursor;
            lastScale = scale;
        }

        if (!havePos || pos != lastPos) {
            std::vector<uint8_t> p{uint8_t(pos.x >> 8), uint8_t(pos.x), uint8_t(pos.y >> 8), uint8_t(pos.y),
                                   pos.visible};
            if (!send_('M', p)) break;
            lastPos = pos;
            havePos = true;
            sentM++;
        } else if (!retry_()) {
            break;
        }

        double dt = seconds() - statsT0;
        if (dt >= 10) {
            auto [worst, slow] = waitStats_();
            if (sentM > 0 || sentI > 0)
                logMsg("cursor: %.1f M/s, %d images in %.0fs; M waited worst %.0f ms, %d over 50 ms", sentM / dt,
                       sentI, dt, worst, slow);
            sentM = sentI = 0;
            statsT0 = seconds();
        }

        // Fixed-rate schedule; if we fell behind (a send waited on a frame),
        // resync instead of bursting to catch up.
        next += period;
        double wait = next - seconds();
        if (wait > 0)
            Sleep(DWORD(wait * 1000));
        else
            next = seconds();
    }
    CoUninitialize();
}
