#pragma once
#include <string>

/// Opens (appends to) the log file. Lines also go to stdout.
void logInit(const std::wstring& path);

/// One line, prefixed with a dated local timestamp. Serialised across
/// threads, so lines never interleave or land out of order (the Mac
/// sender's log did both — PLAN.md backlog).
void logMsg(const char* fmt, ...);

std::string toUtf8(const std::wstring& w);
std::string hresultText(long hr);
