#include "netinfo.h"

#include "log.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <windows.h>

#include <cstdio>

std::string senderName() {
    wchar_t buf[256];
    DWORD n = ARRAYSIZE(buf);
    std::string name = GetComputerNameExW(ComputerNameDnsHostname, buf, &n) ? toUtf8(buf) : "Windows PC";
    if (name.size() > 63) {
        size_t cut = 63;
        while (cut > 0 && (static_cast<unsigned char>(name[cut]) & 0xC0) == 0x80) cut--;  // don't split a character
        name.resize(cut);
    }
    return name;
}

std::string formatIPv4(const std::array<uint8_t, 4>& a) {
    char s[16];
    snprintf(s, sizeof s, "%u.%u.%u.%u", a[0], a[1], a[2], a[3]);
    return s;
}

namespace {
struct Iface {
    DWORD index;
    bool wired;
    std::array<uint8_t, 4> addr;
};

/// Interfaces that are up, have a usable IPv4 address and a default
/// gateway, in the order Windows lists them. The gateway test is what
/// throws out VMware/VirtualBox host-only adapters, which type as Ethernet
/// and carry private addresses just like a real port (the Mac sender hit
/// the same trap with vmnet bridges).
std::vector<Iface> usableInterfaces() {
    std::vector<Iface> out;
    ULONG len = 16 * 1024;
    std::vector<uint8_t> buf;
    ULONG rc;
    do {
        buf.resize(len);
        rc = GetAdaptersAddresses(AF_INET,
                                  GAA_FLAG_INCLUDE_GATEWAYS | GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST |
                                      GAA_FLAG_SKIP_DNS_SERVER,
                                  nullptr, reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data()), &len);
    } while (rc == ERROR_BUFFER_OVERFLOW);
    if (rc != NO_ERROR) return out;
    for (auto* a = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data()); a; a = a->Next) {
        if (a->OperStatus != IfOperStatusUp || a->IfType == IF_TYPE_SOFTWARE_LOOPBACK || !a->FirstGatewayAddress)
            continue;
        for (auto* u = a->FirstUnicastAddress; u; u = u->Next) {
            if (u->Address.lpSockaddr->sa_family != AF_INET) continue;
            auto* sin = reinterpret_cast<sockaddr_in*>(u->Address.lpSockaddr);
            const auto* b = reinterpret_cast<const uint8_t*>(&sin->sin_addr);
            if (b[0] == 169 && b[1] == 254) continue;  // link-local: no DHCP lease
            out.push_back(Iface{a->IfIndex, a->IfType == IF_TYPE_ETHERNET_CSMACD, {b[0], b[1], b[2], b[3]}});
            break;
        }
    }
    return out;
}
}  // namespace

std::optional<std::array<uint8_t, 4>> preferredAddress() {
    auto ifs = usableInterfaces();
    if (ifs.empty()) return std::nullopt;
    // The primary interface is the one the default route uses. This asks
    // the routing table only; nothing is sent.
    DWORD primaryIndex = 0;
    in_addr probe{};
    inet_pton(AF_INET, "1.1.1.1", &probe);
    bool havePrimary = GetBestInterface(probe.S_un.S_addr, &primaryIndex) == NO_ERROR;
    const Iface* primary = nullptr;
    const Iface* firstWired = nullptr;
    for (const auto& i : ifs) {
        if (havePrimary && i.index == primaryIndex) primary = &i;
        if (i.wired && !firstWired) firstWired = &i;
    }
    // Wired beats primary (a laptop's default route is usually WiFi even
    // with a cable in, and a steady stream is what the cable is for); among
    // several wired ports the primary wins if it is one of them.
    if (primary && primary->wired) return primary->addr;
    if (firstWired) return firstWired->addr;
    if (primary) return primary->addr;
    return ifs.front().addr;
}

std::vector<std::string> lanAddresses() {
    std::vector<std::string> out;
    for (const auto& i : usableInterfaces()) out.push_back(formatIPv4(i.addr));
    return out;
}
