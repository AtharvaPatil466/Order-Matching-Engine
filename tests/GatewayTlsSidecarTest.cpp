// GatewayTlsSidecarTest — lane tls: an order reaches OrderEngine through the
// shipped TLS sidecar, and nothing reaches the engine's port any other way.
//
// WHY. OrderEngine speaks no TLS. Its order port binds 127.0.0.1 and refuses
// any other address unless --gateway-allow-plaintext (GatewayRefusesPlaintext
// Test), and TLS terminates in stunnel with deploy/tls/stunnel.conf. This runs
// that file and deploy/tls/stunnel-client.conf, not copies: only the addresses,
// certificate paths and the client's host check are set to this run's, and mTLS
// is turned on the way stunnel.conf's comment says, by uncommenting two lines.
//
// THE FLOW
//   1. openssl issues a throwaway CA, a server certificate for localhost and a
//      client certificate.
//   2. OrderEngine with credentials, on its default bind.
//   3. stunnel.conf in front of it; stunnel-client.conf in front of TestClient.
//   4. Through TLS: the login, a resting sell and a crossing buy are acked, and
//      the buy's TradeNotification reaches the session.
//   5. A plaintext login sent to the TLS port gets no answer.
//   6. This host's non-loopback address: the engine's port refuses a
//      connection there, the TLS port (which binds every interface) takes one.
//   7. Only TLS 1.2 and up, with the config's suites: an unconstrained client
//      gets TLS 1.3, TLS 1.2 with ECDHE-GCM works, TLS 1.1 and TLS 1.2 with a
//      CBC/SHA-1 suite fail.
//   8. mTLS on: a client with no certificate gets no answer to its login; one
//      with a certificate the CA signed logs in and trades.
//
// Needs stunnel4 (or stunnel) and openssl on PATH; without them it exits 77 and
// ctest reports it skipped. CI's "Ubuntu io_uring Journal" lane installs both.
//
// OB_TLS_RTT_SAMPLES=N also times N order -> ack round trips through TLS and N
// on the engine's own port, interleaved, and prints both distributions: the
// lane's cost measurement. Nothing is asserted on time.
//
// Usage: GatewayTlsSidecarTest <path-to-OrderEngine> <path-to-deploy/tls>

#include "GatewayProcess.h"
#include "GatewayTestClient.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

using namespace OrderMatcher;
using namespace gwtest;

