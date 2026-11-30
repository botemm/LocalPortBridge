#include "rules.h"
#include "net_utils.h"
#include "text_utils.h"

#include <algorithm>
#include <fstream>

namespace lpb {

std::string protocolName(Protocol protocol) {
    if (protocol == Protocol::Tcp) return "tcp";
    if (protocol == Protocol::Udp) return "udp";
    return "both";
}

Protocol parseProtocol(const std::string& value) {
    if (value == "tcp") return Protocol::Tcp;
    if (value == "udp") return Protocol::Udp;
    return Protocol::Both;
}

static bool validPort(int port) { return port >= 1 && port <= 65535; }

static bool validHost(const std::string& host) {
    if (host.empty() || host.size() > 253 || host == "0.0.0.0") return false;
    return std::all_of(host.begin(), host.end(), [](unsigned char c) {
        return c >= 0x80 || std::isalnum(c) || c == '.' || c == '-' || c == '_';
    });
}

// True when the rule would forward traffic back into its own listen port.
static bool forwardsToItself(const Rule& rule, const std::vector<std::string>& localIps) {
    if (rule.listenPort != rule.targetPort) return false;
    std::string host = rule.targetHost;
    std::transform(host.begin(), host.end(), host.begin(), [](unsigned char c) { return (char)std::tolower(c); });
    if (host == "localhost") host = "127.0.0.1";
    if (host == rule.listenIp) return true;
    if (rule.listenIp != "0.0.0.0") return false;
    return host.rfind("127.", 0) == 0 || std::find(localIps.begin(), localIps.end(), host) != localIps.end();
}

static bool listenPortsCollide(const Rule& a, const Rule& b) {
    if (a.listenPort != b.listenPort) return false;
    if (!((a.usesTcp() && b.usesTcp()) || (a.usesUdp() && b.usesUdp()))) return false;
    return a.listenIp == b.listenIp || a.listenIp == "0.0.0.0" || b.listenIp == "0.0.0.0";
}

ValidationError validateRule(const Rule& rule, const std::vector<Rule>& others,
                             const std::vector<std::string>& localIps) {
    if (!isIpv4(rule.listenIp)) return {"listen_ip", ""};
    if (!validPort(rule.listenPort)) return {"listen_port", ""};
    if (!validHost(rule.targetHost)) return {"target_host", ""};
    if (!validPort(rule.targetPort)) return {"target_port", ""};
    if (forwardsToItself(rule, localIps)) return {"self_loop", ""};
    if (rule.enabled) {
        for (const auto& other : others) {
            if (other.id != rule.id && other.enabled && listenPortsCollide(rule, other)) {
                return {"conflict", other.name};
            }
        }
    }
    return {};
}

// rules.tsv columns (values are URL-encoded):
//   id, enabled, protocol, name, listenIp, listenPort, targetHost, targetPort, targetAddress
// Version 1.0 wrote 13-14 columns: ..., kind, ifIndex, ifIndex, prefix, prefix, targetAddress
LoadResult loadRules(const std::filesystem::path& file) {
    LoadResult result;
    std::ifstream in(file, std::ios::binary);
    std::string line;
    int maxId = 0;
    while (std::getline(in, line)) {
        if (line.rfind("\xEF\xBB\xBF", 0) == 0) line.erase(0, 3);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;

        std::vector<std::string> columns;
        size_t start = 0;
        while (true) {
            size_t tab = line.find('\t', start);
            columns.push_back(line.substr(start, tab == std::string::npos ? tab : tab - start));
            if (tab == std::string::npos) break;
            start = tab + 1;
        }

        const bool legacy = columns.size() >= 13;
        if (columns.size() < 8 || (legacy && columns[8] == "ipshare")) {
            ++result.skipped;
            continue;
        }

        Rule rule;
        rule.id = std::atoi(columns[0].c_str());
        rule.enabled = columns[1] == "1";
        rule.protocol = parseProtocol(columns[2]);
        rule.name = urlDecode(columns[3]);
        rule.listenIp = urlDecode(columns[4]);
        rule.listenPort = std::atoi(columns[5].c_str());
        rule.targetHost = urlDecode(columns[6]);
        rule.targetPort = std::atoi(columns[7].c_str());
        const size_t addressColumn = legacy ? 13 : 8;
        if (columns.size() > addressColumn) rule.targetAddress = urlDecode(columns[addressColumn]);

        if (!isIpv4(rule.listenIp) || !validPort(rule.listenPort) ||
            !validHost(rule.targetHost) || !validPort(rule.targetPort)) {
            ++result.skipped;
            continue;
        }
        const bool duplicateId = std::any_of(result.rules.begin(), result.rules.end(),
            [&](const Rule& r) { return r.id == rule.id; });
        if (rule.id <= 0 || duplicateId) rule.id = maxId + 1;
        maxId = std::max(maxId, rule.id);
        result.rules.push_back(rule);
    }
    return result;
}

bool saveRules(const std::filesystem::path& file, const std::vector<Rule>& rules) {
    // Write a temporary file first so a crash cannot leave a half-written rules.tsv.
    std::filesystem::path temp = file;
    temp += ".tmp";
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        if (!out) return false;
        for (const auto& r : rules) {
            out << r.id << '\t' << (r.enabled ? 1 : 0) << '\t' << protocolName(r.protocol) << '\t'
                << urlEncode(r.name) << '\t' << urlEncode(r.listenIp) << '\t' << r.listenPort << '\t'
                << urlEncode(r.targetHost) << '\t' << r.targetPort << '\t' << urlEncode(r.targetAddress) << '\n';
        }
        out.flush();
        if (!out) return false;
    }
    return MoveFileExW(temp.wstring().c_str(), file.wstring().c_str(),
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
}

}  // namespace lpb
