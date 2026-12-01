#include "capture.h"

#include "log.h"

#include <d3d11.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstring>

using Microsoft::WRL::ComPtr;

// ---------------------------------------------------------------- displays

/// The EDID name of the monitor behind a GDI source name, via the
/// DisplayConfig API (DXGI doesn't know it). This is what identifies the
/// Virtual Display Driver's monitor: its \\.\DISPLAYn changes on every
/// driver reload (DISPLAY9 → DISPLAY10 on 2026-12-01).
static std::wstring monitorNameFor(const std::wstring& gdi) {
    UINT32 np = 0, nm = 0;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &np, &nm) != ERROR_SUCCESS) return {};
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(np);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(nm);
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &np, paths.data(), &nm, modes.data(), nullptr) != ERROR_SUCCESS)
        return {};
    for (UINT32 i = 0; i < np; i++) {
        const auto& p = paths[i];
        DISPLAYCONFIG_SOURCE_DEVICE_NAME src{};
        src.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        src.header.size = sizeof src;
        src.header.adapterId = p.sourceInfo.adapterId;
        src.header.id = p.sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&src.header) != ERROR_SUCCESS || gdi != src.viewGdiDeviceName) continue;
        DISPLAYCONFIG_TARGET_DEVICE_NAME tgt{};
        tgt.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
        tgt.header.size = sizeof tgt;
        tgt.header.adapterId = p.targetInfo.adapterId;
        tgt.header.id = p.targetInfo.id;
        if (DisplayConfigGetDeviceInfo(&tgt.header) == ERROR_SUCCESS) return tgt.monitorFriendlyDeviceName;
    }
    return {};
}

std::vector<DisplayInfo> listDisplays() {
    std::vector<DisplayInfo> out;
    ComPtr<IDXGIFactory1> f;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&f)))) return out;
    ComPtr<IDXGIAdapter1> a;
    for (UINT ai = 0; f->EnumAdapters1(ai, &a) != DXGI_ERROR_NOT_FOUND; ai++) {
        DXGI_ADAPTER_DESC1 ad{};
        a->GetDesc1(&ad);
        ComPtr<IDXGIOutput> o;
        for (UINT oi = 0; a->EnumOutputs(oi, &o) != DXGI_ERROR_NOT_FOUND; oi++) {
            DXGI_OUTPUT_DESC od{};
            o->GetDesc(&od);
            if (!od.AttachedToDesktop) continue;
            bool dup = std::any_of(out.begin(), out.end(),
                                   [&](const DisplayInfo& d) { return d.gdiName == od.DeviceName; });
            if (dup) continue;
            DisplayInfo d;
            d.gdiName = od.DeviceName;
            d.monitorName = monitorNameFor(d.gdiName);
            d.adapterName = ad.Description;
            d.desktop = od.DesktopCoordinates;
            d.primary = od.DesktopCoordinates.left == 0 && od.DesktopCoordinates.top == 0;
            out.push_back(d);
        }
    }
    std::stable_sort(out.begin(), out.end(), [](const DisplayInfo& x, const DisplayInfo& y) {
        if (x.primary != y.primary) return x.primary;
        if (x.desktop.left != y.desktop.left) return x.desktop.left < y.desktop.left;
        return x.desktop.top < y.desktop.top;
    });
    return out;
}

// ---------------------------------------------------------------- mailbox

void FrameMailbox::put(Frame f) {
    std::lock_guard<std::mutex> l(m_);
    slot_ = std::move(f);
    cv_.notify_one();
}

void FrameMailbox::close() {
    std::lock_guard<std::mutex> l(m_);
    closed_ = true;
    cv_.notify_one();
}

void FrameMailbox::wake() {
    std::lock_guard<std::mutex> l(m_);
    woken_ = true;
    cv_.notify_one();
}