namespace {

constexpr const char*   kUser   = "firm-a";
constexpr const char*   kSecret = "not-a-real-secret";   // synthetic
constexpr ParticipantId kSeller = 7;
constexpr ParticipantId kBuyer  = 8;
constexpr SymbolId      kSymbol = 1;
constexpr Price         kPrice  = 10000;

std::string g_dir;      // this run's certificates, configs and logs
std::string g_stunnel;  // stunnel4 or stunnel
std::vector<pid_t> g_children;

void stopChildren() {
    for (const pid_t p : g_children) {
        kill(p, SIGKILL);
        waitpid(p, nullptr, 0);
    }
    g_children.clear();
}

int sh(const std::string& cmd) {
    const int st = std::system(cmd.c_str());
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

// A failed check must not leak the engine or a stunnel, so no plain assert.
void require(bool ok, const std::string& what) {
    if (ok) return;
    std::fprintf(stderr, "FAIL: %s\n", what.c_str());
    if (sh("tail -n 15 '" + g_dir + "'/*.log 1>&2") != 0) std::fprintf(stderr, "(no logs)\n");
    stopChildren();
    std::exit(1);
}

std::string readFile(const std::string& path) {
    std::ifstream in(path);
    std::stringstream s;
    s << in.rdbuf();
    return s.str();
}

bool onPath(const char* tool) {
    return sh(std::string("command -v ") + tool + " >/dev/null 2>&1") == 0;
}

uint16_t freePort() {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t n = sizeof a;
    const bool ok = fd >= 0 && ::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0 &&
                    ::getsockname(fd, reinterpret_cast<sockaddr*>(&a), &n) == 0;
    if (fd >= 0) ::close(fd);
    require(ok, "could not find a free port");
    return ntohs(a.sin_port);
}

// This host's address on its outbound interface, or "" if it has none off
// loopback. A UDP connect() picks the interface without sending anything.
std::string hostAddress() {
    const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(9);
    inet_pton(AF_INET, "192.0.2.1", &a.sin_addr);
    std::string ip;
    socklen_t n = sizeof a;
    if (fd >= 0 && ::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0 &&
        ::getsockname(fd, reinterpret_cast<sockaddr*>(&a), &n) == 0) {
        char buf[INET_ADDRSTRLEN] = {};
        if (inet_ntop(AF_INET, &a.sin_addr, buf, sizeof buf)) ip = buf;
    }
    if (fd >= 0) ::close(fd);
    return ip.rfind("127.", 0) == 0 ? std::string{} : ip;
}

bool connects(const std::string& ip, uint16_t port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    inet_pton(AF_INET, ip.c_str(), &a.sin_addr);
    const bool ok = fd >= 0 && ::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0;
    if (fd >= 0) ::close(fd);
    return ok;
}

std::string trim(const std::string& s) {
    const size_t b = s.find_first_not_of(" \t");
    const size_t e = s.find_last_not_of(" \t");
    return b == std::string::npos ? std::string{} : s.substr(b, e - b + 1);
}

// `file` with every `key = value` line whose key is in `values` set to that
// value, uncommenting a `;key = ...` line. Each key must have a line: the
// documented switch going missing from the file fails this.
std::string configFrom(const std::string& file, const std::map<std::string, std::string>& values) {
    std::ifstream in(file);
    require(in.good(), "cannot read " + file);
    std::string out, line;
    std::set<std::string> seen;
    while (std::getline(in, line)) {
        const size_t eq = line.find('=');
        std::string key = eq == std::string::npos ? std::string{} : trim(line.substr(0, eq));
        if (!key.empty() && key[0] == ';') key = trim(key.substr(1));
        if (const auto it = values.find(key); it != values.end()) {
            line = key + " = " + it->second;
            seen.insert(key);
        }
        out += line + "\n";
    }
    for (const auto& kv : values) require(seen.count(kv.first) == 1, file + " has no line for " + kv.first);
    return out;
}

// stunnel with `conf`, once its accept port takes a connection.
void startStunnel(const std::string& name, const std::string& conf, uint16_t acceptPort) {
    const std::string confPath = g_dir + "/" + name + ".conf";
    const std::string log = g_dir + "/" + name + ".log";
    std::ofstream(confPath) << conf;
    const pid_t pid = fork();
    if (pid == 0) {
        const int fd = ::open(log.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (fd >= 0) {
            dup2(fd, STDOUT_FILENO);
            dup2(fd, STDERR_FILENO);
        }
        execlp(g_stunnel.c_str(), g_stunnel.c_str(), confPath.c_str(), static_cast<char*>(nullptr));
        _exit(127);
    }
    require(pid > 0, "fork failed");
    g_children.push_back(pid);
    for (int i = 0; i < 600; ++i) {  // up to 30 s
        int status = 0;
        require(waitpid(pid, &status, WNOHANG) != pid, "stunnel exited with " + name + ".conf");
        if (connects("127.0.0.1", acceptPort)) return;
        usleep(50 * 1000);
    }
    require(false, "stunnel never listened with " + name + ".conf");
}

OrderRequest order(OrderId id, ParticipantId who, Side side, Price price, Quantity qty,
                   OrderType type = OrderType::Limit) {
    OrderRequest r{};
    r.type          = OrderRequest::Type::NewOrder;
    r.symbolId      = kSymbol;
    r.orderId       = id;
    r.participantId = who;
    r.side          = side;
    r.price         = price;
    r.qty           = qty;
    r.orderType     = type;
    r.tif           = TimeInForce::GTC;
    return r;
}

// Connected to `port` on loopback and logged in; false if no Ack came.
bool loggedIn(TestClient& c, uint16_t port) {
    if (!c.connect(port)) return false;
    c.setRecvTimeout(10);
    GatewayResponseV2 r{};
    return c.sendLogin(kUser, kSecret, 1) && c.recvResponseV2(r) &&
           r.response.type == GatewayResponse::Type::Ack;
}

// Through `port`: log in, rest a sell, cross it with a buy, and see both acks
// and the buy's TradeNotification.
void tradeThrough(uint16_t port, OrderId sellId, const std::string& what) {
    TestClient c;
    require(loggedIn(c, port), what + ": the login was not acked");
    const OrderId buyId = sellId + 1;
    require(c.sendOrderV2(order(sellId, kSeller, Side::Sell, kPrice, 100), 2) &&
                c.sendOrderV2(order(buyId, kBuyer, Side::Buy, kPrice, 40), 3),
            what + ": could not send the orders");
    bool sellAcked = false, buyAcked = false, buyFilled = false;
    for (int frames = 0; frames < 32 && !(sellAcked && buyAcked && buyFilled); ++frames) {
        GatewayResponseV2 r{};
        require(c.recvResponseV2(r), what + ": the session stopped answering");
        const auto type = r.response.type;
        require(type != GatewayResponse::Type::Error,
                what + ": an order was refused: " + r.response.errorMessage);
        if (type == GatewayResponse::Type::Ack) {
            sellAcked |= r.header.clientRequestId == 2;
            buyAcked |= r.header.clientRequestId == 3;
        }
        if (type == GatewayResponse::Type::TradeNotification && r.response.orderId == buyId) {
            require(r.response.trade.quantity == 40 && r.response.trade.price == kPrice,
                    what + ": the fill reported is not the cross");
            buyFilled = true;
        }
    }
    require(sellAcked && buyAcked, what + ": an order was not acked");
    require(buyFilled, what + ": no TradeNotification for the buy");
    std::printf("  ok  %s: login, two acks and the fill's execution report\n", what.c_str());
}

// What `port` answers a login with: false when nothing comes back.
bool loginAnswered(uint16_t port) {
    TestClient c;
    if (!c.connect(port)) return false;
    c.setRecvTimeout(10);
    GatewayResponseV2 r{};
    return c.sendLogin(kUser, kSecret, 1) && c.recvResponseV2(r);
}

// The protocol openssl s_client agrees with `port` given `opts`, or "" when
// the handshake fails ("New, (NONE), Cipher is (NONE)").
std::string handshake(uint16_t port, const std::string& opts) {
    const std::string out = g_dir + "/s_client.out";
    // Not the exit status: the engine closing a session after a good
    // handshake exits non-zero too. The text decides.
    sh("openssl s_client -connect 127.0.0.1:" + std::to_string(port) + " -servername localhost -CAfile '" +
       g_dir + "/ca.crt' " + opts + " </dev/null >'" + out + "' 2>&1");
    const std::string text = readFile(out);
    const size_t at = text.find("New, TLSv");
    if (at == std::string::npos) return {};
    return text.substr(at + 5, text.find(',', at + 5) - at - 5);
}

void issueCertificates() {
    const std::string d = "'" + g_dir + "'";
    const std::string ec = " -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 -nodes";
    std::ofstream(g_dir + "/server.ext") << "subjectAltName=DNS:localhost,IP:127.0.0.1\n"
                                            "extendedKeyUsage=serverAuth\n";
    std::ofstream(g_dir + "/client.ext") << "extendedKeyUsage=clientAuth\n";
    const int rc = sh("cd " + d + " && exec >openssl.log 2>&1 && "
                      "openssl req -x509" + ec + " -keyout ca.key -out ca.crt -days 1 -subj /CN=test-ca && "
                      "openssl req" + ec + " -keyout server.key -out server.csr -subj /CN=localhost && "
                      "openssl x509 -req -in server.csr -CA ca.crt -CAkey ca.key -CAcreateserial "
                      "-out server.crt -days 1 -extfile server.ext && "
                      "openssl req" + ec + " -keyout client.key -out client.csr -subj /CN=firm-a && "
                      "openssl x509 -req -in client.csr -CA ca.crt -CAkey ca.key -CAcreateserial "
                      "-out client.crt -days 1 -extfile client.ext");
    require(rc == 0, "openssl could not issue the test certificates");
}

// Round trips (ns) of an IOC buy that cannot trade: Ack, then its Cancelled
// report, which is skipped.
int64_t roundTrip(TestClient& c, OrderId id, uint64_t requestId) {
    const auto t0 = std::chrono::steady_clock::now();
    require(c.sendOrderV2(order(id, kBuyer, Side::Buy, kPrice - 10, 1, OrderType::IOC), requestId),
            "send failed while measuring");
    for (;;) {
        GatewayResponseV2 r{};
        require(c.recvResponseV2(r), "no answer while measuring");
        if (r.header.clientRequestId != requestId) continue;
        require(r.response.type == GatewayResponse::Type::Ack, "a measured order was refused");
        return std::chrono::duration_cast<std::chrono::nanoseconds>(
                   std::chrono::steady_clock::now() - t0).count();
    }
}

void printDistribution(const char* name, std::vector<int64_t> ns) {
    std::sort(ns.begin(), ns.end());
    const auto at = [&](double q) { return ns[static_cast<size_t>(q * static_cast<double>(ns.size() - 1))] / 1000.0; };
    double mean = 0;
    for (const int64_t v : ns) mean += static_cast<double>(v) / 1000.0;
    mean /= static_cast<double>(ns.size());
    std::printf("  RTT %-6s n=%zu  min %.1f  p50 %.1f  p90 %.1f  p99 %.1f  p99.9 %.1f  max %.1f  mean %.1f us\n",
                name, ns.size(), at(0), at(0.5), at(0.9), at(0.99), at(0.999), at(1), mean);
}

// The cost of the sidecar: order -> ack through TLS against the engine's own
// port, same engine, alternating one of each so drift hits both alike.
void measure(uint16_t direct, uint16_t viaTls, int samples) {
    TestClient d, t;
    require(loggedIn(d, direct) && loggedIn(t, viaTls), "could not log in to measure");
    constexpr int kWarmup = 1000;
    std::vector<int64_t> rd, rt;
    OrderId id = 1'000'000;
    for (int i = 0; i < kWarmup + samples; ++i) {
        const int64_t a = roundTrip(d, ++id, 10 + static_cast<uint64_t>(i));
        const int64_t b = roundTrip(t, ++id, 10 + static_cast<uint64_t>(i));
        if (i < kWarmup) continue;
        rd.push_back(a);
        rt.push_back(b);
    }
    printDistribution("direct", rd);
    printDistribution("tls", rt);
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 3) {
        std::fprintf(stderr, "usage: %s <OrderEngine> <deploy/tls>\n", argv[0]);
        return 2;
    }
    const char* engine = argv[1];
    const std::string deploy = argv[2];

    g_stunnel = onPath("stunnel4") ? "stunnel4" : onPath("stunnel") ? "stunnel" : "";
    if (g_stunnel.empty() || !onPath("openssl")) {
        std::printf("SKIP: stunnel and openssl are needed (apt-get install stunnel4 openssl)\n");
        return 77;  // skip-ok: no stunnel or openssl on this host; CI's io_uring lane installs both
    }
    const std::string host = hostAddress();
    if (host.empty()) {
        std::printf("SKIP: this host has no non-loopback IPv4 address to probe from\n");
        return 77;  // skip-ok: nothing off loopback to probe the engine's port from (as admin_binds_loopback.sh)
    }

    g_dir = uniqueTempPath("tls");
    require(sh("rm -rf '" + g_dir + "' && mkdir -p '" + g_dir + "'") == 0, "cannot make " + g_dir);
    issueCertificates();
    const std::string ca = g_dir + "/ca.crt";
    const std::string creds = g_dir + "/participants.conf";
    std::ofstream(creds) << kUser << ":" << kSecret << ":" << kSeller << "," << kBuyer << "\n";
    require(sh("chmod 600 '" + creds + "'") == 0, "chmod failed");

    // 2. The engine, on its default bind: no --gateway-bind.
    const uint16_t gw = freePort();
    const pid_t pid = startEngine(engine, gw, {"--participant-credentials", creds, "--admin-no-auth",
                                               "--port", std::to_string(freePort()),
                                               "--symbols", "2", "--threads", "2"});
    require(pid > 0, "OrderEngine did not open its order port");
    g_children.push_back(pid);

    // 3. The shipped sidecar in front of it, the shipped client config in front of TestClient.
    const auto loopback = [](uint16_t p) { return "127.0.0.1:" + std::to_string(p); };
    const uint16_t tls = freePort();
    startStunnel("server",
                 configFrom(deploy + "/stunnel.conf",
                            {{"accept", "0.0.0.0:" + std::to_string(tls)}, {"connect", loopback(gw)},
                             {"cert", g_dir + "/server.crt"}, {"key", g_dir + "/server.key"}}),
                 tls);
    const auto clientConf = [&](uint16_t accept, uint16_t server, bool withCert) {
        std::map<std::string, std::string> v{{"accept", loopback(accept)}, {"connect", loopback(server)},
                                             {"CAfile", ca}, {"checkHost", "localhost"}};
        if (withCert) {
            v["cert"] = g_dir + "/client.crt";
            v["key"] = g_dir + "/client.key";
        }
        return configFrom(deploy + "/stunnel-client.conf", v);
    };
    const uint16_t client = freePort();
    startStunnel("client", clientConf(client, tls, false), client);

    // 4. Login, order, ack and execution report, through TLS.
    tradeThrough(client, 101, "through the sidecar");

    // 5. Plaintext to the TLS port.
    require(!loginAnswered(tls), "a plaintext login on the TLS port was answered");
    std::printf("  ok  a plaintext login on the TLS port gets no answer\n");

    // 6. From off loopback, only the TLS port answers.
    require(!connects(host, gw), "the engine's own port took a connection on " + host);
    require(connects(host, tls), "the TLS port did not take a connection on " + host +
                                 ", so the probe shows nothing");
    std::printf("  ok  on %s the engine's port refuses and the TLS port accepts\n", host.c_str());

    // 7. Protocol and suites.
    require(handshake(tls, "-verify_return_error") == "TLSv1.3", "an unconstrained client did not get TLS 1.3");
    require(handshake(tls, "-verify_return_error -tls1_2 -cipher ECDHE-ECDSA-AES128-GCM-SHA256") == "TLSv1.2",
            "TLS 1.2 with ECDHE-ECDSA-AES128-GCM-SHA256 failed");
    require(handshake(tls, "-tls1_2 -cipher ECDHE-ECDSA-AES128-SHA").empty(),
            "TLS 1.2 with a CBC/SHA-1 suite was accepted");
    require(handshake(tls, "-tls1_1 -cipher DEFAULT:@SECLEVEL=0").empty(), "TLS 1.1 was accepted");
    std::printf("  ok  TLS 1.3 by default, TLS 1.2 with ECDHE-GCM; TLS 1.1 and CBC/SHA-1 refused\n");

    // 8. mTLS, switched on as stunnel.conf documents.
    const uint16_t mtls = freePort();
    startStunnel("server-mtls",
                 configFrom(deploy + "/stunnel.conf",
                            {{"accept", "0.0.0.0:" + std::to_string(mtls)}, {"connect", loopback(gw)},
                             {"cert", g_dir + "/server.crt"}, {"key", g_dir + "/server.key"},
                             {"verifyChain", "yes"}, {"CAfile", ca}}),
                 mtls);
    const uint16_t noCert = freePort();
    startStunnel("client-nocert", clientConf(noCert, mtls, false), noCert);
    require(!loginAnswered(noCert), "with mTLS on, a client with no certificate was answered");
    std::printf("  ok  mTLS: a client with no certificate gets no answer\n");
    const uint16_t withCert = freePort();
    startStunnel("client-cert", clientConf(withCert, mtls, true), withCert);
    tradeThrough(withCert, 201, "mTLS with a client certificate");

    if (const char* n = std::getenv("OB_TLS_RTT_SAMPLES")) measure(gw, client, std::atoi(n));

    stopChildren();
    if (sh("rm -rf '" + g_dir + "'") != 0) std::fprintf(stderr, "could not remove %s\n", g_dir.c_str());
    std::printf("PASS: OrderEngine behind deploy/tls: orders and reports through TLS 1.2+, "
                "nothing in plaintext, nothing off loopback but the TLS port\n");
    return 0;
}
