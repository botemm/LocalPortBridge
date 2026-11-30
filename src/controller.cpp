#include "controller.h"
#include "net_utils.h"
#include "text_utils.h"

#include <algorithm>
#include <fstream>
#include <sstream>

namespace lpb {

namespace fs = std::filesystem;

Controller::Controller(fs::path dataDir, const ForwarderOptions& options)
    : dataDir_(std::move(dataDir)), options_(options) {}

void Controller::start() {
    loadSettings();
    const fs::path file = dataDir_ / "rules.tsv";
    LoadResult loaded = loadRules(file);
    skippedRules_ = loaded.skipped;
    if (loaded.skipped > 0) {
        // Keep the original: the next save drops the lines that could not be loaded.
        std::error_code ignored;
        fs::copy_file(file, dataDir_ / "rules.tsv.bak", fs::copy_options::skip_existing, ignored);
    }
    rules_ = std::move(loaded.rules);
    for (const auto& rule : rules_) {
        nextId_ = std::max(nextId_, rule.id + 1);
        restart(rule);
    }
}

void Controller::stopAll() {
    // Signal everything first so the threads shut down in parallel.
    for (auto& entry : forwarders_) entry.second->requestStop();
    forwarders_.clear();
}

void Controller::restart(const Rule& rule) {
    forwarders_.erase(rule.id);
    if (rule.enabled) forwarders_[rule.id] = std::make_unique<Forwarder>(rule, options_);
}

Rule* Controller::find(int id) {
    for (auto& rule : rules_) {
        if (rule.id == id) return &rule;
    }
    return nullptr;
}

std::vector<std::string> Controller::localIps() const {
    std::vector<std::string> ips;
    for (const auto& address : listLocalAddresses()) ips.push_back(address.ip);
    return ips;
}

ValidationError Controller::persist() {
    if (!saveRules(dataDir_ / "rules.tsv", rules_)) return {"save_failed", ""};
    return {};
}

ValidationError Controller::saveFromForm(const std::map<std::string, std::string>& form) {
    auto field = [&](const char* key) {
        auto it = form.find(key);
        return it == form.end() ? std::string() : it->second;
    };

    const int id = std::atoi(field("id").c_str());
    Rule rule;
    Rule* existing = nullptr;
    if (id != 0) {
        existing = find(id);
        if (!existing) return {"not_found", ""};
        rule = *existing;
    } else {
        rule.id = nextId_;
    }
    rule.name = field("name");
    rule.protocol = parseProtocol(field("protocol"));
    rule.listenIp = field("listenIp");
    rule.listenPort = std::atoi(field("listenPort").c_str());
    rule.targetHost = field("targetHost");
    rule.targetPort = std::atoi(field("targetPort").c_str());
    rule.targetAddress = field("targetAddress");
    if (rule.name.empty()) rule.name = rule.targetHost + ":" + std::to_string(rule.targetPort);

    ValidationError error = validateRule(rule, rules_, localIps());
    if (!error.code.empty()) return error;

    if (existing) {
        const bool networkChanged = existing->protocol != rule.protocol || existing->listenIp != rule.listenIp ||
            existing->listenPort != rule.listenPort || existing->targetHost != rule.targetHost ||
            existing->targetPort != rule.targetPort;
        *existing = rule;
        if (networkChanged) restart(rule);  // renaming a rule keeps its connections alive
    } else {
        ++nextId_;
        rules_.push_back(rule);
        restart(rule);
    }
    return persist();
}

ValidationError Controller::toggle(int id) {
    Rule* rule = find(id);
    if (!rule) return {"not_found", ""};
    Rule changed = *rule;
    changed.enabled = !changed.enabled;
    if (changed.enabled) {
        ValidationError error = validateRule(changed, rules_, localIps());
        if (!error.code.empty()) return error;
    }
    *rule = changed;
    restart(changed);
    return persist();
}

ValidationError Controller::remove(int id) {
    if (!find(id)) return {"not_found", ""};
    forwarders_.erase(id);
    rules_.erase(std::remove_if(rules_.begin(), rules_.end(), [id](const Rule& r) { return r.id == id; }),
                 rules_.end());
    return persist();
}

ValidationError Controller::setAll(bool enabled) {
    ValidationError firstError;
    if (!enabled) {
        stopAll();
        for (auto& rule : rules_) rule.enabled = false;
    } else {
        const auto ips = localIps();
        for (auto& rule : rules_) {
            if (rule.enabled) continue;
            Rule changed = rule;
            changed.enabled = true;
            ValidationError error = validateRule(changed, rules_, ips);
            if (!error.code.empty()) {
                if (firstError.code.empty()) firstError = error;
                continue;
            }
            rule = changed;
            restart(rule);
        }
    }
    ValidationError saved = persist();
    return saved.code.empty() ? firstError : saved;
}

std::string Controller::handle(const std::string& message) {
    const auto form = parseForm(message);
    auto field = [&](const char* key) {
        auto it = form.find(key);
        return it == form.end() ? std::string() : it->second;
    };
    const std::string command = field("cmd");
    const int id = std::atoi(field("id").c_str());

    ValidationError error;
    if (command == "save") error = saveFromForm(form);
    else if (command == "toggle") error = toggle(id);
    else if (command == "delete") error = remove(id);
    else if (command == "enable_all") error = setAll(true);
    else if (command == "disable_all") error = setAll(false);
    else if (command == "language") {
        language_ = field("value") == "en" ? "en" : "uk";
        saveSettings();
    } else if (command != "state") {
        error = {"unknown_command", ""};
    }
    return stateJson(command, error);
}

std::string Controller::stateJson(const std::string& command, const ValidationError& error) const {
    std::ostringstream json;
    json << "{\"command\":" << jsonString(command) << ",\"error\":" << jsonString(error.code)
         << ",\"errorDetail\":" << jsonString(error.detail) << ",\"language\":" << jsonString(language_)
         << ",\"skippedRules\":" << skippedRules_ << ",\"addresses\":[";
    bool first = true;
    for (const auto& address : listLocalAddresses()) {
        if (!first) json << ',';
        first = false;
        json << "{\"adapter\":" << jsonString(address.adapter) << ",\"ip\":" << jsonString(address.ip)
             << ",\"loopback\":" << (address.loopback ? "true" : "false") << '}';
    }
    json << "],\"rules\":[";
    first = true;
    for (const auto& r : rules_) {
        if (!first) json << ',';
        first = false;
        ForwarderStatus status;
        std::string state = "disabled";
        auto running = forwarders_.find(r.id);
        if (running != forwarders_.end()) {
            status = running->second->status();
            state = status.listening ? "running" : status.problem.empty() ? "starting" : "waiting";
        }
        json << "{\"id\":" << r.id << ",\"enabled\":" << (r.enabled ? "true" : "false")
             << ",\"protocol\":" << jsonString(protocolName(r.protocol)) << ",\"name\":" << jsonString(r.name)
             << ",\"listenIp\":" << jsonString(r.listenIp) << ",\"listenPort\":" << r.listenPort
             << ",\"targetHost\":" << jsonString(r.targetHost) << ",\"targetPort\":" << r.targetPort
             << ",\"targetAddress\":" << jsonString(r.targetAddress) << ",\"state\":" << jsonString(state)
             << ",\"problem\":" << jsonString(status.problem) << ",\"errorCode\":" << status.errorCode
             << ",\"targetProblem\":" << jsonString(status.targetProblem)
             << ",\"tcpConnections\":" << status.tcpConnections << ",\"udpClients\":" << status.udpClients
             << ",\"bytesToTarget\":" << status.bytesToTarget << ",\"bytesToClient\":" << status.bytesToClient
             << '}';
    }
    json << "]}";
    return json.str();
}

void Controller::loadSettings() {
    std::ifstream in(dataDir_ / "settings.ini", std::ios::binary);
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line == "language=en") language_ = "en";
    }
}

void Controller::saveSettings() const {
    std::ofstream out(dataDir_ / "settings.ini", std::ios::binary | std::ios::trunc);
    out << "language=" << language_ << "\n";
}

}  // namespace lpb
