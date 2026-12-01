#pragma once
/* Desktop Duplication capture of one monitor, delivered latest-frame-wins
 * through a 1-slot mailbox (receiver/PROTOCOL.md). */
#include <windows.h>

#include <atomic>
#include <condition_variable>
#include <functional>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

struct DisplayInfo {
    std::wstring gdiName;      // \\.\DISPLAYn — changes when a driver reloads; never persist it
    std::wstring monitorName;  // EDID friendly name ("" if unknown)
    std::wstring adapterName;  // DXGI adapter description
    RECT desktop{};            // position in the virtual desktop, physical pixels
    bool primary = false;
};

/// Every monitor attached to the desktop, primary first, then left to right.
std::vector<DisplayInfo> listDisplays();

/// One captured image at the display's native size, BGRX, tightly packed.
struct Frame {
    std::shared_ptr<const std::vector<uint8_t>> pixels;
    int w = 0, h = 0;
    RECT desktop{};  // where the display was when this was captured
};

enum class Take { Frame, Timeout, Closed };

/// 1-slot mailbox: capture overwrites, the session drains. Stale frames
/// are dropped here rather than queueing into TCP backpressure.
class FrameMailbox {
public:
    void put(Frame f);
    void close();
    /// Makes a waiting (or the next) take() return Timeout now, so the
    /// session notices its client is gone without waiting out the 3 s.
    void wake();
    Take take(int timeoutMs, Frame& out);

private:
    std::mutex m_;
    std::condition_variable cv_;
    std::optional<Frame> slot_;
    bool closed_ = false;
    bool woken_ = false;
};

class CaptureEngine {
public:
    /// resolve() names the display to capture (its \\.\DISPLAYn). It is asked
    /// again whenever that display disappears, so a monitor that comes back
    /// under a new name (a VDD reload) is picked up inside the session.
    CaptureEngine(int fps, std::function<std::wstring()> resolve, bool cursorInFrames);
    ~CaptureEngine();

    /// Opens the duplication synchronously (so a failure is reported to the
    /// accept loop's backoff), then captures on a thread of its own.
    bool start(std::string& err);
    void stop();

    FrameMailbox mailbox;

    /// The display's current place on the virtual desktop.
    RECT desktopRect() const;

    /// Whether frames carry the pointer (the encoder draws it in). Turned
    /// off once the receiver draws its own (protocol v3 `F`). Turning it
    /// off re-sends the last image: on a static screen nothing else would
    /// replace the frame with the baked pointer still in it.
    void setCursorInFrames(bool on);
    bool cursorInFrames() const { return cursorInFrames_; }

private:
    struct Dup;  // D3D/DXGI objects, capture thread only (plus start())
    bool open(std::string& err, bool& displayGone);
    void loop();
    bool cursorMoved();

    const int intervalMs_;
    std::function<std::wstring()> resolve_;
    std::wstring gdiName_;  // start() and then the capture thread only
    std::atomic<bool> cursorInFrames_;
    std::mutex lastLock_;
    Frame last_;  // the newest image, for re-sending
    std::unique_ptr<Dup> dup_;
    std::thread thread_;
    std::atomic<bool> stopping_{false};
    mutable std::mutex rectLock_;
    RECT desktop_{};
    // last cursor state seen, for re-sending a frame when only the pointer moved
    POINT lastCursorPos_{-1, -1};
    HCURSOR lastCursor_ = nullptr;
    bool lastCursorShown_ = false;
    bool lastCursorInside_ = false;
};
