#include "update.h"

#include "log.h"
#include "tray.h"

#include <windows.h>
#include <winhttp.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <thread>
#include <vector>

static const wchar_t kHost[] = L"api.github.com";
static const wchar_t kPath[] = L"/repos/webOSArchive/webos-secondscreen/releases/latest";
static const char kReleasesPage[] = "https://github.com/webOSArchive/webos-secondscreen/releases";

/// "v0.2.3" / "0.2.3" → {0, 2, 3}; unparsable → {}
static std::vector<int> parseVersion(std::string s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == 'v' || s.front() == 'V')) s.erase(s.begin());
    std::vector<int> out;
    size_t i = 0;
    while (i < s.size()) {
        size_t j = i;
        while (j < s.size() && isdigit(static_cast<unsigned char>(s[j]))) j++;
        if (j == i) break;  // stops at the first non-number part: "0.5.0-beta" → 0.5.0
        out.push_back(atoi(s.substr(i, j - i).c_str()));
        if (j >= s.size() || s[j] != '.') break;
        i = j + 1;
    }
    return out;
}

static bool isNewer(const std::vector<int>& remote, const std::vector<int>& local) {
    for (size_t i = 0; i < std::max(remote.size(), local.size()); i++) {
        int r = i < remote.size() ? remote[i] : 0;
        int l = i < local.size() ? local[i] : 0;
        if (r != l) return r > l;
    }
    return false;
}

/// The string value of the first `"key": "…"` in a JSON document. Enough
/// for GitHub's release object, whose top-level tag_name and html_url come
/// before any nested object that repeats the key (and html_url is checked
/// to be a release page anyway). No escapes in either value.
static std::string jsonString(const std::string& doc, const char* key) {
    std::string k = std::string("\"") + key + "\"";
    size_t p = doc.find(k);
    if (p == std::string::npos) return {};
    p = doc.find(':', p + k.size());
    if (p == std::string::npos) return {};
    p = doc.find('"', p + 1);
    if (p == std::string::npos) return {};
    size_t e = doc.find('"', p + 1);
    if (e == std::string::npos) return {};
    return doc.substr(p + 1, e - p - 1);
}

/// GET over HTTPS. Returns the HTTP status (0 = no response) and the body.
static int httpsGet(const std::string& version, std::string& body) {
    std::wstring ua = L"webos-secondscreen-sender-windows/";
    for (char c : version) ua += wchar_t(c);
    int status = 0;
    HINTERNET s = WinHttpOpen(ua.c_str(), WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                              WINHTTP_NO_PROXY_BYPASS, 0);
    HINTERNET c = s ? WinHttpConnect(s, kHost, INTERNET_DEFAULT_HTTPS_PORT, 0) : nullptr;
    HINTERNET r = c ? WinHttpOpenRequest(c, L"GET", kPath, nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                         WINHTTP_FLAG_SECURE)
                    : nullptr;
    if (r) {
        WinHttpSetTimeouts(r, 10000, 10000, 10000, 10000);
        static const wchar_t hdr[] = L"Accept: application/vnd.github+json\r\n";
        if (WinHttpSendRequest(r, hdr, DWORD(-1), WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
            WinHttpReceiveResponse(r, nullptr)) {
            DWORD code = 0, len = sizeof code;
            if (WinHttpQueryHeaders(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                                    &code, &len, WINHTTP_NO_HEADER_INDEX))
                status = int(code);
            DWORD avail = 0;
            while (WinHttpQueryDataAvailable(r, &avail) && avail > 0 && body.size() < (1u << 20)) {
                std::string chunk(avail, '\0');
                DWORD got = 0;
                if (!WinHttpReadData(r, chunk.data(), avail, &got) || got == 0) break;
                body.append(chunk.data(), got);
            }
        }
    }
    if (r) WinHttpCloseHandle(r);
    if (c) WinHttpCloseHandle(c);
    if (s) WinHttpCloseHandle(s);
    return status;
}

static void checkForUpdate(const std::string& localVersion) {
    std::string body, outcome;
    int status = httpsGet(localVersion, body);
    std::string tag = status == 200 ? jsonString(body, "tag_name") : std::string();
    if (status == 0) {
        outcome = "update check: no response (offline?); skipping";
    } else if (tag.empty()) {
        // 404 = no releases yet; 403 = API rate limit. No retries either way.
        outcome = "update check: unavailable (HTTP " + std::to_string(status) + "); skipping";
    } else if (parseVersion(tag).empty()) {
        outcome = "update check: unparsable release tag '" + tag + "'; skipping";
    } else if (isNewer(parseVersion(tag), parseVersion(localVersion))) {
        std::string page = jsonString(body, "html_url");
        if (page.rfind("https://github.com/", 0) != 0 || page.find("/releases/") == std::string::npos)
            page = kReleasesPage;
        outcome = "update available: " + tag + " (running " + localVersion + ") - " + page;
        setUpdateAvailable(tag, page);
    } else {
        outcome = "up to date (" + localVersion + "; latest release " + tag + ")";
    }
    logMsg("%s", outcome.c_str());
}

void checkForUpdateAsync(const std::string& localVersion) {
    std::thread([localVersion] { checkForUpdate(localVersion); }).detach();
}
