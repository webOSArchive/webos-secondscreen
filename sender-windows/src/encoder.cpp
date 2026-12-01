#include "encoder.h"

#include "canvas.h"
#include "log.h"

#include <objidl.h>

#include <cstring>

using Microsoft::WRL::ComPtr;

JpegEncoder::~JpegEncoder() {
    if (dc_) {
        if (oldBmp_) SelectObject(dc_, oldBmp_);
        DeleteDC(dc_);
    }
    if (dib_) DeleteObject(dib_);
}

bool JpegEncoder::init(double quality) {
    quality_ = float(quality);
    canvas_.assign(size_t(kCanvasW) * kCanvasH * 4, 0);
    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic_));
    if (FAILED(hr)) {
        logMsg("encoder: WIC factory %s", hresultText(hr).c_str());
        return false;
    }
    return true;
}

bool JpegEncoder::ensureDib(int w, int h) {
    if (dib_ && dibW_ == w && dibH_ == h) return true;
    if (!dc_) dc_ = CreateCompatibleDC(nullptr);
    if (!dc_) return false;
    if (dib_) {
        SelectObject(dc_, oldBmp_);
        DeleteObject(dib_);
        dib_ = nullptr;
    }
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;  // top-down, same row order as the capture
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    dib_ = CreateDIBSection(dc_, &bi, DIB_RGB_COLORS, &dibBits_, nullptr, 0);
    if (!dib_) return false;
    oldBmp_ = SelectObject(dc_, dib_);
    dibW_ = w;
    dibH_ = h;
    return true;
}

/// DrawIconEx renders every pointer kind correctly (colour, alpha,
/// monochrome and the XOR-inverting text beam), which compositing the
/// Desktop Duplication pointer shape by hand would have to reimplement.
void JpegEncoder::drawCursor(const Frame& f) {
    CURSORINFO ci{sizeof ci};
    if (!GetCursorInfo(&ci) || !(ci.flags & CURSOR_SHOWING) || !ci.hCursor) return;
    auto it = hotspots_.find(ci.hCursor);
    if (it == hotspots_.end()) {
        ICONINFO ii{};
        POINT hs{0, 0};
        if (GetIconInfo(ci.hCursor, &ii)) {
            hs = POINT{LONG(ii.xHotspot), LONG(ii.yHotspot)};
            if (ii.hbmMask) DeleteObject(ii.hbmMask);
            if (ii.hbmColor) DeleteObject(ii.hbmColor);
        }
        if (hotspots_.size() > 64) hotspots_.clear();
        it = hotspots_.emplace(ci.hCursor, hs).first;
    }
    int x = ci.ptScreenPos.x - f.desktop.left - it->second.x;
    int y = ci.ptScreenPos.y - f.desktop.top - it->second.y;
    DrawIconEx(dc_, x, y, ci.hCursor, 0, 0, 0, nullptr, DI_NORMAL);
    GdiFlush();
}