Take FrameMailbox::take(int timeoutMs, Frame& out) {
    std::unique_lock<std::mutex> l(m_);
    if (!cv_.wait_for(l, std::chrono::milliseconds(timeoutMs),
                      [&] { return slot_.has_value() || closed_ || woken_; }))
        return Take::Timeout;
    if (closed_) return Take::Closed;
    if (woken_) {
        woken_ = false;
        return Take::Timeout;
    }
    out = std::move(*slot_);
    slot_.reset();
    return Take::Frame;
}

// ---------------------------------------------------------------- capture

struct CaptureEngine::Dup {
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    LUID adapter{};
    ComPtr<IDXGIOutputDuplication> dupl;
    ComPtr<ID3D11Texture2D> staging;
};

CaptureEngine::CaptureEngine(int fps, std::function<std::wstring()> resolve, bool cursorInFrames)
    : intervalMs_(std::max(1, 1000 / std::max(1, fps))),
      resolve_(std::move(resolve)),
      cursorInFrames_(cursorInFrames) {}

CaptureEngine::~CaptureEngine() { stop(); }

void CaptureEngine::setCursorInFrames(bool on) {
    cursorInFrames_ = on;
    Frame f;
    {
        std::lock_guard<std::mutex> l(lastLock_);
        f = last_;
    }
    if (f.pixels) mailbox.put(std::move(f));
    logMsg("capture: cursor %s", on ? "baked into frames" : "left to the receiver");
}

RECT CaptureEngine::desktopRect() const {
    std::lock_guard<std::mutex> l(rectLock_);
    return desktop_;
}

bool CaptureEngine::start(std::string& err) {
    dup_ = std::make_unique<Dup>();
    gdiName_ = resolve_();
    if (gdiName_.empty()) {
        err = "no display to capture";
        return false;
    }
    bool gone = false;
    if (!open(err, gone)) return false;
    thread_ = std::thread(&CaptureEngine::loop, this);
    return true;
}

void CaptureEngine::stop() {
    stopping_ = true;
    if (thread_.joinable()) thread_.join();
    mailbox.close();
}

bool CaptureEngine::open(std::string& err, bool& displayGone) {
    displayGone = false;
    dup_->dupl.Reset();

    // A fresh factory each time: an old one keeps describing the display
    // layout it was created under.
    ComPtr<IDXGIFactory1> f;
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&f));
    if (FAILED(hr)) {
        err = "CreateDXGIFactory1 " + hresultText(hr);
        return false;
    }
    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<IDXGIOutput> output;
    DXGI_OUTPUT_DESC od{};
    auto find = [&] {
        ComPtr<IDXGIAdapter1> a;
        for (UINT ai = 0; !output && f->EnumAdapters1(ai, &a) != DXGI_ERROR_NOT_FOUND; ai++) {
            ComPtr<IDXGIOutput> o;
            for (UINT oi = 0; a->EnumOutputs(oi, &o) != DXGI_ERROR_NOT_FOUND; oi++) {
                o->GetDesc(&od);
                if (od.AttachedToDesktop && gdiName_ == od.DeviceName) {
                    adapter = a;
                    output = o;
                    break;
                }
            }
        }
    };
    find();
    if (!output) {
        // Gone under this name: ask whether it is back under another.
        std::wstring now = resolve_();
        if (!now.empty() && now != gdiName_) {
            logMsg("capture: display %s is now %s", toUtf8(gdiName_).c_str(), toUtf8(now).c_str());
            gdiName_ = now;
            find();
        }
    }
    if (!output) {
        displayGone = true;
        err = "display " + toUtf8(gdiName_) + " is gone";
        return false;
    }

    DXGI_ADAPTER_DESC1 ad{};
    adapter->GetDesc1(&ad);
    if (!dup_->dev || memcmp(&ad.AdapterLuid, &dup_->adapter, sizeof(LUID)) != 0) {
        dup_->dev.Reset();
        dup_->ctx.Reset();
        dup_->staging.Reset();
        const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1,
                                            D3D_FEATURE_LEVEL_10_0, D3D_FEATURE_LEVEL_9_1};
        hr = D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, levels,
                               ARRAYSIZE(levels), D3D11_SDK_VERSION, &dup_->dev, nullptr, &dup_->ctx);
        if (FAILED(hr)) {
            err = "D3D11CreateDevice " + hresultText(hr);
            return false;
        }
        dup_->adapter = ad.AdapterLuid;
    }

    // DuplicateOutput1 converts to the format we ask for (an HDR or
    // high-bit-depth desktop otherwise arrives as FP16); it needs a
    // per-monitor-DPI-aware process, which main() makes us.
    ComPtr<IDXGIOutput5> o5;
    if (SUCCEEDED(output.As(&o5))) {
        const DXGI_FORMAT fmts[] = {DXGI_FORMAT_B8G8R8A8_UNORM};
        hr = o5->DuplicateOutput1(dup_->dev.Get(), 0, ARRAYSIZE(fmts), fmts, &dup_->dupl);
    }
    if (!dup_->dupl) {
        ComPtr<IDXGIOutput1> o1;
        hr = output.As(&o1);
        if (SUCCEEDED(hr)) hr = o1->DuplicateOutput(dup_->dev.Get(), &dup_->dupl);
    }
    if (FAILED(hr) || !dup_->dupl) {
        // E_ACCESSDENIED: the secure desktop (UAC prompt, lock screen) is up,
        // which no user-mode process may capture.
        err = "DuplicateOutput " + hresultText(hr) +
              (hr == E_ACCESSDENIED ? " (secure desktop: UAC prompt or lock screen?)" : "");
        return false;
    }

    DXGI_OUTDUPL_DESC dd{};
    dup_->dupl->GetDesc(&dd);
    if (dd.Rotation != DXGI_MODE_ROTATION_IDENTITY && dd.Rotation != DXGI_MODE_ROTATION_UNSPECIFIED)
        logMsg("capture: display is rotated (%d); frames will come out sideways", int(dd.Rotation));
    {
        std::lock_guard<std::mutex> l(rectLock_);
        desktop_ = od.DesktopCoordinates;
    }
    return true;
}

