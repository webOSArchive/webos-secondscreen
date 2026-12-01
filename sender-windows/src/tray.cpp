#include "tray.h"

#include "resource.h"

#include <windows.h>
#include <shellapi.h>
#include <windowsx.h>

#include <mutex>

static constexpr UINT kTrayMsg = WM_APP + 1;    // icon callbacks
static constexpr UINT kStatusMsg = WM_APP + 2;  // setStatus() changed the text
static constexpr UINT kUpdateMsg = WM_APP + 3;  // setUpdateAvailable() was called
static constexpr UINT kNoticeMsg = WM_APP + 4;  // showNotice() was called
static constexpr UINT kIconId = 1;
enum : UINT { kCmdOpenLog = 100, kCmdQuit = 101, kCmdUpdate = 102 };

static std::mutex g_lock;
static std::wstring g_status = L"Starting…";
static HWND g_hwnd = nullptr;
static std::wstring g_logPath;
static UINT g_taskbarCreated = 0;
static std::wstring g_updateTag, g_updateUrl;  // under g_lock
static bool g_updateBalloonShown = false;      // UI thread only
static std::wstring g_noticeTitle, g_noticeText, g_noticeUrl;  // pending notice, under g_lock
static std::wstring g_balloonUrl;              // what clicking the last balloon opens; UI thread only

static std::wstring fromUtf8(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
    std::wstring w(size_t(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), w.data(), n);
    return w;
}

void setStatus(const std::string& utf8) {
    std::lock_guard<std::mutex> l(g_lock);
    g_status = fromUtf8(utf8);
    if (g_hwnd) PostMessageW(g_hwnd, kStatusMsg, 0, 0);
}

void setUpdateAvailable(const std::string& tag, const std::string& pageUrl) {
    std::lock_guard<std::mutex> l(g_lock);
    g_updateTag = fromUtf8(tag);
    g_updateUrl = fromUtf8(pageUrl);
    if (g_hwnd) PostMessageW(g_hwnd, kUpdateMsg, 0, 0);
}

void showNotice(const std::string& title, const std::string& text, const std::string& clickUrl) {
    std::lock_guard<std::mutex> l(g_lock);
    g_noticeTitle = fromUtf8(title);
    g_noticeText = fromUtf8(text);
    g_noticeUrl = fromUtf8(clickUrl);
    if (g_hwnd) PostMessageW(g_hwnd, kNoticeMsg, 0, 0);
}

static void openUrl(const std::wstring& url) {
    if (!url.empty()) ShellExecuteW(nullptr, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

static void openUpdatePage() {
    std::wstring url;
    {
        std::lock_guard<std::mutex> l(g_lock);
        url = g_updateUrl;
    }
    openUrl(url);
}

/// A Windows notification from the icon. Clicking it opens clickUrl.
static void showBalloon(HWND hwnd, const std::wstring& title, const std::wstring& text, const std::wstring& clickUrl) {
    NOTIFYICONDATAW nid{sizeof nid};
    nid.hWnd = hwnd;
    nid.uID = kIconId;
    nid.uFlags = NIF_INFO;
    nid.dwInfoFlags = NIIF_INFO;
    wcsncpy_s(nid.szInfoTitle, title.c_str(), _TRUNCATE);
    wcsncpy_s(nid.szInfo, text.c_str(), _TRUNCATE);
    g_balloonUrl = clickUrl;
    Shell_NotifyIconW(NIM_MODIFY, &nid);
}

static void showUpdateBalloon(HWND hwnd) {
    std::wstring tag, url;
    {
        std::lock_guard<std::mutex> l(g_lock);
        tag = g_updateTag;
        url = g_updateUrl;
    }
    if (tag.empty() || g_updateBalloonShown) return;
    g_updateBalloonShown = true;
    showBalloon(hwnd, L"Update available",
                L"webOS Second Screen " + tag + L" is out. Click to open the download page.", url);
}

static void showPendingNotice(HWND hwnd) {
    std::wstring title, text, url;
    {
        std::lock_guard<std::mutex> l(g_lock);
        title.swap(g_noticeTitle);
        text.swap(g_noticeText);
        url.swap(g_noticeUrl);
    }
    if (!title.empty()) showBalloon(hwnd, title, text, url);
}

static std::wstring status() {
    std::lock_guard<std::mutex> l(g_lock);
    return g_status;
}

static void updateIcon(HWND hwnd, DWORD op) {
    NOTIFYICONDATAW nid{sizeof nid};
    nid.hWnd = hwnd;
    nid.uID = kIconId;
    nid.uFlags = NIF_TIP | NIF_SHOWTIP;
    std::wstring tip = L"webOS Second Screen\n" + status();
    wcsncpy_s(nid.szTip, tip.c_str(), _TRUNCATE);
    if (op == NIM_ADD) {
        nid.uFlags |= NIF_ICON | NIF_MESSAGE;
        nid.uCallbackMessage = kTrayMsg;
        UINT dpi = GetDpiForWindow(hwnd);
        int px = GetSystemMetricsForDpi(SM_CXSMICON, dpi ? dpi : 96);
        nid.hIcon = static_cast<HICON>(
            LoadImageW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDI_APP), IMAGE_ICON, px, px, LR_DEFAULTCOLOR));
    }
    Shell_NotifyIconW(op, &nid);
    if (op == NIM_ADD) {
        nid.uVersion = NOTIFYICON_VERSION_4;
        Shell_NotifyIconW(NIM_SETVERSION, &nid);
        if (nid.hIcon) DestroyIcon(nid.hIcon);
    }
}

