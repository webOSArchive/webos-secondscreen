#include "log.h"

#include <windows.h>

#include <cstdarg>
#include <cstdio>
#include <mutex>

static std::mutex g_logLock;
static FILE* g_logFile = nullptr;

void logInit(const std::wstring& path) {
    std::lock_guard<std::mutex> l(g_logLock);
    if (g_logFile) fclose(g_logFile);
    g_logFile = _wfsopen(path.c_str(), L"a", _SH_DENYNO);
}

void logMsg(const char* fmt, ...) {
    char body[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(body, sizeof body, fmt, ap);
    va_end(ap);

    SYSTEMTIME t;
    GetLocalTime(&t);
    char line[2200];
    snprintf(line, sizeof line, "[%04u-%02u-%02u %02u:%02u:%02u.%03u] %s\n",
             t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond,
             t.wMilliseconds, body);

    std::lock_guard<std::mutex> l(g_logLock);
    fputs(line, stdout);
    fflush(stdout);
    if (g_logFile) {
        fputs(line, g_logFile);
        fflush(g_logFile);
    }
}

std::string toUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

std::string hresultText(long hr) {
    char buf[32];
    snprintf(buf, sizeof buf, "0x%08lX", (unsigned long)hr);
    return buf;
}
