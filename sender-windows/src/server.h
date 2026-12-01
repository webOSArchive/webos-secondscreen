#pragma once
#include <cstdint>

struct ServerOptions {
    uint16_t port = 5959;
    int fps = 25;
    double quality = 0.6;
    int displayIndex = 0;  // mirror this display (see --list-displays)
    bool dryRun = false;
};

/// TCP server: one client at a time, framed messages per
/// receiver/PROTOCOL.md. Capture runs only while a client is connected.
/// Never returns.
[[noreturn]] void runServer(const ServerOptions& opts);
