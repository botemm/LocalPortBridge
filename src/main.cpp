#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <wrl.h>
#include <WebView2.h>

#include "resource.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;

enum class Protocol { Tcp, Udp, Both };
enum class RuleKind { Port, IpShare };

struct Rule {
    int id = 0;
    bool enabled = true;
    RuleKind kind = RuleKind::Port;
    Protocol protocol = Protocol::Tcp;
    std::string name;
    std::string listenIp = "0.0.0.0";
    int listenPort = 8554;
    std::string targetIp = "127.0.0.1";
    int targetPort = 554;
    std::string sourceText;
    int sourceIfIndex = 0;
    int targetIfIndex = 0;
    std::string sourcePrefix;
    std::string targetPrefix;
};

struct InterfaceInfo {
    std::string label;
    std::string alias;
    std::string ip;
    std::string prefix;
    int index = 0;
};

struct Runner {
    Rule rule;
    std::atomic_bool running{true};
    SOCKET tcpSocket = INVALID_SOCKET;
    SOCKET udpSocket = INVALID_SOCKET;
};

static HWND g_mainWindow = nullptr;
static ComPtr<ICoreWebView2Controller> g_webviewController;
static ComPtr<ICoreWebView2> g_webview;

static std::atomic_bool g_appRunning{true};
static SOCKET g_controlSocket = INVALID_SOCKET;
static int g_controlPort = 19188;

static std::mutex g_rulesMutex;
static std::vector<Rule> g_rules;
static int g_nextId = 1;

static std::mutex g_runtimeMutex;
static std::map<int, std::vector<std::shared_ptr<Runner>>> g_runners;
static std::map<int, std::string> g_status;

static std::wstring widen(const std::string& value) {
    if (value.empty()) return L"";
    int size = MultiByteToWideChar(CP_UTF8, 0, value.data(), (int)value.size(), nullptr, 0);
    std::wstring out(size, 0);
    MultiByteToWideChar(CP_UTF8, 0, value.data(), (int)value.size(), out.data(), size);
    return out;
}

static std::string narrow(const std::wstring& value) {
    if (value.empty()) return "";
    int size = WideCharToMultiByte(CP_UTF8, 0, value.data(), (int)value.size(), nullptr, 0, nullptr, nullptr);
    std::string out(size, 0);
    WideCharToMultiByte(CP_UTF8, 0, value.data(), (int)value.size(), out.data(), size, nullptr, nullptr);
    return out;
}

static fs::path exeDir() {
    wchar_t buffer[MAX_PATH]{};
    GetModuleFileNameW(nullptr, buffer, MAX_PATH);
    return fs::path(buffer).parent_path();
}

static std::string jsonEscape(const std::string& s) {
    std::string out;
    for (char c : s) {
        if (c == '\\') out += "\\\\";
        else if (c == '"') out += "\\\"";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else out += c;
    }
    return out;
}

static std::string urlEncode(const std::string& s) {
    const char* hex = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : s) {
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == ':') out += (char)c;
        else {
            out += '%';
            out += hex[c >> 4];
            out += hex[c & 15];
        }
    }
    return out;
}

static std::string urlDecode(const std::string& s) {
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size()) {
            char h[3] = {s[i + 1], s[i + 2], 0};
            out += (char)strtol(h, nullptr, 16);
            i += 2;
        } else if (s[i] == '+') out += ' ';
        else out += s[i];
    }
    return out;
}

static std::string protocolText(Protocol protocol) {
    if (protocol == Protocol::Tcp) return "tcp";
    if (protocol == Protocol::Udp) return "udp";
    return "both";
}

static Protocol parseProtocol(const std::string& value) {
    std::string v = value;
    std::transform(v.begin(), v.end(), v.begin(), ::tolower);
    if (v == "udp") return Protocol::Udp;
    if (v == "both") return Protocol::Both;
    return Protocol::Tcp;
}

static std::string kindText(RuleKind kind) {
    return kind == RuleKind::IpShare ? "ipshare" : "port";
}

static RuleKind parseKind(const std::string& value) {
    std::string v = value;
    std::transform(v.begin(), v.end(), v.begin(), ::tolower);
    return v == "ipshare" ? RuleKind::IpShare : RuleKind::Port;
}

static std::string fieldEscape(const std::string& value) {
    return urlEncode(value);
}

static std::string fieldUnescape(const std::string& value) {
    return urlDecode(value);
}

static void saveRules() {
    std::vector<Rule> rules;
    {
        std::lock_guard<std::mutex> lock(g_rulesMutex);
        rules = g_rules;
    }

    std::ofstream out(exeDir() / "rules.tsv", std::ios::binary);
    for (const auto& r : rules) {
        out << r.id << "\t" << (r.enabled ? 1 : 0) << "\t" << protocolText(r.protocol) << "\t"
            << fieldEscape(r.name) << "\t" << fieldEscape(r.listenIp) << "\t" << r.listenPort << "\t"
            << fieldEscape(r.targetIp) << "\t" << r.targetPort << "\t"
            << kindText(r.kind) << "\t" << r.sourceIfIndex << "\t" << r.targetIfIndex << "\t"
            << fieldEscape(r.sourcePrefix) << "\t" << fieldEscape(r.targetPrefix) << "\t"
            << fieldEscape(r.sourceText) << "\n";
    }
}

static void loadRules() {
    std::ifstream in(exeDir() / "rules.tsv", std::ios::binary);
    std::string line;
    int maxId = 0;
    while (std::getline(in, line)) {
        if (line.size() >= 3 &&
            (unsigned char)line[0] == 0xEF &&
            (unsigned char)line[1] == 0xBB &&
            (unsigned char)line[2] == 0xBF) {
            line.erase(0, 3);
        }
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;

        std::vector<std::string> parts;
        std::stringstream ss(line);
        std::string part;
        while (std::getline(ss, part, '\t')) parts.push_back(part);
        if (parts.size() < 8) continue;

        Rule r;
        r.id = atoi(parts[0].c_str());
        r.enabled = parts[1] == "1";
        r.protocol = parseProtocol(parts[2]);
        r.name = fieldUnescape(parts[3]);
        r.listenIp = fieldUnescape(parts[4]);
        r.listenPort = atoi(parts[5].c_str());
        r.targetIp = fieldUnescape(parts[6]);
        r.targetPort = atoi(parts[7].c_str());
        if (parts.size() >= 13) {
            r.kind = parseKind(parts[8]);
            r.sourceIfIndex = atoi(parts[9].c_str());
            r.targetIfIndex = atoi(parts[10].c_str());
            r.sourcePrefix = fieldUnescape(parts[11]);
            r.targetPrefix = fieldUnescape(parts[12]);
            if (parts.size() >= 14) r.sourceText = fieldUnescape(parts[13]);
        }
        bool validPortRule = r.kind == RuleKind::Port && r.listenPort > 0 && r.targetPort > 0 && !r.targetIp.empty();
        bool validIpRule = r.kind == RuleKind::IpShare && r.sourceIfIndex > 0 && r.targetIfIndex > 0 && !r.sourcePrefix.empty() && !r.targetPrefix.empty();
        if (validPortRule || validIpRule) {
            g_rules.push_back(r);
            maxId = std::max(maxId, r.id);
        }
    }
    g_nextId = maxId + 1;
}

