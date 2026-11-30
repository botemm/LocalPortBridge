#include "forwarder.h"
#include "text_utils.h"

#include <algorithm>

#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif

namespace lpb {
namespace {

constexpr size_t kMaxTcpLinks = 900;
constexpr size_t kMaxUdpSessions = 900;
constexpr int kTcpBufferSize = 64 * 1024;
constexpr int kDatagramSize = 65536;
constexpr int kDatagramsPerTurn = 64;
static_assert(FD_SETSIZE >= 2 + 2 * kMaxTcpLinks + kMaxUdpSessions, "FD_SETSIZE is too small");

void closeSocket(SOCKET& s) {
    if (s != INVALID_SOCKET) {
        closesocket(s);
        s = INVALID_SOCKET;
    }
}

void setNonBlocking(SOCKET s) {
    u_long enabled = 1;
    ioctlsocket(s, FIONBIO, &enabled);
}

void setOption(SOCKET s, int level, int name, int value) {
    setsockopt(s, level, name, reinterpret_cast<const char*>(&value), sizeof(value));
}

void prepareUdpSocket(SOCKET s) {
    // Without this, one ICMP "port unreachable" makes the next recvfrom fail on Windows.
    BOOL report = FALSE;
    DWORD bytes = 0;
    WSAIoctl(s, SIO_UDP_CONNRESET, &report, sizeof(report), nullptr, 0, &bytes, nullptr, nullptr);
    setOption(s, SOL_SOCKET, SO_RCVBUF, 1024 * 1024);
    setOption(s, SOL_SOCKET, SO_SNDBUF, 1024 * 1024);
    setNonBlocking(s);
}

SOCKET openBound(int type, int protocol, const sockaddr_in& address, int& errorCode) {
    SOCKET s = socket(AF_INET, type, protocol);
    if (s == INVALID_SOCKET) {
        errorCode = WSAGetLastError();
        return INVALID_SOCKET;
    }
    // No SO_REUSEADDR: on Windows it would let this rule silently share a port another program uses.
    // No SO_EXCLUSIVEADDRUSE either: it blocks re-binding while old connections are in TIME_WAIT.
    if (bind(s, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == SOCKET_ERROR ||
        (type == SOCK_STREAM && listen(s, SOMAXCONN) == SOCKET_ERROR)) {
        errorCode = WSAGetLastError();
        closesocket(s);
        return INVALID_SOCKET;
    }
    return s;
}

std::string bindProblem(int errorCode) {
    if (errorCode == WSAEADDRINUSE) return "port_busy";
    if (errorCode == WSAEACCES) return "port_denied";
    if (errorCode == WSAEADDRNOTAVAIL) return "ip_unavailable";
    return "bind_failed";
}

std::uint64_t clientKey(const sockaddr_in& address) {
    return (static_cast<std::uint64_t>(address.sin_addr.s_addr) << 16) | address.sin_port;
}

}  // namespace

Forwarder::Forwarder(const Rule& rule, const ForwarderOptions& options)
    : rule_(rule), options_(options), datagram_(kDatagramSize) {
    thread_ = std::thread(&Forwarder::run, this);
}

Forwarder::~Forwarder() {
    requestStop();
    if (thread_.joinable()) thread_.join();
}

ForwarderStatus Forwarder::status() const {
    ForwarderStatus copy;
    {
        std::lock_guard<std::mutex> lock(statusMutex_);
        copy = status_;
    }
    copy.tcpConnections = tcpCount_;
    copy.udpClients = udpCount_;
    copy.bytesToTarget = bytesToTarget_;
    copy.bytesToClient = bytesToClient_;
    return copy;
}

void Forwarder::setTargetProblem(const std::string& problem) {
    std::lock_guard<std::mutex> lock(statusMutex_);
    status_.targetProblem = problem;
}

void Forwarder::run() {
    while (!stop_) {
        const auto now = Clock::now();
        const bool listening = tcpListener_ != INVALID_SOCKET || udpListener_ != INVALID_SOCKET;
        if (!listening) {
            // A VPN address may appear later than the program starts, so keep trying.
            if (now < nextBind_ || !openListeners()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                continue;
            }
        }
        if (!targetResolved_ && now >= nextResolve_) resolveTarget();
        if (!targetResolved_) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            continue;
        }
        poll();
    }
    closeEverything();
}

bool Forwarder::openListeners() {
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<u_short>(rule_.listenPort));
    inet_pton(AF_INET, rule_.listenIp.c_str(), &address.sin_addr);

    int errorCode = 0;
    bool ok = true;
    if (rule_.usesTcp()) {
        tcpListener_ = openBound(SOCK_STREAM, IPPROTO_TCP, address, errorCode);
        ok = tcpListener_ != INVALID_SOCKET;
        if (ok) setNonBlocking(tcpListener_);
    }
    if (ok && rule_.usesUdp()) {
        udpListener_ = openBound(SOCK_DGRAM, IPPROTO_UDP, address, errorCode);
        ok = udpListener_ != INVALID_SOCKET;
        if (ok) prepareUdpSocket(udpListener_);
    }
    if (!ok) {
        closeSocket(tcpListener_);
        closeSocket(udpListener_);
        nextBind_ = Clock::now() + std::chrono::milliseconds(options_.retryMs);
    }

