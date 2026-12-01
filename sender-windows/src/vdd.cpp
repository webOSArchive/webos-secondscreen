#include "vdd.h"

#include "log.h"

#include <windows.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

// VDD's defaults: it reads its modes from this file and takes commands on
// this pipe (the protocol VDD Control uses: a UTF-16 command, no reply
// needed).
const wchar_t kVddSettingsPath[] = L"C:\\VirtualDisplayDriver\\vdd_settings.xml";
static const wchar_t* const kSettingsPath = kVddSettingsPath;
static const wchar_t kPipe[] = L"\\\\.\\pipe\\MTTVirtualDisplayPipe";

std::optional<DisplayInfo> findVirtualDisplay() {
    for (auto& d : listDisplays())
        if (d.monitorName == kVddMonitorName) return d;
    return std::nullopt;
}

static bool hasMode(const std::wstring& gdi, int w, int h) {
    DEVMODEW dm{};
    dm.dmSize = sizeof dm;
    for (DWORD i = 0; EnumDisplaySettingsW(gdi.c_str(), i, &dm); i++)
        if (int(dm.dmPelsWidth) == w && int(dm.dmPelsHeight) == h) return true;
    return false;
}

static bool currentModeIs(const std::wstring& gdi, int w, int h) {
    DEVMODEW dm{};
    dm.dmSize = sizeof dm;
    return EnumDisplaySettingsW(gdi.c_str(), ENUM_CURRENT_SETTINGS, &dm) && int(dm.dmPelsWidth) == w &&
           int(dm.dmPelsHeight) == h;
}

static bool setMode(const std::wstring& gdi, int w, int h) {
    DEVMODEW dm{};
    dm.dmSize = sizeof dm;
    dm.dmPelsWidth = DWORD(w);
    dm.dmPelsHeight = DWORD(h);
    dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT;
    LONG r = ChangeDisplaySettingsExW(gdi.c_str(), &dm, nullptr, CDS_UPDATEREGISTRY, nullptr);
    if (r != DISP_CHANGE_SUCCESSFUL) logMsg("virtual display: setting %dx%d failed (%ld)", w, h, r);
    return r == DISP_CHANGE_SUCCESSFUL;
}

static bool readFile(const wchar_t* path, std::string& out) {
    FILE* f = nullptr;
    if (_wfopen_s(&f, path, L"rb") != 0 || !f) return false;
    char buf[4096];
    size_t n;
    out.clear();
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) out.append(buf, n);
    fclose(f);
    return true;
}

static int tagInt(const std::string& s, size_t from, size_t to, const char* tag) {
    std::string open = std::string("<") + tag + ">";
    size_t p = s.find(open, from);
    if (p == std::string::npos || p >= to) return -1;
    return atoi(s.c_str() + p + open.size());
}

/// Adds a w×h <resolution> to the driver's settings file unless one is
/// already there. A plain text edit rather than an XML rewrite, so the
/// file keeps the user's layout and comments.
static bool addModeToSettings(const wchar_t* path, int w, int h, bool& added) {
    added = false;
    std::string xml;
    if (!readFile(path, xml)) {
        logMsg("virtual display: cannot read %s", toUtf8(path).c_str());
        return false;
    }
    for (size_t p = xml.find("<resolution>"); p != std::string::npos; p = xml.find("<resolution>", p + 1)) {
        size_t end = xml.find("</resolution>", p);
        if (end == std::string::npos) break;
        if (tagInt(xml, p, end, "width") == w && tagInt(xml, p, end, "height") == h) return true;
    }
    size_t list = xml.find("<resolutions>");
    if (list == std::string::npos) {
        logMsg("virtual display: no <resolutions> list in the settings file");
        return false;
    }
    char block[256];
    snprintf(block, sizeof block,
             "\n        <resolution>\n            <width>%d</width>\n            <height>%d</height>\n"
             "            <refresh_rate>30</refresh_rate>\n        </resolution>",
             w, h);
    xml.insert(list + strlen("<resolutions>"), block);
    // Write a temp file beside it and swap it in, so a crash mid-write
    // can't leave the driver with a truncated config.
    std::wstring tmp = std::wstring(path) + L".tmp";
    FILE* f = nullptr;
    if (_wfopen_s(&f, tmp.c_str(), L"wb") != 0 || !f) {
        logMsg("virtual display: cannot write beside %s (the installer grants this)", toUtf8(path).c_str());
        return false;
    }
    bool ok = fwrite(xml.data(), 1, xml.size(), f) == xml.size();
    ok = fflush(f) == 0 && ok;
    ok = fclose(f) == 0 && ok;
    if (ok) ok = MoveFileExW(tmp.c_str(), path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
    if (!ok) {
        logMsg("virtual display: could not update %s (%lu)", toUtf8(path).c_str(), GetLastError());
        DeleteFileW(tmp.c_str());
        return false;
    }
    added = true;
    return true;
}

bool addModeToVddSettings(const wchar_t* path, int w, int h, bool& added) { return addModeToSettings(path, w, h, added); }

static bool reloadDriver() {
    if (!WaitNamedPipeW(kPipe, 2000)) {
        logMsg("virtual display: driver control pipe not available (%lu)", GetLastError());
        return false;
    }
    HANDLE p = CreateFileW(kPipe, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    if (p == INVALID_HANDLE_VALUE) {
        logMsg("virtual display: cannot open the driver control pipe (%lu)", GetLastError());
        return false;
    }
    static const wchar_t cmd[] = L"RELOAD_DRIVER";
    DWORD n = 0;
    bool ok = WriteFile(p, cmd, DWORD(sizeof cmd - sizeof(wchar_t)), &n, nullptr) != 0;
    CloseHandle(p);
    return ok;
}

bool ensureVirtualDisplayMode(int w, int h) {
    auto d = findVirtualDisplay();
    if (!d) return false;
    if (currentModeIs(d->gdiName, w, h)) return true;

    if (!hasMode(d->gdiName, w, h)) {
        bool added = false;
        if (!addModeToSettings(kSettingsPath, w, h, added)) return false;
        logMsg("virtual display: %dx%d %s; reloading the driver", w, h,
               added ? "added to its settings" : "is in its settings but not offered");
        if (!reloadDriver()) return false;
        // The monitor drops out and comes back renamed, ~4 s on 2026-12-01.
        // The old one never offered the mode, so offering it is the sign.
        d.reset();
        for (int i = 0; i < 60 && !(d && hasMode(d->gdiName, w, h)); i++) {
            Sleep(250);
            d = findVirtualDisplay();
        }
        if (!d || !hasMode(d->gdiName, w, h)) {
            logMsg("virtual display: did not come back offering %dx%d after the reload", w, h);
            return false;
        }
        if (currentModeIs(d->gdiName, w, h)) return true;
    }
    if (!setMode(d->gdiName, w, h)) return false;
    logMsg("virtual display: %s set to %dx%d", toUtf8(d->gdiName).c_str(), w, h);
    return true;
}
