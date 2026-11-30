// Tests for the rule logic and the TCP/UDP relay. They use only loopback ports.
#include "controller.h"
#include "net_utils.h"
#include "text_utils.h"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <thread>

using namespace lpb;
namespace fs = std::filesystem;

static int g_failures = 0;
#define CHECK(condition) \
    do { if (!(condition)) { ++g_failures; std::printf("FAIL line %d: %s\n", __LINE__, #condition); std::fflush(stdout); } } while (0)

static bool waitFor(const std::function<bool()>& condition, int milliseconds = 4000) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(milliseconds);
    while (std::chrono::steady_clock::now() < end) {
        if (condition()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return condition();
}

static sockaddr_in loopback(int port) {
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(static_cast<u_short>(port));
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    return a;
}

// Socket bound to a free loopback port, with a receive timeout.
static SOCKET boundSocket(int type, int& port) {
    SOCKET s = socket(AF_INET, type, 0);
    sockaddr_in a = loopback(0);
    bind(s, reinterpret_cast<sockaddr*>(&a), sizeof(a));
    int length = sizeof(a);
    getsockname(s, reinterpret_cast<sockaddr*>(&a), &length);
    port = ntohs(a.sin_port);
    DWORD timeout = 4000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<char*>(&timeout), sizeof(timeout));
    return s;
}

static int freePort() {
    int port = 0;
    closesocket(boundSocket(SOCK_STREAM, port));
    return port;
}

static SOCKET connectTo(int port) {
    int unused = 0;
    SOCKET s = boundSocket(SOCK_STREAM, unused);
    sockaddr_in a = loopback(port);
    if (connect(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0) {
        closesocket(s);
        return INVALID_SOCKET;
    }
    return s;
}

static Rule makeRule(int listenPort, int targetPort) {
    Rule r;
    r.id = 1;
    r.name = "test";
    r.listenIp = "127.0.0.1";
    r.listenPort = listenPort;
    r.targetHost = "127.0.0.1";
    r.targetPort = targetPort;
    return r;
}

static std::string readAll(SOCKET s) {
    std::string data;
    char buffer[8192];
    int n;
    while ((n = recv(s, buffer, sizeof(buffer), 0)) > 0) data.append(buffer, n);
    return data;
}

static void testText() {
    CHECK(urlDecode(urlEncode("a b\t&=%+ \xD0\x9A")) == "a b\t&=%+ \xD0\x9A");
    CHECK(jsonString("a\"\\\t\n") == "\"a\\\"\\\\\\u0009\\u000a\"");
    CHECK(parseForm("cmd=save&name=a+b%26c")["name"] == "a b&c");
}

static void testValidation() {
    const std::vector<std::string> ips = {"192.168.1.5", "127.0.0.1"};
    Rule r = makeRule(8551, 554);
    CHECK(validateRule(r, {}, ips).code.empty());
    r.targetPort = 0;
    CHECK(validateRule(r, {}, ips).code == "target_port");
    r = makeRule(8080, 8080);
    CHECK(validateRule(r, {}, ips).code == "self_loop");
    r.listenIp = "0.0.0.0";
    r.targetHost = "192.168.1.5";
    CHECK(validateRule(r, {}, ips).code == "self_loop");
    r.listenIp = "192.168.1.5";
    r.targetHost = "127.0.0.1";
    CHECK(validateRule(r, {}, ips).code.empty());  // tunnel IP -> local-only server, same port

    Rule other = makeRule(9000, 80);
    other.id = 2;
    other.name = "other";
    r = makeRule(9000, 81);
    CHECK(validateRule(r, {other}, ips).code == "conflict");
    CHECK(validateRule(r, {other}, ips).detail == "other");
    r.protocol = Protocol::Udp;
    other.protocol = Protocol::Tcp;
    CHECK(validateRule(r, {other}, ips).code.empty());
}

static void testStorage(const fs::path& dir) {
    const fs::path file = dir / "rules.tsv";
    Rule r = makeRule(8551, 554);
    r.name = "Camera\t1";
    r.targetAddress = "";
    CHECK(saveRules(file, {r}));
    CHECK(saveRules(file, {r}));  // replacing an existing file works
    LoadResult loaded = loadRules(file);
    CHECK(loaded.rules.size() == 1 && loaded.skipped == 0);
    CHECK(!loaded.rules.empty() && loaded.rules[0].name == r.name && loaded.rules[0].targetPort == 554);

    // Files written by version 1.0: a port rule and a hidden "ipshare" rule.
    {
        std::ofstream out(file, std::ios::binary);
        out << "3\t1\tboth\tCam\t192.168.1.110\t8551\t192.168.1.10\t554\tport\t0\t0\t\t\trtsp:%2F%2F192.168.1.10%2Fs\r\n";
        out << "4\t1\ttcp\tNat\t0.0.0.0\t8554\t127.0.0.1\t554\tipshare\t3\t4\t10.0.0.0%2F24\t10.1.0.0%2F24\n";
    }
    loaded = loadRules(file);
    CHECK(loaded.rules.size() == 1 && loaded.skipped == 1);
    CHECK(!loaded.rules.empty() && loaded.rules[0].targetAddress == "rtsp://192.168.1.10/s");
}

static void testTcp() {
    int serverPort = 0;
    SOCKET server = boundSocket(SOCK_STREAM, serverPort);
    listen(server, 8);
    const int listenPort = freePort();

    ForwarderOptions options;
    auto forwarder = std::make_unique<Forwarder>(makeRule(listenPort, serverPort), options);
    CHECK(waitFor([&] { return forwarder->status().listening; }));

    // Large transfer with a half-close: the reply must still arrive afterwards.
    const std::string payload(4 * 1024 * 1024, 'x');
    std::thread echo([&] {
        SOCKET s = accept(server, nullptr, nullptr);
        const std::string received = readAll(s);
        size_t sent = 0;
        while (sent < received.size()) {
            const int n = send(s, received.data() + sent, static_cast<int>(received.size() - sent), 0);
            if (n <= 0) break;
            sent += n;
        }
        closesocket(s);
    });
    SOCKET client = connectTo(listenPort);
    CHECK(client != INVALID_SOCKET);
    CHECK(send(client, payload.data(), static_cast<int>(payload.size()), 0) == static_cast<int>(payload.size()));
    shutdown(client, SD_SEND);
    CHECK(readAll(client) == payload);
    echo.join();
    closesocket(client);
    CHECK(waitFor([&] { return forwarder->status().tcpConnections == 0; }));
    CHECK(forwarder->status().bytesToClient == payload.size());

    // Stopping a rule drops its active connections.
    client = connectTo(listenPort);
    SOCKET accepted = accept(server, nullptr, nullptr);
    CHECK(waitFor([&] { return forwarder->status().tcpConnections == 1; }));
    forwarder.reset();
    char byte;
    const int closed = recv(client, &byte, 1, 0);
    CHECK(closed == 0 || (closed < 0 && WSAGetLastError() != WSAETIMEDOUT));
    closesocket(client);
    closesocket(accepted);
    closesocket(server);

    // A dead target is reported.
    forwarder = std::make_unique<Forwarder>(makeRule(listenPort, freePort()), options);
    CHECK(waitFor([&] { return forwarder->status().listening; }));
    client = connectTo(listenPort);
    CHECK(waitFor([&] { return forwarder->status().targetProblem == "connect_failed"; }, 15000));
    closesocket(client);
}

static void testBusyPortRecovers() {
    int port = 0;
    SOCKET blocker = boundSocket(SOCK_STREAM, port);
    listen(blocker, 1);
    ForwarderOptions options;
    options.retryMs = 100;
    Forwarder forwarder(makeRule(port, freePort()), options);
    CHECK(waitFor([&] { return forwarder.status().problem == "port_busy" || forwarder.status().problem == "port_denied"; }));
    closesocket(blocker);
    CHECK(waitFor([&] { return forwarder.status().listening; }));
}

static void testUdp() {
    int serverPort = 0;
    SOCKET server = boundSocket(SOCK_DGRAM, serverPort);
    const int listenPort = freePort();
    ForwarderOptions options;
    options.udpIdleMs = 1500;
    Forwarder forwarder(makeRule(listenPort, serverPort), options);
    CHECK(waitFor([&] { return forwarder.status().listening; }));

    int port = 0;
    SOCKET first = boundSocket(SOCK_DGRAM, port);
    SOCKET second = boundSocket(SOCK_DGRAM, port);
    const sockaddr_in bridge = loopback(listenPort);
    sendto(first, "one", 3, 0, reinterpret_cast<const sockaddr*>(&bridge), sizeof(bridge));
    sendto(second, "two", 3, 0, reinterpret_cast<const sockaddr*>(&bridge), sizeof(bridge));

    // Answer both clients only after both requests arrived: replies must not cross.
    char data[2][16];
    int length[2];
    sockaddr_in from[2];
    for (int i = 0; i < 2; ++i) {
        int fromLength = sizeof(from[i]);
        length[i] = recvfrom(server, data[i], sizeof(data[i]), 0, reinterpret_cast<sockaddr*>(&from[i]), &fromLength);
        CHECK(length[i] == 3);
    }
    for (int i = 0; i < 2; ++i) {
        if (length[i] > 0) sendto(server, data[i], length[i], 0, reinterpret_cast<sockaddr*>(&from[i]), sizeof(from[i]));
    }
    char reply[16];
    CHECK(recv(first, reply, sizeof(reply), 0) == 3 && std::string(reply, 3) == "one");
    CHECK(recv(second, reply, sizeof(reply), 0) == 3 && std::string(reply, 3) == "two");
    CHECK(forwarder.status().udpClients == 2);
    CHECK(waitFor([&] { return forwarder.status().udpClients == 0; }));
    closesocket(first);
    closesocket(second);
    closesocket(server);
}

static void testController(const fs::path& dir) {
    fs::remove(dir / "rules.tsv");
    const int port = freePort();
    const std::string add = "cmd=save&id=0&protocol=both&listenIp=127.0.0.1&listenPort=" + std::to_string(port) +
        "&targetHost=127.0.0.1&targetPort=9&targetAddress=127.0.0.1%3A9&name=A";
    {
        Controller controller(dir);
        controller.start();
        CHECK(controller.handle(add).find("\"error\":\"\"") != std::string::npos);
        CHECK(controller.handle(add).find("\"error\":\"conflict\"") != std::string::npos);
        CHECK(waitFor([&] { return controller.handle("cmd=state").find("\"state\":\"running\"") != std::string::npos; }));
        controller.handle("cmd=disable_all");
        CHECK(controller.rules().size() == 1 && !controller.rules()[0].enabled);
        controller.handle("cmd=enable_all");
        CHECK(controller.rules()[0].enabled);
        controller.handle("cmd=language&value=en");
    }
    Controller reopened(dir);
    reopened.start();
    CHECK(reopened.rules().size() == 1);
    CHECK(reopened.handle("cmd=state").find("\"language\":\"en\"") != std::string::npos);
    reopened.handle("cmd=delete&id=1");
    CHECK(reopened.rules().empty());
}

int main() {
    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);
    const fs::path dir = fs::temp_directory_path() / ("lpb-tests-" + std::to_string(GetCurrentProcessId()));
    fs::create_directories(dir);

    testText();
    testValidation();
    testStorage(dir);
    testTcp();
    testBusyPortRecovers();
    testUdp();
    testController(dir);
    CHECK(!listLocalAddresses().empty());

    std::error_code ignored;
    fs::remove_all(dir, ignored);
    WSACleanup();
    std::printf(g_failures ? "%d check(s) failed\n" : "All tests passed\n", g_failures);
    return g_failures ? 1 : 0;
}
