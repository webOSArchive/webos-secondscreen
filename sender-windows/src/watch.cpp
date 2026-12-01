#include "watch.h"

#include <windows.h>

#include <thread>

static std::function<void()> g_onChange;
static constexpr UINT_PTR kSettleTimer = 1;
static constexpr UINT kSettleMs = 1000;

static LRESULT CALLBACK watchProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_DISPLAYCHANGE) {
        SetTimer(hwnd, kSettleTimer, kSettleMs, nullptr);  // (re)start the quiet period
        return 0;
    }
    if (msg == WM_TIMER && wp == kSettleTimer) {
        KillTimer(hwnd, kSettleTimer);
        if (g_onChange) g_onChange();
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

void startDisplayWatcher(std::function<void()> onChange) {
    g_onChange = std::move(onChange);
    std::thread([] {
        WNDCLASSEXW wc{sizeof wc};
        wc.lpfnWndProc = watchProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"webOSSecondScreenDisplayWatch";
        RegisterClassExW(&wc);
        // Top-level (hidden), not message-only: WM_DISPLAYCHANGE is broadcast
        // to top-level windows only. Its own thread, so it works with and
        // without the tray.
        CreateWindowExW(0, wc.lpszClassName, L"", WS_OVERLAPPED, 0, 0, 0, 0, nullptr, nullptr, wc.hInstance, nullptr);
        MSG m;
        while (GetMessageW(&m, nullptr, 0, 0) > 0) DispatchMessageW(&m);
    }).detach();
}
