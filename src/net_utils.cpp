#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>

#include "net_utils.h"
#include "text_utils.h"

#include <algorithm>

namespace lpb {

std::vector<LocalAddress> listLocalAddresses() {
    const ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    ULONG size = 16 * 1024;
    std::vector<unsigned long long> buffer;  // 8-byte aligned storage
    ULONG result = ERROR_BUFFER_OVERFLOW;
    // The adapter list can grow between two calls, so retry a few times.
    for (int attempt = 0; attempt < 4 && result == ERROR_BUFFER_OVERFLOW; ++attempt) {
        buffer.resize(size / sizeof(unsigned long long) + 1);
        result = GetAdaptersAddresses(AF_INET, flags, nullptr,
            reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data()), &size);
    }

    std::vector<LocalAddress> addresses;
    if (result != NO_ERROR) return addresses;

    for (auto* adapter = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data()); adapter; adapter = adapter->Next) {
        if (adapter->OperStatus != IfOperStatusUp) continue;
        for (auto* unicast = adapter->FirstUnicastAddress; unicast; unicast = unicast->Next) {
            const sockaddr* raw = unicast->Address.lpSockaddr;
            if (!raw || raw->sa_family != AF_INET) continue;
            char text[INET_ADDRSTRLEN]{};
            auto* in = reinterpret_cast<const sockaddr_in*>(raw);
            inet_ntop(AF_INET, const_cast<in_addr*>(&in->sin_addr), text, sizeof(text));
            std::string ip = text;
            if (ip.rfind("169.254.", 0) == 0) continue;  // link-local: adapter without a real address
            bool duplicate = std::any_of(addresses.begin(), addresses.end(),
                [&](const LocalAddress& a) { return a.ip == ip; });
            if (duplicate) continue;
            std::string name = narrow(adapter->FriendlyName ? adapter->FriendlyName : L"Interface");
            addresses.push_back({name, ip, ip.rfind("127.", 0) == 0});
        }
    }
    std::stable_partition(addresses.begin(), addresses.end(),
        [](const LocalAddress& a) { return !a.loopback; });
    return addresses;
}

bool isIpv4(const std::string& value) {
    in_addr address{};
    return inet_pton(AF_INET, value.c_str(), &address) == 1;
}

}  // namespace lpb
