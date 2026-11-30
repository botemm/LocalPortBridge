#pragma once

#include "forwarder.h"
#include "rules.h"

#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace lpb {

// Owns the rules and their forwarders and answers commands from the UI.
// Must be used from one thread (the window thread).
class Controller {
public:
    explicit Controller(std::filesystem::path dataDir, const ForwarderOptions& options = {});
    ~Controller() { stopAll(); }

    void start();
    void stopAll();

    // message: URL-encoded form with a "cmd" field. Returns the new state as JSON.
    std::string handle(const std::string& message);

    const std::vector<Rule>& rules() const { return rules_; }

private:
    ValidationError saveFromForm(const std::map<std::string, std::string>& form);
    ValidationError toggle(int id);
    ValidationError remove(int id);
    ValidationError setAll(bool enabled);
    ValidationError persist();
    void restart(const Rule& rule);
    Rule* find(int id);
    std::vector<std::string> localIps() const;
    std::string stateJson(const std::string& command, const ValidationError& error) const;
    void loadSettings();
    void saveSettings() const;

    std::filesystem::path dataDir_;
    ForwarderOptions options_;
    std::vector<Rule> rules_;
    std::map<int, std::unique_ptr<Forwarder>> forwarders_;
    std::string language_ = "uk";
    int nextId_ = 1;
    int skippedRules_ = 0;
};

}  // namespace lpb
