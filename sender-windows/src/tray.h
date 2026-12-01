#pragma once
/* The notification-area icon: what the sender is doing, and a way to quit.
 * The Mac sender's menu-bar item, on Windows. */
#include <string>

/// The one-line state shown in the icon's tooltip and menu ("Waiting for
/// TouchPad…", "Streaming to 192.168.10.65"). Any thread; a no-op until
/// runTray() has created the icon (and in --no-tray runs).
void setStatus(const std::string& utf8);

/// A newer release exists: show a one-time balloon and an "Update
/// available" menu item opening `pageUrl`. Any thread; held until the icon
/// exists if called before.
void setUpdateAvailable(const std::string& tag, const std::string& pageUrl);

/// A Windows notification from the icon; clicking it opens clickUrl (a web
/// page, or e.g. ms-settings:display). Any thread; held until the icon
/// exists if called before.
void showNotice(const std::string& title, const std::string& text, const std::string& clickUrl);

/// Creates the icon and runs the message loop on the calling thread until
/// the user picks Quit. logPath: opened by the menu's "Open log".
void runTray(const std::wstring& logPath);
