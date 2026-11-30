#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace lpb {

enum class Protocol { Tcp, Udp, Both };

// One forwarding rule: listenIp:listenPort on this computer -> targetHost:targetPort.
struct Rule {
    int id = 0;
    bool enabled = true;
    Protocol protocol = Protocol::Both;
    std::string name;
    std::string listenIp = "0.0.0.0";
    int listenPort = 0;
    std::string targetHost;
    int targetPort = 0;
    std::string targetAddress;  // exactly what the user typed (may be a full URL)

    bool usesTcp() const { return protocol != Protocol::Udp; }
    bool usesUdp() const { return protocol != Protocol::Tcp; }
};

std::string protocolName(Protocol protocol);
Protocol parseProtocol(const std::string& value);

struct ValidationError {
    std::string code;    // empty when the rule is valid
    std::string detail;  // name of the conflicting rule
};

ValidationError validateRule(const Rule& rule, const std::vector<Rule>& others,
                             const std::vector<std::string>& localIps);

struct LoadResult {
    std::vector<Rule> rules;
    int skipped = 0;  // lines that cannot be used by this version
};

LoadResult loadRules(const std::filesystem::path& file);
bool saveRules(const std::filesystem::path& file, const std::vector<Rule>& rules);

}  // namespace lpb