bool JpegEncoder::encode(const Frame& f, bool bakeCursor, std::vector<uint8_t>& out) {
    if (!f.pixels || f.w <= 0 || f.h <= 0) return false;
    const uint8_t* src = f.pixels->data();
    if (bakeCursor && ensureDib(f.w, f.h)) {
        memcpy(dibBits_, src, size_t(f.w) * f.h * 4);
        drawCursor(f);
        src = static_cast<const uint8_t*>(dibBits_);
    }

    HRESULT hr;
    ComPtr<IWICBitmap> frameBmp;
    hr = wic_->CreateBitmapFromMemory(UINT(f.w), UINT(f.h), GUID_WICPixelFormat32bppBGR, UINT(f.w) * 4,
                                      UINT(size_t(f.w) * f.h * 4), const_cast<BYTE*>(src), &frameBmp);
    if (FAILED(hr)) return false;

    ComPtr<IWICBitmapSource> image;
    if (f.w == kCanvasW && f.h == kCanvasH) {
        image = frameBmp;  // the virtual display's case: 1:1, nothing to scale
    } else {
        RECT fit = fitRect(f.w, f.h);
        int ow = fit.right - fit.left, oh = fit.bottom - fit.top;
        ComPtr<IWICBitmapScaler> scaler;
        hr = wic_->CreateBitmapScaler(&scaler);
        if (SUCCEEDED(hr)) hr = scaler->Initialize(frameBmp.Get(), UINT(ow), UINT(oh), WICBitmapInterpolationModeFant);
        if (FAILED(hr)) return false;
        std::fill(canvas_.begin(), canvas_.end(), uint8_t(0));
        const size_t stride = size_t(kCanvasW) * 4;
        const size_t off = size_t(fit.top) * stride + size_t(fit.left) * 4;
        WICRect all{0, 0, ow, oh};
        hr = scaler->CopyPixels(&all, UINT(stride), UINT(canvas_.size() - off), canvas_.data() + off);
        if (FAILED(hr)) return false;
        ComPtr<IWICBitmap> canvasBmp;
        hr = wic_->CreateBitmapFromMemory(kCanvasW, kCanvasH, GUID_WICPixelFormat32bppBGR, UINT(stride),
                                          UINT(canvas_.size()), canvas_.data(), &canvasBmp);
        if (FAILED(hr)) return false;
        image = canvasBmp;
    }

    // The JPEG encoder takes 24bpp BGR; convert explicitly rather than
    // relying on WriteSource to do it.
    ComPtr<IWICFormatConverter> conv;
    hr = wic_->CreateFormatConverter(&conv);
    if (SUCCEEDED(hr))
        hr = conv->Initialize(image.Get(), GUID_WICPixelFormat24bppBGR, WICBitmapDitherTypeNone, nullptr, 0,
                              WICBitmapPaletteTypeCustom);
    if (FAILED(hr)) return false;

    ComPtr<IStream> stream;
    hr = CreateStreamOnHGlobal(nullptr, TRUE, &stream);
    ComPtr<IWICBitmapEncoder> enc;
    if (SUCCEEDED(hr)) hr = wic_->CreateEncoder(GUID_ContainerFormatJpeg, nullptr, &enc);
    if (SUCCEEDED(hr)) hr = enc->Initialize(stream.Get(), WICBitmapEncoderNoCache);
    ComPtr<IWICBitmapFrameEncode> frame;
    ComPtr<IPropertyBag2> props;
    if (SUCCEEDED(hr)) hr = enc->CreateNewFrame(&frame, &props);
    if (SUCCEEDED(hr)) {
        PROPBAG2 opt{};
        opt.pstrName = const_cast<LPOLESTR>(L"ImageQuality");
        VARIANT v;
        VariantInit(&v);
        v.vt = VT_R4;
        v.fltVal = quality_;
        hr = props->Write(1, &opt, &v);
    }
    if (SUCCEEDED(hr)) hr = frame->Initialize(props.Get());
    if (SUCCEEDED(hr)) hr = frame->SetSize(kCanvasW, kCanvasH);
    WICPixelFormatGUID fmt = GUID_WICPixelFormat24bppBGR;
    if (SUCCEEDED(hr)) hr = frame->SetPixelFormat(&fmt);
    if (SUCCEEDED(hr)) hr = frame->WriteSource(conv.Get(), nullptr);
    if (SUCCEEDED(hr)) hr = frame->Commit();
    if (SUCCEEDED(hr)) hr = enc->Commit();
    if (FAILED(hr)) {
        logMsg("encoder: JPEG encode %s", hresultText(hr).c_str());
        return false;
    }

    HGLOBAL hg = nullptr;
    if (FAILED(GetHGlobalFromStream(stream.Get(), &hg))) return false;
    STATSTG st{};
    stream->Stat(&st, STATFLAG_NONAME);
    const size_t n = size_t(st.cbSize.QuadPart);
    const void* p = GlobalLock(hg);
    if (!p) return false;
    out.assign(static_cast<const uint8_t*>(p), static_cast<const uint8_t*>(p) + n);
    GlobalUnlock(hg);
    return true;
}
