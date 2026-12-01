#pragma once
/* Cursor overlay (protocol v3): instead of baking the pointer into the
 * video, tell a receiver that can draw it where it is (`M`) and what it
 * looks like (`I`). Pointer motion then costs 10 bytes instead of a whole
 * frame, so it keeps moving at ~60 Hz however slow the video is. Only
 * started for a receiver that asked with an `F` message — see the session. */
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

class CursorRelay {
public:
    using Send = std::function<bool(uint8_t type, const std::vector<uint8_t>& payload)>;

    CursorRelay(std::function<RECT()> displayRect, Send send, std::function<bool()> retry,
                std::function<std::pair<double, int>()> waitStats);
    ~CursorRelay();

    void start();
    /// Stops and joins the relay thread. Call after the session has made
    /// its sends abortable, so a send in progress can't hold this up.
    void stop();

    /// The `I` payload for a pointer image: u16be w, h, hot_x, hot_y, then
    /// straight-alpha RGBA rows, top row first, scaled by `scale` and
    /// capped at 64×64. Needs COM on the calling thread.
    static bool imagePayload(HCURSOR cursor, double scale, std::vector<uint8_t>& out);

    /// Developer check (--cursor-sheet): the standard pointers, run through
    /// imagePayload() at 1× and at mirror scale, composited over grey,
    /// white and black the way the receiver blends them, saved as a PNG.
    static bool writeSheet(const std::wstring& pngPath);

private:
    void loop();

    std::function<RECT()> displayRect_;
    Send send_;
    std::function<bool()> retry_;
    std::function<std::pair<double, int>()> waitStats_;
    std::atomic<bool> stopping_{false};
    std::thread thread_;
};
