#pragma once
#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

/// The name a discovery probe gets back: the computer name, UTF-8, at most
/// 63 bytes, cut on a character boundary.
std::string senderName();

/// The IPv4 address we want a TouchPad to dial (the `V` advert's optional
/// 4 bytes): a wired interface if one is up, else the primary one.
std::optional<std::array<uint8_t, 4>> preferredAddress();

/// Every usable LAN IPv4 address, for the startup banner.
std::vector<std::string> lanAddresses();

std::string formatIPv4(const std::array<uint8_t, 4>& a);