static std::string getJsonString(const std::string& body, const std::string& key, const std::string& fallback = "") {
    std::string needle = "\"" + key + "\"";
    auto p = body.find(needle);
    if (p == std::string::npos) return fallback;
    p = body.find(':', p);
    p = body.find('"', p);
    if (p == std::string::npos) return fallback;
    ++p;
    std::string out;
    bool esc = false;
    for (; p < body.size(); ++p) {
        char c = body[p];
        if (esc) { out += c; esc = false; continue; }
        if (c == '\\') { esc = true; continue; }
        if (c == '"') break;
        out += c;
    }
    return out;
}

static int getJsonInt(const std::string& body, const std::string& key, int fallback = 0) {
    auto p = body.find("\"" + key + "\"");
    if (p == std::string::npos) return fallback;
    p = body.find(':', p);
    if (p == std::string::npos) return fallback;
    return atoi(body.c_str() + p + 1);
}

static bool getJsonBool(const std::string& body, const std::string& key, bool fallback = false) {
    auto p = body.find("\"" + key + "\"");
    if (p == std::string::npos) return fallback;
    p = body.find(':', p);
    if (p == std::string::npos) return fallback;
    auto v = body.substr(p + 1, 8);
    return v.find("true") != std::string::npos || v.find('1') != std::string::npos;
}

static std::string queryValue(const std::string& path, const std::string& key) {
    auto q = path.find('?');
    if (q == std::string::npos) return "";
    std::string qs = path.substr(q + 1);
    std::string needle = key + "=";
    auto p = qs.find(needle);
    if (p == std::string::npos) return "";
    p += needle.size();
    auto e = qs.find('&', p);
    return urlDecode(qs.substr(p, e == std::string::npos ? e : e - p));
}

static uint32_t ipv4ToHost(const std::string& ip) {
    in_addr addr{};
    if (inet_pton(AF_INET, ip.c_str(), &addr) != 1) return 0;
    return ntohl(addr.s_addr);
}

static std::string hostToIpv4(uint32_t value) {
    in_addr addr{};
    addr.s_addr = htonl(value);
    char buffer[INET_ADDRSTRLEN]{};
    inet_ntop(AF_INET, &addr, buffer, sizeof(buffer));
    return buffer;
}

static std::string networkPrefix(const std::string& ip, int prefixLength) {
    if (prefixLength < 0 || prefixLength > 32) return "";
    uint32_t value = ipv4ToHost(ip);
    uint32_t mask = prefixLength == 0 ? 0 : (0xFFFFFFFFu << (32 - prefixLength));
    return hostToIpv4(value & mask) + "/" + std::to_string(prefixLength);
}

static std::vector<InterfaceInfo> localInterfaces() {
    std::vector<InterfaceInfo> result;
    result.push_back({"All interfaces", "All interfaces", "0.0.0.0", "0.0.0.0/0", 0});

    ULONG size = 15000;
    std::vector<unsigned char> buffer(size);
    auto* addresses = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data());
    ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    if (GetAdaptersAddresses(AF_INET, flags, nullptr, addresses, &size) == ERROR_BUFFER_OVERFLOW) {
        buffer.resize(size);
        addresses = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data());
    }

    if (GetAdaptersAddresses(AF_INET, flags, nullptr, addresses, &size) != NO_ERROR) return result;

    for (auto* adapter = addresses; adapter; adapter = adapter->Next) {
        if (adapter->OperStatus != IfOperStatusUp) continue;
        for (auto* ua = adapter->FirstUnicastAddress; ua; ua = ua->Next) {
            if (!ua->Address.lpSockaddr || ua->Address.lpSockaddr->sa_family != AF_INET) continue;
            auto* sin = reinterpret_cast<sockaddr_in*>(ua->Address.lpSockaddr);
            char ip[INET_ADDRSTRLEN]{};
            inet_ntop(AF_INET, &sin->sin_addr, ip, sizeof(ip));
            std::string ipText = ip;
            if (ipText.rfind("169.254.", 0) == 0) continue;
            std::string name = narrow(adapter->FriendlyName ? adapter->FriendlyName : L"Interface");
            std::string label = name + " - " + ipText;
            std::string prefix = networkPrefix(ipText, (int)ua->OnLinkPrefixLength);
            bool exists = false;
            for (const auto& item : result) if (item.ip == ipText) exists = true;
            if (!exists) result.push_back({label, name, ipText, prefix, (int)adapter->IfIndex});
        }
    }
    return result;
}

static SOCKET makeTcpListenSocket(const std::string& bindIp, int port, std::string& error) {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) {
        error = "socket() failed: " + std::to_string(WSAGetLastError());
        return INVALID_SOCKET;
    }

    BOOL yes = TRUE;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&yes), sizeof(yes));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons((u_short)port);
    if (inet_pton(AF_INET, bindIp.c_str(), &addr.sin_addr) != 1) {
        error = "Invalid listen IP";
        closesocket(s);
        return INVALID_SOCKET;
    }

    if (bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
        error = "TCP bind failed: " + std::to_string(WSAGetLastError());
        closesocket(s);
        return INVALID_SOCKET;
    }

    if (listen(s, SOMAXCONN) == SOCKET_ERROR) {
        error = "TCP listen failed: " + std::to_string(WSAGetLastError());
        closesocket(s);
        return INVALID_SOCKET;
    }
    return s;
}

static SOCKET makeUdpSocket(const std::string& bindIp, int port, std::string& error) {
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) {
        error = "socket() failed: " + std::to_string(WSAGetLastError());
        return INVALID_SOCKET;
    }

    BOOL yes = TRUE;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&yes), sizeof(yes));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons((u_short)port);
    if (inet_pton(AF_INET, bindIp.c_str(), &addr.sin_addr) != 1) {
        error = "Invalid listen IP";
        closesocket(s);
        return INVALID_SOCKET;
    }

    if (bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
        error = "UDP bind failed: " + std::to_string(WSAGetLastError());
        closesocket(s);
        return INVALID_SOCKET;
    }
    return s;
}

