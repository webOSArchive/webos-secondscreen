/* secondscreen-sender (Windows) — capture server for the HP TouchPad receiver.
 *
 * Desktop Duplication → letterboxed 1024×768 JPEG → framed 'J' messages over
 * TCP :5959 with latest-frame-wins; receiver 'T' touch messages → SendInput.
 * Protocol: ../receiver/PROTOCOL.md. Behaviour follows the Mac sender
 * (../sender/Sources/secondscreen-sender), whose comments record why. */
#include <winsock2.h>
#include <windows.h>
#include <objbase.h>
#include <shlobj.h>
#include <timeapi.h>

#include "canvas.h"
#include "capture.h"
#include "cursor.h"
#include "log.h"
#include "netinfo.h"
#include "server.h"
#include "vdd.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>

static void usage() {
    printf(
        "usage: secondscreen-sender [options]\n"
        "Streams a second screen (the Virtual Display Driver monitor, set to 1024x768) to a\n"
        "  --port N          listen port (default 5959)\n"
        "  --fps N           capture frame-rate cap (default 25)\n"
        "  --quality Q       JPEG quality 0.0-1.0 (default 0.6)\n"
        "  --mirror          mirror the primary display even if a second screen exists\n"
        "  --dry-run         log touch/key injection instead of performing it\n"
        "  --list-displays   list capturable displays and exit\n"
        "  --cursor-sheet F  (developer) render the standard pointers as the receiver would, to PNG F\n");
    exit(2);
}

static std::wstring logPath() {
    PWSTR base = nullptr;
    std::wstring dir;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &base))) {
        dir = std::wstring(base) + L"\\webOSSecondScreen";
        CoTaskMemFree(base);
    } else {
        dir = L".";
    }
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir + L"\\sender.log";
}

int wmain(int argc, wchar_t** argv) {
    // Physical pixels everywhere — capture rects, cursor positions and
    // SendInput must agree on a display scaled to 125 % or 150 %, and
    // DuplicateOutput1 requires it.
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    ServerOptions o;
    bool list = false;
    std::wstring sheet;
    for (int i = 1; i < argc; i++) {
        std::wstring a = argv[i];
        auto value = [&]() -> std::wstring {
            if (i + 1 >= argc) usage();
            return argv[++i];
        };
        if (a == L"--port") o.port = uint16_t(_wtoi(value().c_str()));
        else if (a == L"--fps") o.fps = std::max(1, _wtoi(value().c_str()));
        else if (a == L"--quality") o.quality = std::min(1.0, std::max(0.0, _wtof(value().c_str())));
        else if (a == L"--mirror") o.mirror = true;
        else if (a == L"--display") {
            o.mirror = true;
            o.displayIndex = _wtoi(value().c_str());
        }
        else if (a == L"--dry-run") o.dryRun = true;
        else if (a == L"--list-displays") list = true;
        else if (a == L"--cursor-sheet") sheet = value();
        else usage();
    }

    if (!sheet.empty()) {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        bool ok = CursorRelay::writeSheet(sheet);
        printf("%s\n", ok ? "cursor sheet written" : "cursor sheet failed");
        return ok ? 0 : 1;
    }

    if (list) {
        auto ds = listDisplays();
        for (size_t i = 0; i < ds.size(); i++) {
            const auto& d = ds[i];
            printf("  [%zu] %s %ldx%ld at (%ld,%ld)%s  monitor \"%s\"  adapter \"%s\"\n", i,
                   toUtf8(d.gdiName).c_str(), d.desktop.right - d.desktop.left, d.desktop.bottom - d.desktop.top,
                   d.desktop.left, d.desktop.top, d.primary ? " primary" : "", toUtf8(d.monitorName).c_str(),
                   toUtf8(d.adapterName).c_str());
        }
        return ds.empty() ? 1 : 0;
    }

    logInit(logPath());
    logMsg("=== webOS Second Screen (Windows) starting ===");
    logMsg("sender %s", APP_VERSION);

    // 1 ms timer resolution: the frame-rate cap and (later) the 60 Hz
    // pointer relay sleep in short steps that the default 15.6 ms tick
    // would stretch.
    timeBeginPeriod(1);
    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) {
        logMsg("fatal: COM init failed");
        return 1;
    }
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        logMsg("fatal: WSAStartup failed");
        return 1;
    }

    auto ips = lanAddresses();
    auto pref = preferredAddress();
    if (pref || !ips.empty()) {
        std::string ip = pref ? formatIPv4(*pref) : ips.front();
        printf("point the TouchPad here:  grep -v '^host=' /media/internal/secondscreen.conf 2>/dev/null > "
               "/tmp/ss.conf; echo \"host=%s\" >> /tmp/ss.conf; mv /tmp/ss.conf /media/internal/secondscreen.conf\n",
               ip.c_str());
        if (ips.size() > 1) {
            std::string all;
            for (auto& s : ips) all += (all.empty() ? "" : ", ") + s;
            printf("(all LAN addresses: %s)\n", all.c_str());
        }
    }
    if (o.mirror) {
        logMsg("mirroring display index %d", o.displayIndex);
    } else if (auto d = findVirtualDisplay()) {
        // Set it up now rather than at the first connection, so it is
        // already 1024x768 while the user arranges windows on it.
        bool ok = ensureVirtualDisplayMode(kCanvasW, kCanvasH);
        d = findVirtualDisplay();
        if (d)
            logMsg("second screen: %s \"%s\" %ldx%ld at (%ld,%ld)%s", toUtf8(d->gdiName).c_str(),
                   toUtf8(d->monitorName).c_str(), d->desktop.right - d->desktop.left,
                   d->desktop.bottom - d->desktop.top, d->desktop.left, d->desktop.top,
                   ok ? "" : " (could not set 1024x768)");
    } else {
        logMsg("no Virtual Display Driver monitor; mirroring display index %d", o.displayIndex);
    }
    runServer(o);
}
