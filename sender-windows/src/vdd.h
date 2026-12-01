#pragma once
/* The second screen: a monitor from the Virtual Display Driver
 * (github.com/VirtualDrivers/Virtual-Display-Driver), installed once by the
 * installer. Everything here runs unelevated — measured on 2026-12-01:
 * its settings file is writable by Authenticated Users, its control pipe
 * accepts us, and changing a display mode needs no admin rights. */
#include "capture.h"

#include <optional>

/// The VDD monitor's EDID name. Its \\.\DISPLAYn changes on every driver
/// reload, so this is the only stable way to find it.
inline constexpr wchar_t kVddMonitorName[] = L"VDD by MTT";

std::optional<DisplayInfo> findVirtualDisplay();

/// Makes the VDD monitor w×h: sets the mode if the driver offers it;
/// otherwise adds it to the driver's settings file, reloads the driver,
/// waits for the monitor to come back, and sets it then. Logs what it did.
/// False if the monitor is missing or the mode couldn't be set.
bool ensureVirtualDisplayMode(int w, int h);