    std::lock_guard<std::mutex> lock(statusMutex_);
    status_.listening = ok;
    status_.problem = ok ? "" : bindProblem(errorCode);
    status_.errorCode = ok ? 0 : errorCode;
    return ok;
}

void Forwarder::resolveTarget() {
    ADDRINFOW hints{};
    hints.ai_family = AF_INET;
    ADDRINFOW* found = nullptr;
    if (GetAddrInfoW(widen(rule_.targetHost).c_str(), nullptr, &hints, &found) != 0 || !found) {
        nextResolve_ = Clock::now() + std::chrono::milliseconds(options_.retryMs);
        setTargetProblem("resolve_failed");
        return;
    }
    target_ = *reinterpret_cast<sockaddr_in*>(found->ai_addr);
    target_.sin_port = htons(static_cast<u_short>(rule_.targetPort));
    FreeAddrInfoW(found);
    targetResolved_ = true;
    setTargetProblem("");
}

void Forwarder::poll() {
    FD_ZERO(&readSet_);
    FD_ZERO(&writeSet_);
    FD_ZERO(&errorSet_);

    if (tcpListener_ != INVALID_SOCKET && links_.size() < kMaxTcpLinks) FD_SET(tcpListener_, &readSet_);
    if (udpListener_ != INVALID_SOCKET) FD_SET(udpListener_, &readSet_);

    for (const auto& link : links_) {
        if (link->connecting) {
            FD_SET(link->target, &writeSet_);
            FD_SET(link->target, &errorSet_);  // Windows reports a failed connect here
            continue;
        }
        if (link->toTarget.pending()) FD_SET(link->target, &writeSet_);
        else if (!link->toTarget.inputClosed) FD_SET(link->client, &readSet_);
        if (link->toClient.pending()) FD_SET(link->client, &writeSet_);
        else if (!link->toClient.inputClosed) FD_SET(link->target, &readSet_);
    }
    for (const auto& entry : sessions_) FD_SET(entry.second.socket, &readSet_);

    if (readSet_.fd_count == 0 && writeSet_.fd_count == 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        return;
    }

    timeval timeout{0, 100 * 1000};
    const int ready = select(0, &readSet_, &writeSet_, &errorSet_, &timeout);
    if (ready == SOCKET_ERROR) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        return;
    }

    // Existing connections first: sockets created below are not in the sets yet.
    for (auto& link : links_) serviceLink(*link);
    for (auto& entry : sessions_) {
        if (FD_ISSET(entry.second.socket, &readSet_)) receiveFromTarget(entry.second);
    }
    removeFinished();
    if (udpListener_ != INVALID_SOCKET && FD_ISSET(udpListener_, &readSet_)) receiveFromClients();
    if (tcpListener_ != INVALID_SOCKET && FD_ISSET(tcpListener_, &readSet_)) acceptClients();
}

void Forwarder::acceptClients() {
    while (links_.size() < kMaxTcpLinks) {
        SOCKET client = accept(tcpListener_, nullptr, nullptr);
        if (client == INVALID_SOCKET) break;
        SOCKET target = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (target == INVALID_SOCKET) {
            closesocket(client);
            break;
        }
        for (SOCKET s : {client, target}) {
            setNonBlocking(s);
            setOption(s, SOL_SOCKET, SO_KEEPALIVE, 1);
            setOption(s, IPPROTO_TCP, TCP_NODELAY, 1);
        }
        if (connect(target, reinterpret_cast<const sockaddr*>(&target_), sizeof(target_)) == SOCKET_ERROR &&
            WSAGetLastError() != WSAEWOULDBLOCK) {
            closesocket(client);
            closesocket(target);
            setTargetProblem("connect_failed");
            continue;
        }
        auto link = std::make_unique<TcpLink>();
        link->client = client;
        link->target = target;
        link->deadline = Clock::now() + std::chrono::milliseconds(options_.connectTimeoutMs);
        link->toTarget.buffer.resize(kTcpBufferSize);
        link->toClient.buffer.resize(kTcpBufferSize);
        links_.push_back(std::move(link));
        ++tcpCount_;
    }
}

void Forwarder::serviceLink(TcpLink& link) {
    if (link.connecting) {
        if (FD_ISSET(link.target, &errorSet_)) {
            link.dead = true;
            setTargetProblem("connect_failed");
        } else if (FD_ISSET(link.target, &writeSet_)) {
            link.connecting = false;
            setTargetProblem("");
        } else if (Clock::now() >= link.deadline) {
            link.dead = true;
            setTargetProblem("connect_failed");
        }
        return;
    }
    transfer(link, link.toTarget, link.client, link.target, bytesToTarget_);
    transfer(link, link.toClient, link.target, link.client, bytesToClient_);
    if (link.toTarget.outputClosed && link.toClient.outputClosed) link.dead = true;
}

