#pragma once

#include <string>
#include <vector>

namespace lpb {

struct LocalAddress {
    std::string adapter;  // Windows adapter name, e.g. "Ethernet" or "ZeroTier One"
    std::string ip;
    bool loopback = false;
};

// IPv4 addresses of all adapters that are currently up. Loopback addresses come last.
std::vector<LocalAddress> listLocalAddresses();

bool isIpv4(const std::string& value);

}  // namespace lpb
