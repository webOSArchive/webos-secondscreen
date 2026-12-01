/* secondscreen-sender (Windows) — capture server for the HP TouchPad receiver.
 *
 * Desktop Duplication → letterboxed 1024×768 JPEG → framed 'J' messages over
 * TCP :5959 with latest-frame-wins; receiver 'T' touch messages → SendInput.
 * Protocol: ../receiver/PROTOCOL.md. Behaviour follows the Mac sender
 * (../sender/Sources/secondscreen-sender), whose comments record why.
 *
 * A windows-subsystem app (no console window when started from the Start
 * menu or at login) that lives in the notification area. Run from a
 * terminal, it attaches to that terminal for its output. */
#include <winsock2.h>
#include <windows.h>
#include <objbase.h>
#include <shlobj.h>
#include <timeapi.h>

#include "canvas.h"
#include "capture.h"
#include "cursor.h"
#include "driver.h"
#include "log.h"
#include "netinfo.h"
#include "server.h"
#include "tray.h"
#include "update.h"
#include "vdd.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

/// A windows-subsystem process has no console. For the one-shot command-line
/// modes (and --no-tray), when a terminal started us and stdout isn't
/// already redirected, borrow the terminal's. Not for the tray app: its log
/// lines would land in whatever terminal happened to launch it.
static void attachParentConsole() {
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    if (out && out != INVALID_HANDLE_VALUE && GetFileType(out) != FILE_TYPE_UNKNOWN) return;
    if (!AttachConsole(ATTACH_PARENT_PROCESS)) return;
    FILE* f = nullptr;
    freopen_s(&f, "CONOUT$", "w", stdout);
    freopen_s(&f, "CONOUT$", "w", stderr);
}
static void usage() {
    attachParentConsole();
    printf(
        "usage: secondscreen-sender [options]\n"
        "Streams a second screen (the Virtual Display Driver monitor, kept at 1024x768) to a\n"
        "webOS TouchPad running webOS Second Screen, or mirrors a display if there is none.\n"
        "  --port N          listen port (default 5959)\n"
        "  --fps N           capture frame-rate cap (default 25)\n"
        "  --quality Q       JPEG quality 0.0-1.0 (default 0.6)\n"
        "  --mirror          mirror the primary display even if a second screen exists\n"
        "  --display N       mirror display index N (see --list-displays)\n"
        "  --dry-run         log touch/key injection instead of performing it\n"
        "  --no-tray         no notification-area icon (run until killed)\n"
        "  --list-displays   list capturable displays and exit\n"
        "installer steps (run elevated by the installer; exit codes in driver.h):\n"
        "  --install-driver INF   create the Virtual Display Driver device unless one exists\n"
        "  --uninstall-driver     remove it and its driver package\n"
        "  --driver-status        list Virtual Display Driver devices (read-only)\n"
        "  --configure-vdd [XML]  add 1024x768 to the driver's settings (default its own file)\n"
        "  (these log to %%ProgramData%%\\webOSSecondScreen\\install.log)\n"
        "developer:\n"
        "  --cursor-sheet F  render the standard pointers as the receiver would, to PNG F\n"
        "  --check-update-as V  run normally, but check for updates as if this were version V\n");
    exit(2);
}

static std::wstring logPath(REFKNOWNFOLDERID where = FOLDERID_LocalAppData, const wchar_t* name = L"sender.log") {
    PWSTR base = nullptr;
    std::wstring dir;
    if (SUCCEEDED(SHGetKnownFolderPath(where, 0, nullptr, &base))) {
        dir = std::wstring(base) + L"\\webOSSecondScreen";
        CoTaskMemFree(base);
    } else {
        dir = L".";
    }
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir + L"\\" + name;
}


int wmain(int argc, wchar_t** argv) {
    // Physical pixels everywhere — capture rects, cursor positions and
    // SendInput must agree on a display scaled to 125 % or 150 %, and
    // DuplicateOutput1 requires it.
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    ServerOptions o;
    bool list = false, tray = true;
    std::wstring sheet, installInf, updateAs;
    enum { kRun, kInstall, kUninstall, kStatus, kConfigure } mode = kRun;
    std::wstring vddXml = kVddSettingsPath;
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
        else if (a == L"--no-tray") tray = false;
        else if (a == L"--list-displays") list = true;
        else if (a == L"--cursor-sheet") sheet = value();
        else if (a == L"--check-update-as") updateAs = value();
        else if (a == L"--install-driver") { mode = kInstall; installInf = value(); }
        else if (a == L"--uninstall-driver") mode = kUninstall;
        else if (a == L"--driver-status") mode = kStatus;
        else if (a == L"--configure-vdd") {
            mode = kConfigure;
            if (i + 1 < argc && argv[i + 1][0] != L'-') vddXml = argv[++i];
        }
        else usage();
    }

    if (mode != kRun || list || !sheet.empty() || !tray) attachParentConsole();

    if (mode != kRun) {
        // Installer steps run elevated, possibly as a different (admin)
        // account than the user's, so not to the user's own log: to one
        // machine-wide file the installer's error box can name.
        logInit(logPath(FOLDERID_ProgramData, L"install.log"));
        switch (mode) {
        case kInstall: return installVddDriver(installInf);
        case kUninstall: return uninstallVddDriver();
        case kStatus: return printVddDriverStatus();
        default: {
            bool added = false;
            bool ok = addModeToVddSettings(vddXml.c_str(), kCanvasW, kCanvasH, added);
            logMsg("configure-vdd: %s %s", toUtf8(vddXml).c_str(),
                   !ok ? "FAILED" : added ? "now lists 1024x768" : "already lists 1024x768");
            return ok ? 0 : 1;
        }
        }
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

    // One sender per port: a second one would only fail to bind. Started
    // again from the Start menu, it says so instead of vanishing.
    std::wstring mutexName = L"Local\\webOSSecondScreenSender-" + std::to_wstring(o.port);
    HANDLE single = CreateMutexW(nullptr, TRUE, mutexName.c_str());
    if (single && GetLastError() == ERROR_ALREADY_EXISTS) {
        if (tray)
            MessageBoxW(nullptr, L"webOS Second Screen is already running. Look for its icon in the notification area.",
                        L"webOS Second Screen", MB_OK | MB_ICONINFORMATION);
        else
            printf("already running on port %u\n", o.port);
        return 0;
    }

    const std::wstring log = logPath();
    logInit(log);
    logMsg("=== webOS Second Screen (Windows) starting ===");
    logMsg("sender %s", APP_VERSION);

    // 1 ms timer resolution: the frame-rate cap and the 60 Hz pointer relay
    // sleep in short steps that the default 15.6 ms tick would stretch.
    timeBeginPeriod(1);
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
        logMsg("LAN address %s", ip.c_str());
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

    // The server owns its thread (WIC needs COM there); the main thread
    // runs the tray's message loop.
    std::thread server([o] {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        runServer(o);
    });
    checkForUpdateAsync(updateAs.empty() ? std::string(APP_VERSION) : toUtf8(updateAs));
    if (!tray) {
        server.join();  // never returns
        return 0;
    }
    runTray(log);
    logMsg("quit from the notification area");
    // The server thread never ends on its own; leave without unwinding it.
    ExitProcess(0);
}