void Forwarder::transfer(TcpLink& link, Stream& stream, SOCKET from, SOCKET to,
                         std::atomic<std::uint64_t>& counter) {
    if (link.dead) return;
    bool canSend = FD_ISSET(to, &writeSet_) != 0;

    if (!stream.pending() && !stream.inputClosed && FD_ISSET(from, &readSet_)) {
        const int received = recv(from, stream.buffer.data(), static_cast<int>(stream.buffer.size()), 0);
        if (received > 0) {
            stream.begin = 0;
            stream.end = received;
            canSend = true;  // try immediately; a full send buffer just returns WSAEWOULDBLOCK
        } else if (received == 0) {
            stream.inputClosed = true;
        } else if (WSAGetLastError() != WSAEWOULDBLOCK) {
            link.dead = true;
            return;
        }
    }

    if (stream.pending() && canSend) {
        const int sent = send(to, stream.buffer.data() + stream.begin, stream.end - stream.begin, 0);
        if (sent > 0) {
            stream.begin += sent;
            counter += static_cast<std::uint64_t>(sent);
        } else if (WSAGetLastError() != WSAEWOULDBLOCK) {
            link.dead = true;
            return;
        }
    }

    // Pass a half-close on only after all buffered data has been delivered.
    if (stream.inputClosed && !stream.pending() && !stream.outputClosed) {
        shutdown(to, SD_SEND);
        stream.outputClosed = true;
    }
}

void Forwarder::receiveFromClients() {
    for (int i = 0; i < kDatagramsPerTurn; ++i) {
        sockaddr_in from{};
        int fromLength = sizeof(from);
        const int received = recvfrom(udpListener_, datagram_.data(), static_cast<int>(datagram_.size()), 0,
                                      reinterpret_cast<sockaddr*>(&from), &fromLength);
        if (received < 0) break;

        const auto key = clientKey(from);
        auto found = sessions_.find(key);
        if (found == sessions_.end()) {
            if (sessions_.size() >= kMaxUdpSessions) {
                auto oldest = std::min_element(sessions_.begin(), sessions_.end(),
                    [](const auto& a, const auto& b) { return a.second.lastActive < b.second.lastActive; });
                closeSocket(oldest->second.socket);
                sessions_.erase(oldest);
            }
            // Each client gets its own socket, so replies find their way back to it.
            SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            if (s == INVALID_SOCKET) continue;
            prepareUdpSocket(s);
            if (connect(s, reinterpret_cast<const sockaddr*>(&target_), sizeof(target_)) == SOCKET_ERROR) {
                closesocket(s);
                setTargetProblem("connect_failed");
                continue;
            }
            found = sessions_.emplace(key, UdpSession{s, from, Clock::now()}).first;
            udpCount_ = static_cast<int>(sessions_.size());
        }
        found->second.lastActive = Clock::now();
        const int sent = send(found->second.socket, datagram_.data(), received, 0);
        if (sent > 0) bytesToTarget_ += static_cast<std::uint64_t>(sent);
    }
}

void Forwarder::receiveFromTarget(UdpSession& session) {
    for (int i = 0; i < kDatagramsPerTurn; ++i) {
        const int received = recv(session.socket, datagram_.data(), static_cast<int>(datagram_.size()), 0);
        if (received < 0) break;
        session.lastActive = Clock::now();
        const int sent = sendto(udpListener_, datagram_.data(), received, 0,
                                reinterpret_cast<const sockaddr*>(&session.client), sizeof(session.client));
        if (sent > 0) bytesToClient_ += static_cast<std::uint64_t>(sent);
    }
}

void Forwarder::removeFinished() {
    for (auto& link : links_) {
        if (link->dead) {
            closeSocket(link->client);
            closeSocket(link->target);
        }
    }
    links_.erase(std::remove_if(links_.begin(), links_.end(),
                     [](const std::unique_ptr<TcpLink>& link) { return link->dead; }),
                 links_.end());
    tcpCount_ = static_cast<int>(links_.size());

    const auto expired = Clock::now() - std::chrono::milliseconds(options_.udpIdleMs);
    for (auto it = sessions_.begin(); it != sessions_.end();) {
        if (it->second.lastActive < expired) {
            closeSocket(it->second.socket);
            it = sessions_.erase(it);
        } else {
            ++it;
        }
    }
    udpCount_ = static_cast<int>(sessions_.size());
}

void Forwarder::closeEverything() {
    for (auto& link : links_) link->dead = true;
    for (auto& entry : sessions_) closeSocket(entry.second.socket);
    sessions_.clear();
    removeFinished();
    closeSocket(tcpListener_);
    closeSocket(udpListener_);
}

}  // namespace lpb