static bool resolveTarget(const std::string& ip, int port, sockaddr_in& out, std::string& error) {
    out = {};
    out.sin_family = AF_INET;
    out.sin_port = htons((u_short)port);
    if (inet_pton(AF_INET, ip.c_str(), &out.sin_addr) == 1) return true;

    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* result = nullptr;
    if (getaddrinfo(ip.c_str(), nullptr, &hints, &result) != 0 || !result) {
        error = "Target host cannot be resolved";
        return false;
    }
    out.sin_addr = reinterpret_cast<sockaddr_in*>(result->ai_addr)->sin_addr;
    freeaddrinfo(result);
    return true;
}

static bool isAdmin() {
    BOOL isMember = FALSE;
    PSID adminGroup = nullptr;
    SID_IDENTIFIER_AUTHORITY ntAuthority = SECURITY_NT_AUTHORITY;
    if (AllocateAndInitializeSid(&ntAuthority, 2, SECURITY_BUILTIN_DOMAIN_RID,
        DOMAIN_ALIAS_RID_ADMINS, 0, 0, 0, 0, 0, 0, &adminGroup)) {
        CheckTokenMembership(nullptr, adminGroup, &isMember);
        FreeSid(adminGroup);
    }
    return isMember == TRUE;
}

static std::string sanitizeName(const std::string& value) {
    std::string out;
    for (char c : value) {
        if (isalnum((unsigned char)c)) out += c;
        else out += '_';
    }
    return out;
}

static bool isPrefixText(const std::string& value) {
    if (value.empty()) return false;
    for (char c : value) {
        if (!(isdigit((unsigned char)c) || c == '.' || c == '/')) return false;
    }
    auto slash = value.find('/');
    if (slash == std::string::npos) return false;
    int prefix = atoi(value.c_str() + slash + 1);
    return prefix >= 0 && prefix <= 32;
}

static bool runPowerShellScript(const std::string& script, std::string& output) {
    fs::path scriptPath = exeDir() / ("router_apply_" + std::to_string(GetCurrentProcessId()) + ".ps1");
    {
        std::ofstream out(scriptPath, std::ios::binary);
        out << script;
    }

    std::wstring command = L"powershell.exe -NoProfile -ExecutionPolicy Bypass -File \"" + scriptPath.wstring() + L"\" 2>&1";
    FILE* pipe = _wpopen(command.c_str(), L"r");
    if (!pipe) {
        output = "Failed to start PowerShell.";
        std::error_code ec;
        fs::remove(scriptPath, ec);
        return false;
    }

    wchar_t buffer[512];
    std::wstring wout;
    while (fgetws(buffer, 512, pipe)) wout += buffer;
    int code = _pclose(pipe);

    std::error_code ec;
    fs::remove(scriptPath, ec);
    output = narrow(wout);
    if (code != 0 && output.empty()) output = "PowerShell exited with code " + std::to_string(code);
    return code == 0;
}

static std::string natNameForPrefix(const std::string& sourcePrefix) {
    return "ShiRouter_" + sanitizeName(sourcePrefix);
}

static bool applyIpShareSystemRule(const Rule& rule, std::string& status) {
    if (!isAdmin()) {
        status = "administrator rights required";
        return false;
    }
    if (!isPrefixText(rule.sourcePrefix) || !isPrefixText(rule.targetPrefix)) {
        status = "invalid prefix";
        return false;
    }

    std::string natName = natNameForPrefix(rule.sourcePrefix);
    std::ostringstream ps;
    ps << "$ErrorActionPreference='Stop'\n";
    ps << "Set-ItemProperty -Path 'HKLM:\\SYSTEM\\CurrentControlSet\\Services\\Tcpip\\Parameters' -Name IPEnableRouter -Value 1\n";
    ps << "Set-NetIPInterface -InterfaceIndex " << rule.sourceIfIndex << " -Forwarding Enabled\n";
    ps << "Set-NetIPInterface -InterfaceIndex " << rule.targetIfIndex << " -Forwarding Enabled\n";
    ps << "$name='" << natName << "'\n";
    ps << "$prefix='" << rule.sourcePrefix << "'\n";
    ps << "$existing=Get-NetNat -Name $name -ErrorAction SilentlyContinue\n";
    ps << "if(-not $existing){ New-NetNat -Name $name -InternalIPInterfaceAddressPrefix $prefix | Out-Null }\n";
    ps << "'OK'\n";

    std::string output;
    bool ok = runPowerShellScript(ps.str(), output);
    status = ok ? "running" : output;
    return ok;
}

static bool anyOtherEnabledIpShareUsesPrefix(int ignoredId, const std::string& sourcePrefix) {
    std::lock_guard<std::mutex> lock(g_rulesMutex);
    for (const auto& r : g_rules) {
        if (r.id != ignoredId && r.enabled && r.kind == RuleKind::IpShare && r.sourcePrefix == sourcePrefix) return true;
    }
    return false;
}

static void removeIpShareNatIfUnused(const Rule& rule) {
    if (!isAdmin() || rule.sourcePrefix.empty()) return;
    if (anyOtherEnabledIpShareUsesPrefix(rule.id, rule.sourcePrefix)) return;

    std::string natName = natNameForPrefix(rule.sourcePrefix);
    std::ostringstream ps;
    ps << "$ErrorActionPreference='SilentlyContinue'\n";
    ps << "Remove-NetNat -Name '" << natName << "' -Confirm:$false\n";
    std::string output;
    runPowerShellScript(ps.str(), output);
}

static void sendAllSocket(SOCKET s, const char* data, int len) {
    while (len > 0) {
        int sent = send(s, data, len, 0);
        if (sent <= 0) return;
        data += sent;
        len -= sent;
    }
}

static void tcpPipe(SOCKET a, SOCKET b) {
    char buffer[65536];
    while (g_appRunning) {
        fd_set readSet;
        FD_ZERO(&readSet);
        FD_SET(a, &readSet);
        FD_SET(b, &readSet);
        timeval tv{1, 0};
        int result = select(0, &readSet, nullptr, nullptr, &tv);
        if (result <= 0) continue;

        if (FD_ISSET(a, &readSet)) {
            int n = recv(a, buffer, sizeof(buffer), 0);
            if (n <= 0) break;
            sendAllSocket(b, buffer, n);
        }
        if (FD_ISSET(b, &readSet)) {
            int n = recv(b, buffer, sizeof(buffer), 0);
            if (n <= 0) break;
            sendAllSocket(a, buffer, n);
        }
    }
    shutdown(a, SD_BOTH);
    shutdown(b, SD_BOTH);
    closesocket(a);
    closesocket(b);
}