static void showMenu(HWND hwnd, int x, int y) {
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING | MF_GRAYED, 0, status().c_str());
    std::wstring tag;
    {
        std::lock_guard<std::mutex> l(g_lock);
        tag = g_updateTag;
    }
    if (!tag.empty()) AppendMenuW(m, MF_STRING, kCmdUpdate, (L"Update available: " + tag + L"…").c_str());
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, kCmdOpenLog, L"Open log");
    AppendMenuW(m, MF_STRING, kCmdQuit, L"Quit webOS Second Screen");
    SetForegroundWindow(hwnd);  // or the menu won't close when clicking elsewhere
    UINT cmd = TrackPopupMenuEx(m, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON, x, y, hwnd, nullptr);
    DestroyMenu(m);
    if (cmd == kCmdUpdate) {
        openUpdatePage();
    } else if (cmd == kCmdOpenLog) {
        ShellExecuteW(nullptr, L"open", g_logPath.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    } else if (cmd == kCmdQuit) {
        updateIcon(hwnd, NIM_DELETE);
        PostQuitMessage(0);
    }
}

static LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == kTrayMsg) {
        // NOTIFYICON_VERSION_4: the event is in LOWORD(lp), the anchor point in wp.
        UINT ev = LOWORD(lp);
        if (ev == WM_CONTEXTMENU || ev == NIN_SELECT || ev == NIN_KEYSELECT)
            showMenu(hwnd, GET_X_LPARAM(wp), GET_Y_LPARAM(wp));
        else if (ev == NIN_BALLOONUSERCLICK)
            openUrl(g_balloonUrl);
        return 0;
    }
    if (msg == kUpdateMsg) {
        showUpdateBalloon(hwnd);
        return 0;
    }
    if (msg == kNoticeMsg) {
        showPendingNotice(hwnd);
        return 0;
    }
    if (msg == kStatusMsg) {
        updateIcon(hwnd, NIM_MODIFY);
        return 0;
    }
    if (msg == g_taskbarCreated && msg != 0) {  // Explorer restarted: the icon is gone
        updateIcon(hwnd, NIM_ADD);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

void runTray(const std::wstring& logPath) {
    g_logPath = logPath;
    g_taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    WNDCLASSEXW wc{sizeof wc};
    wc.lpfnWndProc = wndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"webOSSecondScreenTray";
    RegisterClassExW(&wc);
    // A real (hidden) top-level window, not a message-only one: only
    // top-level windows hear the TaskbarCreated broadcast.
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"webOS Second Screen", WS_OVERLAPPED, 0, 0, 0, 0, nullptr,
                                nullptr, wc.hInstance, nullptr);
    bool pendingUpdate, pendingNotice;
    {
        std::lock_guard<std::mutex> l(g_lock);
        g_hwnd = hwnd;
        pendingUpdate = !g_updateTag.empty();
        pendingNotice = !g_noticeTitle.empty();
    }
    updateIcon(hwnd, NIM_ADD);
    // Raised before the icon existed (at startup): show them now.
    if (pendingNotice) PostMessageW(hwnd, kNoticeMsg, 0, 0);
    if (pendingUpdate) PostMessageW(hwnd, kUpdateMsg, 0, 0);
    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0) > 0) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    std::lock_guard<std::mutex> l(g_lock);
    g_hwnd = nullptr;
}
