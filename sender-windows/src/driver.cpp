#include "driver.h"

#include "log.h"

#include <windows.h>
#include <setupapi.h>
#include <cfgmgr32.h>
#include <newdev.h>
#include <devguid.h>
#include <initguid.h>
#include <devpkey.h>

#include <algorithm>
#include <functional>
#include <vector>

static const wchar_t kHardwareId[] = L"Root\\MttVDD";

/// Calls f for every display-class device whose hardware IDs include
/// Root\MttVDD. presentOnly=false includes phantoms (devices Windows still
/// remembers but that are not running), which an uninstall should clear too.
static int forEachVdd(bool presentOnly, const std::function<void(HDEVINFO, SP_DEVINFO_DATA&)>& f) {
    HDEVINFO set = SetupDiGetClassDevsW(&GUID_DEVCLASS_DISPLAY, nullptr, nullptr, presentOnly ? DIGCF_PRESENT : 0);
    if (set == INVALID_HANDLE_VALUE) return -1;
    int n = 0;
    SP_DEVINFO_DATA d{sizeof d};
    for (DWORD i = 0; SetupDiEnumDeviceInfo(set, i, &d); i++) {
        wchar_t ids[2048] = {};
        if (!SetupDiGetDeviceRegistryPropertyW(set, &d, SPDRP_HARDWAREID, nullptr, reinterpret_cast<BYTE*>(ids),
                                               sizeof ids - 2 * sizeof(wchar_t), nullptr))
            continue;
        for (const wchar_t* p = ids; *p; p += wcslen(p) + 1) {
            if (_wcsicmp(p, kHardwareId) == 0) {
                n++;
                f(set, d);
                break;
            }
        }
    }
    SetupDiDestroyDeviceInfoList(set);
    return n;
}

static std::wstring instanceId(HDEVINFO set, SP_DEVINFO_DATA& d) {
    wchar_t buf[512] = {};
    SetupDiGetDeviceInstanceIdW(set, &d, buf, ARRAYSIZE(buf), nullptr);
    return buf;
}

/// The device's driver package as published in the driver store (oemNN.inf).
static std::wstring driverInf(HDEVINFO set, SP_DEVINFO_DATA& d) {
    DEVPROPTYPE type = 0;
    wchar_t buf[MAX_PATH] = {};
    if (SetupDiGetDevicePropertyW(set, &d, &DEVPKEY_Device_DriverInfPath, &type, reinterpret_cast<BYTE*>(buf),
                                  sizeof buf, nullptr, 0))
        return buf;
    return {};
}

bool vddDevicePresent() {
    return forEachVdd(true, [](HDEVINFO, SP_DEVINFO_DATA&) {}) > 0;
}

int printVddDriverStatus() {
    int present = forEachVdd(true, [](HDEVINFO, SP_DEVINFO_DATA&) {});
    int all = forEachVdd(false, [&](HDEVINFO set, SP_DEVINFO_DATA& d) {
        logMsg("driver: %s, driver package %s", toUtf8(instanceId(set, d)).c_str(),
               toUtf8(driverInf(set, d)).c_str());
    });
    logMsg("driver: %d Virtual Display Driver device(s), %d present", std::max(all, 0), std::max(present, 0));
    return all > 0 ? 0 : 1;
}

int installVddDriver(const std::wstring& infPath) {
    wchar_t inf[MAX_PATH];
    if (!GetFullPathNameW(infPath.c_str(), MAX_PATH, inf, nullptr) ||
        GetFileAttributesW(inf) == INVALID_FILE_ATTRIBUTES) {
        logMsg("driver: no INF at %s", toUtf8(infPath).c_str());
        return kDriverFailed;
    }
    // An existing install is the user's: leave it alone, and the
    // uninstaller will too.
    int existing = forEachVdd(true, [](HDEVINFO set, SP_DEVINFO_DATA& d) {
        logMsg("driver: found %s; leaving it alone", toUtf8(instanceId(set, d)).c_str());
    });
    if (existing > 0) return kDriverAlreadyPresent;

    GUID cls;
    wchar_t clsName[MAX_CLASS_NAME_LEN];
    if (!SetupDiGetINFClassW(inf, &cls, clsName, MAX_CLASS_NAME_LEN, nullptr)) {
        logMsg("driver: cannot read the INF's class (%lu)", GetLastError());
        return kDriverFailed;
    }
    HDEVINFO set = SetupDiCreateDeviceInfoList(&cls, nullptr);
    if (set == INVALID_HANDLE_VALUE) return kDriverFailed;
    SP_DEVINFO_DATA d{sizeof d};
    // A root-enumerated device has no bus to announce it, so it is created
    // here (what devcon install does), then the driver is matched to it.
    static const wchar_t hwids[] = L"Root\\MttVDD\0";  // multi-string: ends in two nulls
    bool ok = SetupDiCreateDeviceInfoW(set, clsName, &cls, nullptr, nullptr, DICD_GENERATE_ID, &d) &&
              SetupDiSetDeviceRegistryPropertyW(set, &d, SPDRP_HARDWAREID, reinterpret_cast<const BYTE*>(hwids),
                                                sizeof hwids) &&
              SetupDiCallClassInstaller(DIF_REGISTERDEVICE, set, &d);
    if (!ok) {
        logMsg("driver: cannot create the device (%lu)", GetLastError());
        SetupDiDestroyDeviceInfoList(set);
        return kDriverFailed;
    }
    logMsg("driver: created %s", toUtf8(instanceId(set, d)).c_str());
    BOOL reboot = FALSE;
    if (!UpdateDriverForPlugAndPlayDevicesW(nullptr, kHardwareId, inf, INSTALLFLAG_FORCE, &reboot)) {
        DWORD e = GetLastError();
        logMsg("driver: installing %s failed (%lu%s); removing the device again", toUtf8(inf).c_str(), e,
               e == ERROR_CANCELLED ? ", the prompt was declined" : "");
        SetupDiCallClassInstaller(DIF_REMOVE, set, &d);
        SetupDiDestroyDeviceInfoList(set);
        return kDriverFailed;
    }
    SetupDiDestroyDeviceInfoList(set);
    logMsg("driver: installed%s", reboot ? "; Windows asks for a restart" : "");
    return reboot ? kDriverInstalledReboot : kDriverInstalled;
}

int uninstallVddDriver() {
    std::vector<std::wstring> packages;
    bool reboot = false;
    int n = forEachVdd(false, [&](HDEVINFO set, SP_DEVINFO_DATA& d) {
        std::wstring pkg = driverInf(set, d);
        if (!pkg.empty() && std::find(packages.begin(), packages.end(), pkg) == packages.end())
            packages.push_back(pkg);
        BOOL r = FALSE;
        if (DiUninstallDevice(nullptr, set, &d, 0, &r))
            logMsg("driver: removed %s", toUtf8(instanceId(set, d)).c_str());
        else
            logMsg("driver: removing %s failed (%lu)", toUtf8(instanceId(set, d)).c_str(), GetLastError());
        reboot = reboot || r;
    });
    for (const auto& pkg : packages) {
        if (SetupUninstallOEMInfW(pkg.c_str(), SUOI_FORCEDELETE, nullptr))
            logMsg("driver: deleted package %s from the driver store", toUtf8(pkg).c_str());
        else
            logMsg("driver: deleting package %s failed (%lu)", toUtf8(pkg).c_str(), GetLastError());
    }
    if (n <= 0) logMsg("driver: no Virtual Display Driver device to remove");
    return n < 0 ? kDriverFailed : (reboot ? kDriverInstalledReboot : kDriverInstalled);
}