static void tcpForwarder(std::shared_ptr<Runner> runner) {
    sockaddr_in target{};
    std::string error;
    if (!resolveTarget(runner->rule.targetIp, runner->rule.targetPort, target, error)) {
        std::lock_guard<std::mutex> lock(g_runtimeMutex);
        g_status[runner->rule.id] = error;
        return;
    }

    while (g_appRunning && runner->running) {
        fd_set readSet;
        FD_ZERO(&readSet);
        FD_SET(runner->tcpSocket, &readSet);
        timeval tv{1, 0};
        int ready = select(0, &readSet, nullptr, nullptr, &tv);
        if (ready <= 0) continue;

        SOCKET client = accept(runner->tcpSocket, nullptr, nullptr);
        if (client == INVALID_SOCKET) continue;

        SOCKET upstream = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (upstream == INVALID_SOCKET) {
            closesocket(client);
            continue;
        }
        if (connect(upstream, reinterpret_cast<sockaddr*>(&target), sizeof(target)) == SOCKET_ERROR) {
            closesocket(client);
            closesocket(upstream);
            continue;
        }
        std::thread(tcpPipe, client, upstream).detach();
    }
}

static bool sameEndpoint(const sockaddr_in& a, const sockaddr_in& b) {
    return a.sin_addr.s_addr == b.sin_addr.s_addr && a.sin_port == b.sin_port;
}

static void udpForwarder(std::shared_ptr<Runner> runner) {
    sockaddr_in target{};
    std::string error;
    if (!resolveTarget(runner->rule.targetIp, runner->rule.targetPort, target, error)) {
        std::lock_guard<std::mutex> lock(g_runtimeMutex);
        g_status[runner->rule.id] = error;
        return;
    }

    char buffer[65536];
    sockaddr_in lastClient{};
    bool hasClient = false;

    while (g_appRunning && runner->running) {
        fd_set readSet;
        FD_ZERO(&readSet);
        FD_SET(runner->udpSocket, &readSet);
        timeval tv{1, 0};
        int ready = select(0, &readSet, nullptr, nullptr, &tv);
        if (ready <= 0) continue;

        sockaddr_in from{};
        int fromLen = sizeof(from);
        int n = recvfrom(runner->udpSocket, buffer, sizeof(buffer), 0, reinterpret_cast<sockaddr*>(&from), &fromLen);
        if (n <= 0) continue;

        if (sameEndpoint(from, target)) {
            if (hasClient) {
                sendto(runner->udpSocket, buffer, n, 0, reinterpret_cast<sockaddr*>(&lastClient), sizeof(lastClient));
            }
        } else {
            lastClient = from;
            hasClient = true;
            sendto(runner->udpSocket, buffer, n, 0, reinterpret_cast<sockaddr*>(&target), sizeof(target));
        }
    }
}

static void stopRunner(const std::shared_ptr<Runner>& runner) {
    runner->running = false;
    if (runner->tcpSocket != INVALID_SOCKET) {
        closesocket(runner->tcpSocket);
        runner->tcpSocket = INVALID_SOCKET;
    }
    if (runner->udpSocket != INVALID_SOCKET) {
        closesocket(runner->udpSocket);
        runner->udpSocket = INVALID_SOCKET;
    }
}

static bool startSingleProtocol(const Rule& baseRule, Protocol protocol, std::vector<std::shared_ptr<Runner>>& out, std::string& error) {
    auto runner = std::make_shared<Runner>();
    runner->rule = baseRule;
    runner->rule.protocol = protocol;

    if (protocol == Protocol::Tcp) {
        runner->tcpSocket = makeTcpListenSocket(baseRule.listenIp, baseRule.listenPort, error);
        if (runner->tcpSocket == INVALID_SOCKET) return false;
        std::thread(tcpForwarder, runner).detach();
    } else {
        runner->udpSocket = makeUdpSocket(baseRule.listenIp, baseRule.listenPort, error);
        if (runner->udpSocket == INVALID_SOCKET) return false;
        std::thread(udpForwarder, runner).detach();
    }

    out.push_back(runner);
    return true;
}

static void stopRuleLocked(int id) {
    auto it = g_runners.find(id);
    if (it != g_runners.end()) {
        for (auto& runner : it->second) stopRunner(runner);
        g_runners.erase(it);
    }
    g_status[id] = "stopped";
}

static void startRuleLocked(const Rule& rule) {
    stopRuleLocked(rule.id);
    if (!rule.enabled) {
        g_status[rule.id] = "disabled";
        return;
    }

    if (rule.kind == RuleKind::IpShare) {
        std::string status;
        applyIpShareSystemRule(rule, status);
        g_status[rule.id] = status;
        return;
    }

    std::vector<std::shared_ptr<Runner>> runners;
    std::string error;
    bool ok = true;
    if (rule.protocol == Protocol::Both) {
        ok = startSingleProtocol(rule, Protocol::Tcp, runners, error);
        if (ok) ok = startSingleProtocol(rule, Protocol::Udp, runners, error);
    } else {
        ok = startSingleProtocol(rule, rule.protocol, runners, error);
    }

    if (!ok) {
        for (auto& runner : runners) stopRunner(runner);
        g_status[rule.id] = error.empty() ? "failed" : error;
        return;
    }

    g_runners[rule.id] = runners;
    g_status[rule.id] = "running";
}

static void applyRule(int id) {
    Rule found;
    bool exists = false;
    {
        std::lock_guard<std::mutex> lock(g_rulesMutex);
        for (const auto& r : g_rules) {
            if (r.id == id) {
                found = r;
                exists = true;
                break;
            }
        }
    }

    std::lock_guard<std::mutex> runtimeLock(g_runtimeMutex);
    if (exists) startRuleLocked(found);
    else stopRuleLocked(id);
}

static void applyAllRules() {
    std::vector<Rule> rules;
    {
        std::lock_guard<std::mutex> lock(g_rulesMutex);
        rules = g_rules;
    }
    std::lock_guard<std::mutex> runtimeLock(g_runtimeMutex);
    for (auto& pair : g_runners) for (auto& runner : pair.second) stopRunner(runner);
    g_runners.clear();
    for (const auto& rule : rules) startRuleLocked(rule);
}

static void stopAllRules() {
    std::lock_guard<std::mutex> runtimeLock(g_runtimeMutex);
    for (auto& pair : g_runners) for (auto& runner : pair.second) stopRunner(runner);
    g_runners.clear();
}