/// True when the pointer changed in a way a frame with the pointer baked
/// in would show: moved, changed shape, or appeared/disappeared, while on
/// (or just leaving) this display. Elsewhere it isn't in our frames.
bool CaptureEngine::cursorMoved() {
    CURSORINFO ci{sizeof ci};
    if (!GetCursorInfo(&ci)) return false;
    bool shown = (ci.flags & CURSOR_SHOWING) != 0;
    RECT r = desktopRect();
    InflateRect(&r, 64, 64);  // a pointer just off the edge can still overhang it
    bool inside = shown && PtInRect(&r, ci.ptScreenPos);
    bool changed = (inside || lastCursorInside_) &&
                   (shown != lastCursorShown_ || ci.hCursor != lastCursor_ ||
                    ci.ptScreenPos.x != lastCursorPos_.x || ci.ptScreenPos.y != lastCursorPos_.y);
    lastCursorShown_ = shown;
    lastCursor_ = ci.hCursor;
    lastCursorPos_ = ci.ptScreenPos;
    lastCursorInside_ = inside;
    return changed;
}

void CaptureEngine::loop() {
    bool reopenLogged = false;
    ULONGLONG goneSince = 0;
    while (!stopping_) {
        if (!dup_->dupl) {
            std::string err;
            bool gone = false;
            if (!open(err, gone)) {
                ULONGLONG now = GetTickCount64();
                if (gone) {
                    if (!goneSince) goneSince = now;
                    // 15 s: a VDD reload takes ~4 s to bring the monitor back.
                    if (now - goneSince > 15000) {
                        logMsg("capture: %s; giving up", err.c_str());
                        mailbox.close();
                        return;
                    }
                } else {
                    goneSince = 0;
                }
                if (!reopenLogged) logMsg("capture: cannot reopen (%s); retrying", err.c_str());
                reopenLogged = true;
                Sleep(250);
                continue;
            }
            if (reopenLogged) logMsg("capture: reopened");
            reopenLogged = false;
            goneSince = 0;
        }

        DXGI_OUTDUPL_FRAME_INFO fi{};
        ComPtr<IDXGIResource> res;
        HRESULT hr = dup_->dupl->AcquireNextFrame(intervalMs_, &fi, &res);
        bool put = false;
        if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
            // nothing new on screen
        } else if (FAILED(hr)) {
            // DXGI_ERROR_ACCESS_LOST: mode change, desktop switch, driver
            // reload. The duplication is dead; make a new one.
            logMsg("capture: AcquireNextFrame %s; reopening", hresultText(hr).c_str());
            dup_->dupl.Reset();
            continue;
        } else {
            // Only a present carries an image. A new duplication's first
            // acquire is pointer-only (LastPresentTime 0) and its texture
            // is blank — taking it sent the receiver a black frame. The
            // whole desktop follows ~50 ms later even on a static screen
            // (measured on VDD and VMware SVGA, 2026-12-01), and that is the
            // session's opening frame.
            bool newImage = fi.LastPresentTime.QuadPart != 0;
            bool ok = false;
            Frame fr;
            if (newImage) {
                ComPtr<ID3D11Texture2D> tex;
                ok = SUCCEEDED(res.As(&tex));
                D3D11_TEXTURE2D_DESC d{};
                if (ok) {
                    tex->GetDesc(&d);
                    ok = d.Format == DXGI_FORMAT_B8G8R8A8_UNORM || d.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
                    if (!ok) logMsg("capture: unexpected desktop format %d", int(d.Format));
                }
                if (ok) {
                    D3D11_TEXTURE2D_DESC sd{};
                    if (dup_->staging) dup_->staging->GetDesc(&sd);
                    if (!dup_->staging || sd.Width != d.Width || sd.Height != d.Height || sd.Format != d.Format) {
                        dup_->staging.Reset();
                        D3D11_TEXTURE2D_DESC nd = d;
                        nd.Usage = D3D11_USAGE_STAGING;
                        nd.BindFlags = 0;
                        nd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                        nd.MiscFlags = 0;
                        nd.MipLevels = 1;
                        nd.ArraySize = 1;
                        nd.SampleDesc = {1, 0};
                        ok = SUCCEEDED(dup_->dev->CreateTexture2D(&nd, nullptr, &dup_->staging));
                    }
                }
                if (ok) {
                    dup_->ctx->CopyResource(dup_->staging.Get(), tex.Get());
                    D3D11_MAPPED_SUBRESOURCE m{};
                    ok = SUCCEEDED(dup_->ctx->Map(dup_->staging.Get(), 0, D3D11_MAP_READ, 0, &m));
                    if (ok) {
                        auto buf = std::make_shared<std::vector<uint8_t>>(size_t(d.Width) * d.Height * 4);
                        const size_t row = size_t(d.Width) * 4;
                        for (UINT y = 0; y < d.Height; y++)
                            memcpy(buf->data() + y * row, static_cast<const uint8_t*>(m.pData) + size_t(y) * m.RowPitch,
                                   row);
                        dup_->ctx->Unmap(dup_->staging.Get(), 0);
                        fr.pixels = std::move(buf);
                        fr.w = int(d.Width);
                        fr.h = int(d.Height);
                        fr.desktop = desktopRect();
                    }
                }
            }
            dup_->dupl->ReleaseFrame();
            if (newImage && ok) {
                {
                    std::lock_guard<std::mutex> l(lastLock_);
                    last_ = fr;
                }
                mailbox.put(std::move(fr));
                cursorMoved();  // the frame is composed with the pointer as of now
                put = true;
            }
        }

        // Only the pointer changed: send the last image again so the
        // encoder bakes the pointer in at its new place.
        if (!put && cursorInFrames_ && cursorMoved()) {
            Frame f;
            {
                std::lock_guard<std::mutex> l(lastLock_);
                f = last_;
            }
            if (f.pixels) {
                mailbox.put(std::move(f));
                put = true;
            }
        }
        // Frame-rate cap. Desktop Duplication accumulates changes while
        // we sleep, so the next acquire still returns the latest image.
        if (put) Sleep(DWORD(intervalMs_));
    }
}
