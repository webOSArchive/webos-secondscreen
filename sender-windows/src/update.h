#pragma once
/* Startup update check against GitHub releases, like the Mac sender's
 * (sender/Sources/secondscreen-sender/UpdateCheck.swift). Best-effort and
 * notify-only: on a newer release tag we log it and light up a tray
 * balloon and menu item linking to the release page — no self-updating.
 * Mac and Windows share one release stream, so their versions move in step. */
#include <string>

/// Starts the check on a background thread; never blocks, never fatal.
/// localVersion is APP_VERSION except under --check-update-as.
void checkForUpdateAsync(const std::string& localVersion);