static std::string rulesJson() {
    std::vector<Rule> rules;
    {
        std::lock_guard<std::mutex> lock(g_rulesMutex);
        rules = g_rules;
    }

    std::map<int, std::string> status;
    {
        std::lock_guard<std::mutex> lock(g_runtimeMutex);
        status = g_status;
    }

    std::ostringstream ss;
    ss << "[";
    for (size_t i = 0; i < rules.size(); ++i) {
        const auto& r = rules[i];
        if (i) ss << ",";
        std::string st = status.count(r.id) ? status[r.id] : "unknown";
        ss << "{\"id\":" << r.id << ",\"enabled\":" << (r.enabled ? "true" : "false") << ",";
        ss << "\"kind\":\"" << kindText(r.kind) << "\",";
        ss << "\"protocol\":\"" << protocolText(r.protocol) << "\",";
        ss << "\"name\":\"" << jsonEscape(r.name) << "\",";
        ss << "\"listenIp\":\"" << jsonEscape(r.listenIp) << "\",\"listenPort\":" << r.listenPort << ",";
        ss << "\"targetIp\":\"" << jsonEscape(r.targetIp) << "\",\"targetPort\":" << r.targetPort << ",";
        ss << "\"sourceText\":\"" << jsonEscape(r.sourceText) << "\",";
        ss << "\"sourceIfIndex\":" << r.sourceIfIndex << ",\"targetIfIndex\":" << r.targetIfIndex << ",";
        ss << "\"sourcePrefix\":\"" << jsonEscape(r.sourcePrefix) << "\",";
        ss << "\"targetPrefix\":\"" << jsonEscape(r.targetPrefix) << "\",";
        ss << "\"status\":\"" << jsonEscape(st) << "\"}";
    }
    ss << "]";
    return ss.str();
}

static std::string interfacesJson() {
    auto interfaces = localInterfaces();
    std::ostringstream ss;
    ss << "[";
    for (size_t i = 0; i < interfaces.size(); ++i) {
        if (i) ss << ",";
        ss << "{\"label\":\"" << jsonEscape(interfaces[i].label) << "\",";
        ss << "\"alias\":\"" << jsonEscape(interfaces[i].alias) << "\",";
        ss << "\"ip\":\"" << jsonEscape(interfaces[i].ip) << "\",";
        ss << "\"prefix\":\"" << jsonEscape(interfaces[i].prefix) << "\",";
        ss << "\"index\":" << interfaces[i].index << "}";
    }
    ss << "]";
    return ss.str();
}

