#pragma once

#include <winsock2.h>
#include <ws2tcpip.h>

#include "rules.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace lpb {

struct ForwarderOptions {
    int retryMs = 3000;          // delay before retrying a failed bind or DNS lookup
    int connectTimeoutMs = 10000;
    int udpIdleMs = 120000;      // a silent UDP client is forgotten after this time
};

struct ForwarderStatus {
    bool listening = false;
    std::string problem;        // why it is not listening: port_busy, port_denied, ip_unavailable, bind_failed
    int errorCode = 0;          // WinSock error for the problem above
    std::string targetProblem;  // resolve_failed, connect_failed
    int tcpConnections = 0;
    int udpClients = 0;
    std::uint64_t bytesToTarget = 0;
    std::uint64_t bytesToClient = 0;
};

// Relays one rule. All sockets are owned by a single worker thread, so stopping
// the rule closes its listeners and every active connection without races.
class Forwarder {
public:
    explicit Forwarder(const Rule& rule, const ForwarderOptions& options = {});
    ~Forwarder();
    Forwarder(const Forwarder&) = delete;
    Forwarder& operator=(const Forwarder&) = delete;

    void requestStop() { stop_ = true; }
    ForwarderStatus status() const;

private:
    using Clock = std::chrono::steady_clock;

    // One direction of a TCP connection.
    struct Stream {
        std::vector<char> buffer;
        int begin = 0;
        int end = 0;
        bool inputClosed = false;
        bool outputClosed = false;
        bool pending() const { return end > begin; }
    };

    struct TcpLink {
        SOCKET client = INVALID_SOCKET;
        SOCKET target = INVALID_SOCKET;
        bool connecting = true;
        bool dead = false;
        Clock::time_point deadline;
        Stream toTarget;
        Stream toClient;
    };

    struct UdpSession {
        SOCKET socket = INVALID_SOCKET;
        sockaddr_in client{};
        Clock::time_point lastActive;
    };

    void run();
    bool openListeners();
    void resolveTarget();
    void poll();
    void acceptClients();
    void serviceLink(TcpLink& link);
    void transfer(TcpLink& link, Stream& stream, SOCKET from, SOCKET to, std::atomic<std::uint64_t>& counter);
    void receiveFromClients();
    void receiveFromTarget(UdpSession& session);
    void removeFinished();
    void closeEverything();
    void setTargetProblem(const std::string& problem);

    const Rule rule_;
    const ForwarderOptions options_;

    SOCKET tcpListener_ = INVALID_SOCKET;
    SOCKET udpListener_ = INVALID_SOCKET;
    sockaddr_in target_{};
    bool targetResolved_ = false;
    Clock::time_point nextBind_{};
    Clock::time_point nextResolve_{};
    std::vector<std::unique_ptr<TcpLink>> links_;
    std::map<std::uint64_t, UdpSession> sessions_;
    std::vector<char> datagram_;
    fd_set readSet_{};
    fd_set writeSet_{};
    fd_set errorSet_{};

    mutable std::mutex statusMutex_;
    ForwarderStatus status_;
    std::atomic<int> tcpCount_{0};
    std::atomic<int> udpCount_{0};
    std::atomic<std::uint64_t> bytesToTarget_{0};
    std::atomic<std::uint64_t> bytesToClient_{0};

    std::atomic<bool> stop_{false};
    std::thread thread_;  // last member: starts after everything else is initialised
};

}  // namespace lpb
