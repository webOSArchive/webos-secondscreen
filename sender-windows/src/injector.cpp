#include "injector.h"

#include "canvas.h"
#include "log.h"

#include <algorithm>
#include <cmath>

// A second tap this close (display pixels) to the first, within the system
// double-click time, lands exactly on the first. Windows only pairs clicks
// within SM_CXDOUBLECLK (4 px by default), which a fingertip misses; the
// Mac sender allows 10 points for the same reason.
static constexpr int kDoubleTapSlop = 10;

Injector::Injector(std::function<RECT()> displayRect, bool dryRun)
    : displayRect_(std::move(displayRect)), dryRun_(dryRun) {}

POINT Injector::map(int x, int y) const {
    RECT d = displayRect_();
    int dw = d.right - d.left, dh = d.bottom - d.top;
    RECT fit = fitRect(dw, dh);
    double fx = std::clamp((x - fit.left) / double(fit.right - fit.left), 0.0, 1.0);
    double fy = std::clamp((y - fit.top) / double(fit.bottom - fit.top), 0.0, 1.0);
    // clamp just inside the far edges so events stay on this display
    return POINT{d.left + std::min(LONG(fx * dw), LONG(dw - 1)), d.top + std::min(LONG(fy * dh), LONG(dh - 1))};
}

/// Absolute coordinates over the whole virtual desktop are 0..65535. The
/// rounding up makes Windows' own conversion back (floor(n·width/65536))
/// land on exactly the pixel we meant.
static INPUT absoluteMove(POINT p) {
    int vl = GetSystemMetrics(SM_XVIRTUALSCREEN), vt = GetSystemMetrics(SM_YVIRTUALSCREEN);
    int vw = std::max(1, GetSystemMetrics(SM_CXVIRTUALSCREEN)), vh = std::max(1, GetSystemMetrics(SM_CYVIRTUALSCREEN));
    INPUT in{};
    in.type = INPUT_MOUSE;
    in.mi.dx = LONG(std::min<long long>(65535, ((long long)(p.x - vl) * 65536 + vw - 1) / vw));
    in.mi.dy = LONG(std::min<long long>(65535, ((long long)(p.y - vt) * 65536 + vh - 1) / vh));
    in.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
    return in;
}

void Injector::move(POINT p) {
    if (dryRun_) {
        logMsg("inject move (%ld,%ld)%s", p.x, p.y, buttonDown_ ? " dragging" : "");
        return;
    }
    INPUT in = absoluteMove(p);
    SendInput(1, &in, sizeof in);
}

void Injector::button(POINT p, bool down) {
    if (dryRun_) {
        logMsg("inject %s at (%ld,%ld)", down ? "down" : "up", p.x, p.y);
        return;
    }
    // Move and press in one SendInput call so nothing can slip in between.
    INPUT in[2] = {absoluteMove(p), {}};
    in[1].type = INPUT_MOUSE;
    in[1].mi.dwFlags = down ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP;
    if (SendInput(2, in, sizeof in[0]) != 2) logMsg("inject: SendInput failed (%lu)", GetLastError());
}

void Injector::touch(int finger, int action, int x, int y) {
    if (finger != 0) return;  // finger 0 drives the mouse; gestures are Phase 2
    RECT d = displayRect_();
    if (d.right <= d.left || d.bottom <= d.top) return;  // display vanished
    POINT p = map(x, y);
    switch (action) {
    case 1:  // move: position only
        if (anchored_ && std::abs(p.x - lastDownPos_.x) <= kDoubleTapSlop &&
            std::abs(p.y - lastDownPos_.y) <= kDoubleTapSlop)
            p = lastDownPos_;  // jitter inside a double tap, not a drag
        else
            anchored_ = false;
        move(p);
        break;
    case 0: {  // down
        ULONGLONG now = GetTickCount64();
        anchored_ = now - lastDownMs_ <= GetDoubleClickTime() &&
                    std::abs(p.x - lastDownPos_.x) <= kDoubleTapSlop &&
                    std::abs(p.y - lastDownPos_.y) <= kDoubleTapSlop;
        if (anchored_) p = lastDownPos_;
        lastDownMs_ = now;
        lastDownPos_ = p;
        buttonDown_ = true;
        button(p, true);
        break;
    }
    case 2:  // up
        if (anchored_ && std::abs(p.x - lastDownPos_.x) <= kDoubleTapSlop &&
            std::abs(p.y - lastDownPos_.y) <= kDoubleTapSlop)
            p = lastDownPos_;
        anchored_ = false;
        buttonDown_ = false;
        button(p, false);
        break;
    default:
        break;
    }
}

/// SDL 1.2 keysym → virtual key for non-printables.
static WORD specialKey(int sym) {
    switch (sym) {
    case 8: return VK_BACK;
    case 9: return VK_TAB;
    case 13: return VK_RETURN;
    case 27: return VK_ESCAPE;
    case 127: return VK_DELETE;
    case 273: return VK_UP;
    case 274: return VK_DOWN;
    case 275: return VK_RIGHT;
    case 276: return VK_LEFT;
    case 278: return VK_HOME;
    case 279: return VK_END;
    case 280: return VK_PRIOR;
    case 281: return VK_NEXT;
    default: return 0;
    }
}

void Injector::key(int sym, bool down) {
    if (dryRun_) {
        logMsg("inject key sym=%d %s", sym, down ? "down" : "up");
        return;
    }
    INPUT in{};
    in.type = INPUT_KEYBOARD;
    if (WORD vk = specialKey(sym)) {
        in.ki.wVk = vk;
        in.ki.dwFlags = down ? 0 : KEYEVENTF_KEYUP;
        // navigation keys live on the extended (non-numpad) block
        if ((vk >= VK_PRIOR && vk <= VK_DOWN) || vk == VK_DELETE) in.ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
    } else if (sym >= 32 && sym < 127) {
        // printable ASCII: type it as a character, no layout mapping needed
        in.ki.wScan = WORD(sym);
        in.ki.dwFlags = KEYEVENTF_UNICODE | (down ? 0 : KEYEVENTF_KEYUP);
    } else {
        return;
    }
    SendInput(1, &in, sizeof in);
}