static std::string adminHtml() {
    return R"HTML(<!doctype html><html lang="uk"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Router</title>
<style>
:root{color-scheme:dark;--bg:#0f141a;--panel:#171e26;--panel2:#111820;--line:#2a3441;--text:#edf3f8;--muted:#9eabb9;--accent:#42d392;--bad:#ff6b6b;--soft:#0d1218}
*{box-sizing:border-box}body{margin:0;background:var(--bg);font:14px/1.45 Segoe UI,Arial,sans-serif;color:var(--text)}
.app{display:grid;grid-template-columns:430px 1fr;min-height:100vh}.side{padding:22px;border-right:1px solid var(--line);background:var(--panel2)}
h1{margin:0 0 14px;font-size:26px}.card{background:var(--panel);border:1px solid var(--line);border-radius:8px;padding:14px;margin-bottom:14px}
label{display:block;color:var(--muted);font-size:12px;margin:10px 0 5px}input,select{width:100%;background:var(--soft);color:var(--text);border:1px solid var(--line);border-radius:6px;padding:9px}
button{border:0;border-radius:6px;padding:9px 12px;font-weight:700;cursor:pointer;background:var(--accent);color:#06120c}button.secondary{background:#263241;color:var(--text)}button.danger{background:var(--bad);color:#210808}
.main{padding:22px}.grid2{display:grid;grid-template-columns:1fr 1fr;gap:10px}.row{display:flex;gap:8px;flex-wrap:wrap}.rule{display:grid;grid-template-columns:1fr auto;gap:10px;align-items:center;border-bottom:1px solid var(--line);padding:12px 0}
.route{color:var(--muted);word-break:break-all}.badge{display:inline-flex;border:1px solid var(--line);border-radius:999px;padding:3px 8px;color:var(--muted);margin-right:6px}.ok{color:#88efb9}.err{color:var(--bad)}.muted{color:var(--muted)}
.top{display:flex;align-items:center;justify-content:space-between;gap:12px}.small{font-size:12px}.hint{background:#111923;border:1px dashed var(--line);border-radius:8px;padding:10px;margin-top:10px}code{color:#9fe8c0}.mono{font-family:Consolas,monospace}
.lang{display:grid;grid-template-columns:1fr 1fr;gap:8px;margin:10px 0}.lang button{background:#263241;color:var(--text);padding:7px 10px}.lang button.active{background:var(--accent);color:#06120c}
.guide[hidden]{display:none}.guide p{margin:10px 0}.guide ul{margin:10px 0 0 18px;padding:0}.guide li{margin:6px 0;color:var(--muted)}
</style></head><body><div class="app"><aside class="side">
<h1>Router</h1>
<div class="card">
<label>Назва правила</label><input id="name" placeholder="Камера 1">
<label>Що розшарити</label><input id="sourceText" placeholder="rtsp://user:pass@192.168.1.10:554/stream або 192.168.15.10:8080" oninput="updatePreview()">
<div class="hint small muted" id="parsedInfo">Встав адресу сервісу. Я сам витягну IP і порт.</div>
<label>Куди видати</label><select id="listenIp" onchange="updatePreview()"></select>
<label>Порт на цьому комп'ютері</label><input id="listenPort" type="number" min="1" max="65535" placeholder="8551" oninput="updatePreview()">
<div class="hint small" id="publicPreview"></div>
<p class="row"><button onclick="saveRule()" id="saveBtn">Додати правило</button><button class="secondary" onclick="clearForm()">Очистити</button></p>
<div id="msg" class="muted"></div></div>
<div class="card"><b>Інструкція</b>
<div class="lang"><button id="langUk" class="active" onclick="setGuideLang('uk')">Українською</button><button id="langEn" onclick="setGuideLang('en')">English</button></div>
<div id="guideUk" class="guide">
<p class="muted small">Router - зручний інструмент для роботи з тунелями, наприклад ZeroTier, WireGuard або іншими VPN. Якщо вдома чи на об'єкті є локальні пристрої в одній мережі, ця програма може видати конкретний сервіс у тунель, щоб до нього зайти з іншого комп'ютера.</p>
<p class="muted small"><b>Що розшарити</b> - встав адресу сервісу, яку цей ноутбук уже бачить. Наприклад:<br><code>rtsp://user:pass@192.168.1.10:554/stream</code></p>
<p class="muted small"><b>Куди видати</b> - вибери IP цього ноутбука в тунелі або потрібному інтерфейсі. Наприклад ZeroTier/WireGuard IP, через який інший пристрій буде підключатися.</p>
<p class="muted small"><b>Порт на цьому комп'ютері</b> - вкажи вільний порт, на якому сервіс буде доступний для інших пристроїв. Наприклад <code>8551</code> або <code>8552</code>.</p>
<ul class="small">
<li>Можна розшарити локальну камеру, веб-панель, RTSP-потік, TCP/UDP-сервіс або програму, яка підняла повністю локальний сервер.</li>
<li>Програма слухає TCP і UDP на одному вибраному порту та перенаправляє трафік на оригінальний IP:port.</li>
<li>Для RTSP найнадійніше в плеєрі вмикати <code>RTSP over TCP</code>.</li>
</ul>
</div>
<div id="guideEn" class="guide" hidden>
<p class="muted small">Router is a handy tool for tunnel-based setups such as ZeroTier, WireGuard, or other VPN links. If you have local devices at home or on site, the app can expose one selected service into the tunnel so another computer can reach it.</p>
<p class="muted small"><b>Source</b> - paste the original service address that this laptop can already reach. Example:<br><code>rtsp://user:pass@192.168.1.10:554/stream</code></p>
<p class="muted small"><b>Listen IP</b> - choose this laptop's tunnel/interface IP. For example, a ZeroTier or WireGuard IP that another device will connect to.</p>
<p class="muted small"><b>Local port</b> - choose a free port that will be opened on this computer. Example: <code>8551</code> or <code>8552</code>.</p>
<ul class="small">
<li>You can share a local camera, web panel, RTSP stream, TCP/UDP service, or an app that starts a local-only server.</li>
<li>The app listens on TCP and UDP on the selected port and forwards traffic to the original IP:port.</li>
<li>For RTSP, enabling <code>RTSP over TCP</code> in the player is usually the most reliable option.</li>
</ul>
</div></div>
</aside><main class="main"><div class="top"><div><h1>Правила переадресації</h1><div class="muted" id="summary"></div></div><div class="row"><button class="secondary" onclick="boot()">Оновити</button><button class="danger" onclick="stopAll()">Зупинити всі</button></div></div>
<div class="card" id="rules"></div></main></div>
<script>
let state={rules:[],interfaces:[],editId:0};
async function api(p,o){let r=await fetch(p,o);return await r.json()}
function setGuideLang(lang){guideUk.hidden=lang!=='uk';guideEn.hidden=lang!=='en';langUk.classList.toggle('active',lang==='uk');langEn.classList.toggle('active',lang==='en')}
function esc(s){return String(s??'').replace(/[&<>"']/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;',"'":'&#39;'}[c]))}
function defaultPort(proto){proto=(proto||'').toLowerCase();return {rtsp:554,http:80,https:443,ftp:21}[proto]||0}
function parseSource(){let raw=sourceText.value.trim();if(!raw)return {ok:false,error:'Встав адресу, яку треба розшарити.'};try{if(raw.includes('://')){let u=new URL(raw);let port=+(u.port||defaultPort(u.protocol.replace(':','')));if(!u.hostname||!port)return {ok:false,error:'У цій адресі не бачу IP/хост або порт.'};return {ok:true,raw,host:u.hostname,port,kind:'url',url:u}}let m=raw.match(/^(.+):(\d+)$/);if(m)return {ok:true,raw,host:m[1].replace(/^\[|\]$/g,''),port:+m[2],kind:'hostport'};return {ok:false,error:'Введи повну адресу або формат IP:порт.'}}catch(e){return {ok:false,error:'Не вдалося розібрати адресу.'}}
function publicAddress(r){let base=r.sourceText||`${r.targetIp}:${r.targetPort}`;try{if(base.includes('://')){let u=new URL(base);u.hostname=r.listenIp;u.port=r.listenPort;return u.toString()}return `${r.listenIp}:${r.listenPort}`}catch(e){return `${r.listenIp}:${r.listenPort}`}}
function fillInterfaces(){listenIp.innerHTML=state.interfaces.filter(x=>x.ip!=='0.0.0.0').map(x=>`<option value="${esc(x.ip)}">${esc(x.label)}</option>`).join('')+state.interfaces.filter(x=>x.ip==='0.0.0.0').map(x=>`<option value="${esc(x.ip)}">${esc(x.label)}</option>`).join('')}
function statusText(s){return ({running:'працює',stopped:'зупинено',disabled:'вимкнено',unknown:'невідомо'}[s]||s)}
function updatePreview(){let p=parseSource();if(!p.ok){parsedInfo.textContent=p.error;publicPreview.innerHTML='';return p}parsedInfo.innerHTML=`Буде прокинуто: <code>${esc(p.host)}:${p.port}</code>`;let ip=listenIp.value||'IP_НОУТБУКА';let port=listenPort.value||'ПОРТ';let preview={sourceText:p.raw,listenIp:ip,listenPort:port,targetIp:p.host,targetPort:p.port};publicPreview.innerHTML=`Нова адреса буде:<br><code>${esc(publicAddress(preview))}</code>`;return p}
function clearForm(){state.editId=0;name.value='';sourceText.value='';listenPort.value='8551';saveBtn.textContent='Додати правило';msg.textContent='';if(listenIp.options.length)listenIp.selectedIndex=0;updatePreview()}
async function boot(){let s=await api('/api/status');state.rules=s.rules.filter(r=>r.kind!=='ipshare');state.interfaces=s.interfaces;fillInterfaces();renderRules();if(!state.editId)clearForm()}
function renderRules(){let running=state.rules.filter(r=>r.status==='running').length;summary.textContent=`Правил: ${state.rules.length}, працює: ${running}`;rules.innerHTML=state.rules.map(r=>{let ok=r.status==='running';let disabled=!r.enabled;let pub=publicAddress(r);let src=r.sourceText||`${r.targetIp}:${r.targetPort}`;return `<div class="rule"><div><b>${esc(r.name||('Правило '+r.id))}</b><div class="route"><span class="badge">TCP/UDP</span><span class="badge ${ok?'ok':(disabled?'':'err')}">${esc(statusText(r.status))}</span><span class="mono">${esc(src)}</span><br>видано як: <span class="mono">${esc(pub)}</span></div></div><div class="row"><button class="secondary" onclick="editRule(${r.id})">Редагувати</button><button class="secondary" onclick="toggleRule(${r.id})">${r.enabled?'Вимкнути':'Увімкнути'}</button><button class="danger" onclick="deleteRule(${r.id})">Видалити</button></div></div>`}).join('')||'<span class="muted">Правил ще немає.</span>'}
function editRule(id){let r=state.rules.find(x=>x.id===id);if(!r)return;state.editId=id;name.value=r.name;sourceText.value=r.sourceText||`${r.targetIp}:${r.targetPort}`;listenIp.value=r.listenIp;listenPort.value=r.listenPort;saveBtn.textContent='Зберегти правило';updatePreview()}
async function saveRule(){let p=updatePreview();if(!p.ok){msg.textContent=p.error;return}let body=JSON.stringify({id:state.editId,kind:'port',name:name.value,sourceText:p.raw,protocol:'both',listenIp:listenIp.value,listenPort:+listenPort.value,targetIp:p.host,targetPort:p.port,enabled:true});let r=await api(state.editId?'/api/rules/update':'/api/rules/add',{method:'POST',body});msg.textContent=r.ok?'Застосовано.':r.error;if(r.ok){state.editId=0;boot()}}
async function toggleRule(id){await api('/api/rules/toggle?id='+id,{method:'POST'});boot()}
async function deleteRule(id){if(confirm('Видалити це правило?')){await api('/api/rules/delete?id='+id,{method:'POST'});boot()}}
async function stopAll(){await api('/api/rules/stop-all',{method:'POST'});boot()}
boot();
</script></body></html>)HTML";
}
static void sendAll(SOCKET s, const std::string& data) {
    const char* p = data.data();
    int left = (int)data.size();
    while (left > 0) {
        int sent = send(s, p, left, 0);
        if (sent <= 0) return;
        p += sent;
        left -= sent;
    }
}

static void httpResponse(SOCKET client, int code, const std::string& type, const std::string& body) {
    std::string text = code == 200 ? "OK" : code == 201 ? "Created" : code == 400 ? "Bad Request" : code == 404 ? "Not Found" : "Server Error";
    std::ostringstream h;
    h << "HTTP/1.1 " << code << " " << text << "\r\n";
    h << "Content-Type: " << type << "\r\n";
    h << "Content-Length: " << body.size() << "\r\n";
    h << "Connection: close\r\n\r\n";
    sendAll(client, h.str());
    sendAll(client, body);
}

static Rule ruleFromBody(const std::string& body, int fallbackId) {
    Rule r;
    r.id = getJsonInt(body, "id", fallbackId);
    r.enabled = getJsonBool(body, "enabled", true);
    r.kind = parseKind(getJsonString(body, "kind", "port"));
    r.protocol = parseProtocol(getJsonString(body, "protocol", "tcp"));
    r.name = getJsonString(body, "name", "");
    r.listenIp = getJsonString(body, "listenIp", "0.0.0.0");
    r.listenPort = getJsonInt(body, "listenPort", 0);
    r.targetIp = getJsonString(body, "targetIp", "");
    r.targetPort = getJsonInt(body, "targetPort", 0);
    r.sourceText = getJsonString(body, "sourceText", "");
    r.sourceIfIndex = getJsonInt(body, "sourceIfIndex", 0);
    r.targetIfIndex = getJsonInt(body, "targetIfIndex", 0);
    r.sourcePrefix = getJsonString(body, "sourcePrefix", "");
    r.targetPrefix = getJsonString(body, "targetPrefix", "");
    if (r.kind == RuleKind::Port) r.protocol = Protocol::Both;
    return r;
}

static std::string validateRule(const Rule& r) {
    if (r.kind == RuleKind::IpShare) {
        if (r.sourceIfIndex <= 0) return "Client interface is required.";
        if (r.targetIfIndex <= 0) return "Target interface is required.";
        if (!isPrefixText(r.sourcePrefix)) return "Client prefix must look like 192.168.1.0/24.";
        if (!isPrefixText(r.targetPrefix)) return "Target IP/network must look like 192.168.2.10/32 or 192.168.2.0/24.";
        return "";
    }

    if (r.listenIp.empty()) return "Listen IP is required.";
    if (r.listenPort < 1 || r.listenPort > 65535) return "Listen port must be 1..65535.";
    if (r.targetIp.empty()) return "Target IP is required.";
    if (r.targetPort < 1 || r.targetPort > 65535) return "Target port must be 1..65535.";

    sockaddr_in test{};
    if (inet_pton(AF_INET, r.listenIp.c_str(), &test.sin_addr) != 1) return "Listen IP must be an IPv4 address.";
    return "";
}

static void handleHttpClient(SOCKET client) {
    std::string req;
    char buf[8192];
    int n = 0;
    while ((n = recv(client, buf, sizeof(buf), 0)) > 0) {
        req.append(buf, n);
        if (req.find("\r\n\r\n") != std::string::npos) break;
        if (req.size() > 1024 * 1024) break;
    }

    auto headerEnd = req.find("\r\n\r\n");
    if (headerEnd == std::string::npos) {
        closesocket(client);
        return;
    }

    std::istringstream first(req.substr(0, req.find("\r\n")));
    std::string method, target, version;
    first >> method >> target >> version;

    size_t contentLength = 0;
    auto cl = req.find("Content-Length:");
    if (cl != std::string::npos) contentLength = strtoull(req.c_str() + cl + 15, nullptr, 10);

    std::string body = req.substr(headerEnd + 4);
    while (body.size() < contentLength && (n = recv(client, buf, sizeof(buf), 0)) > 0) body.append(buf, n);

    std::string pathOnly = target.substr(0, target.find('?'));
    if (pathOnly == "/" || pathOnly == "/admin") {
        httpResponse(client, 200, "text/html; charset=utf-8", adminHtml());
    } else if (pathOnly == "/api/status") {
        std::ostringstream ss;
        ss << "{\"controlPort\":" << g_controlPort << ",\"interfaces\":" << interfacesJson() << ",\"rules\":" << rulesJson() << "}";
        httpResponse(client, 200, "application/json", ss.str());
    } else if (pathOnly == "/api/rules/add" && method == "POST") {
        Rule r = ruleFromBody(body, 0);
        std::string error = validateRule(r);
        if (!error.empty()) {
            httpResponse(client, 400, "application/json", "{\"ok\":false,\"error\":\"" + jsonEscape(error) + "\"}");
        } else {
            {
                std::lock_guard<std::mutex> lock(g_rulesMutex);
                r.id = g_nextId++;
                if (r.name.empty()) {
                    if (r.kind == RuleKind::IpShare) r.name = "Universal " + r.sourcePrefix + " -> " + r.targetPrefix;
                    else if (!r.sourceText.empty()) r.name = r.sourceText;
                    else r.name = r.targetIp + ":" + std::to_string(r.targetPort);
                }
                g_rules.push_back(r);
            }
            saveRules();
            applyRule(r.id);
            httpResponse(client, 201, "application/json", "{\"ok\":true,\"id\":" + std::to_string(r.id) + "}");
        }
    } else if (pathOnly == "/api/rules/update" && method == "POST") {
        Rule incoming = ruleFromBody(body, 0);
        std::string error = validateRule(incoming);
        if (incoming.id <= 0) error = "Rule id is required.";
        if (!error.empty()) {
            httpResponse(client, 400, "application/json", "{\"ok\":false,\"error\":\"" + jsonEscape(error) + "\"}");
        } else {
            bool updated = false;
            {
                std::lock_guard<std::mutex> lock(g_rulesMutex);
                for (auto& r : g_rules) {
                    if (r.id == incoming.id) {
                        incoming.enabled = r.enabled;
                        if (incoming.name.empty()) {
                            if (!r.name.empty()) incoming.name = r.name;
                            else if (incoming.kind == RuleKind::IpShare) incoming.name = "Universal " + incoming.sourcePrefix + " -> " + incoming.targetPrefix;
                            else if (!incoming.sourceText.empty()) incoming.name = incoming.sourceText;
                            else incoming.name = incoming.targetIp + ":" + std::to_string(incoming.targetPort);
                        }
                        r = incoming;
                        updated = true;
                        break;
                    }
                }
            }
            if (updated) {
                saveRules();
                applyRule(incoming.id);
                httpResponse(client, 200, "application/json", "{\"ok\":true}");
            } else httpResponse(client, 404, "application/json", "{\"ok\":false,\"error\":\"Rule not found\"}");
        }
    } else if (pathOnly == "/api/rules/toggle" && method == "POST") {
        int id = atoi(queryValue(target, "id").c_str());
        bool found = false;
        Rule changed;
        {
            std::lock_guard<std::mutex> lock(g_rulesMutex);
            for (auto& r : g_rules) if (r.id == id) { r.enabled = !r.enabled; changed = r; found = true; break; }
        }
        if (found) {
            saveRules();
            if (!changed.enabled && changed.kind == RuleKind::IpShare) removeIpShareNatIfUnused(changed);
            applyRule(id);
            httpResponse(client, 200, "application/json", "{\"ok\":true}");
        } else httpResponse(client, 404, "application/json", "{\"ok\":false}");
    } else if (pathOnly == "/api/rules/delete" && method == "POST") {
        int id = atoi(queryValue(target, "id").c_str());
        Rule deleted;
        bool hadDeleted = false;
        {
            std::lock_guard<std::mutex> lock(g_rulesMutex);
            for (const auto& r : g_rules) if (r.id == id) { deleted = r; hadDeleted = true; break; }
        }
        {
            std::lock_guard<std::mutex> runtimeLock(g_runtimeMutex);
            stopRuleLocked(id);
            g_status.erase(id);
        }
        {
            std::lock_guard<std::mutex> lock(g_rulesMutex);
            g_rules.erase(std::remove_if(g_rules.begin(), g_rules.end(), [id](const Rule& r) { return r.id == id; }), g_rules.end());
        }
        saveRules();
        if (hadDeleted && deleted.kind == RuleKind::IpShare) removeIpShareNatIfUnused(deleted);
        httpResponse(client, 200, "application/json", "{\"ok\":true}");
    } else if (pathOnly == "/api/rules/stop-all" && method == "POST") {
        std::vector<Rule> disabledRules;
        {
            std::lock_guard<std::mutex> lock(g_rulesMutex);
            for (auto& r : g_rules) {
                r.enabled = false;
                disabledRules.push_back(r);
            }
        }
        saveRules();
        stopAllRules();
        for (const auto& r : disabledRules) if (r.kind == RuleKind::IpShare) removeIpShareNatIfUnused(r);
        {
            std::lock_guard<std::mutex> lock(g_runtimeMutex);
            for (const auto& r : g_rules) g_status[r.id] = "disabled";
        }
        httpResponse(client, 200, "application/json", "{\"ok\":true}");
    } else {
        httpResponse(client, 404, "text/plain", "Not found");
    }
    closesocket(client);
}

static SOCKET makeControlSocket(int port) {
    std::string error;
    return makeTcpListenSocket("127.0.0.1", port, error);
}

static void controlServer(SOCKET server) {
    while (g_appRunning) {
        fd_set readSet;
        FD_ZERO(&readSet);
        FD_SET(server, &readSet);
        timeval tv{1, 0};
        int ready = select(0, &readSet, nullptr, nullptr, &tv);
        if (ready <= 0) continue;

        SOCKET client = accept(server, nullptr, nullptr);
        if (client != INVALID_SOCKET) std::thread(handleHttpClient, client).detach();
    }
    closesocket(server);
}

static void resizeWebView() {
    if (!g_webviewController) return;
    RECT bounds{};
    GetClientRect(g_mainWindow, &bounds);
    g_webviewController->put_Bounds(bounds);
}

static void initWebView() {
    std::wstring userData = (exeDir() / "WebView2UserData").wstring();
    CreateCoreWebView2EnvironmentWithOptions(nullptr, userData.c_str(), nullptr,
        Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
            [](HRESULT result, ICoreWebView2Environment* env) -> HRESULT {
                if (!env) return result;
                env->CreateCoreWebView2Controller(g_mainWindow,
                    Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
                        [](HRESULT result, ICoreWebView2Controller* controller) -> HRESULT {
                            if (!controller) return result;
                            g_webviewController = controller;
                            g_webviewController->get_CoreWebView2(&g_webview);
                            resizeWebView();
                            std::wstring url = L"http://127.0.0.1:" + std::to_wstring(g_controlPort) + L"/admin";
                            g_webview->Navigate(url.c_str());
                            return S_OK;
                        }).Get());
                return S_OK;
            }).Get());
}

static LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_SIZE:
        resizeWebView();
        return 0;
    case WM_DESTROY:
        g_appRunning = false;
        stopAllRules();
        if (g_controlSocket != INVALID_SOCKET) {
            closesocket(g_controlSocket);
            g_controlSocket = INVALID_SOCKET;
        }
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProc(hwnd, msg, wParam, lParam);
}

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR, int nCmdShow) {
    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    loadRules();

    for (int basePort : {19188, 25188, 30188, 41188}) {
        for (int port = basePort; port < basePort + 32; ++port) {
            g_controlSocket = makeControlSocket(port);
            if (g_controlSocket != INVALID_SOCKET) {
                g_controlPort = port;
                break;
            }
        }
        if (g_controlSocket != INVALID_SOCKET) break;
    }

    if (g_controlSocket == INVALID_SOCKET) {
        MessageBoxW(nullptr, L"Could not start local Router control server.", L"Router", MB_ICONERROR);
        return 1;
    }
    std::thread(controlServer, g_controlSocket).detach();

    applyAllRules();

    WNDCLASSW wc{};
    wc.lpfnWndProc = wndProc;
    wc.hInstance = hInstance;
    wc.lpszClassName = L"RouterWindow";
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(hInstance, MAKEINTRESOURCEW(IDI_APP_ICON));
    RegisterClassW(&wc);

    g_mainWindow = CreateWindowExW(0, wc.lpszClassName, L"Router", WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT, CW_USEDEFAULT, 1180, 740, nullptr, nullptr, hInstance, nullptr);
    SendMessageW(g_mainWindow, WM_SETICON, ICON_BIG,
        reinterpret_cast<LPARAM>(LoadIconW(hInstance, MAKEINTRESOURCEW(IDI_APP_ICON))));
    SendMessageW(g_mainWindow, WM_SETICON, ICON_SMALL,
        reinterpret_cast<LPARAM>(LoadImageW(hInstance, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON, 16, 16, LR_DEFAULTCOLOR)));
    ShowWindow(g_mainWindow, nCmdShow);
    initWebView();

    MSG msg{};
    while (GetMessage(&msg, nullptr, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessage(&msg);
    }

    CoUninitialize();
    WSACleanup();
    return 0;
}



