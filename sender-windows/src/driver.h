#pragma once
/* Installing and removing the Virtual Display Driver's device, for the
 * installer (which runs these elevated). Our own SetupAPI calls rather than
 * VDD's bundled devcon.exe: one exe, and no question over redistributing a
 * Microsoft tool. */
#include <string>

/// Process exit codes, read by the installer.
enum DriverResult : int {
    kDriverInstalled = 0,         // we created the device; ours to remove on uninstall
    kDriverFailed = 1,
    kDriverAlreadyPresent = 3,    // the user's own VDD install: left alone
    kDriverInstalledReboot = 4,   // as kDriverInstalled, and Windows wants a restart
};

/// Creates the Root\MttVDD device and installs infPath on it, unless a
/// VDD device already exists. Windows shows its one-time "install this
/// device software?" prompt (publisher SignPath Foundation) unless the
/// machine already trusts that publisher.
int installVddDriver(const std::wstring& infPath);

/// Removes every Root\MttVDD device and the driver package behind it.
/// The installer only calls this for a driver it installed.
int uninstallVddDriver();

/// Read-only: what VDD devices exist and which driver package they use.
int printVddDriverStatus();

/// Read-only, unelevated: is a Virtual Display Driver device installed and
/// running? (Its monitor may still be left out of the desktop.)
bool vddDevicePresent();
