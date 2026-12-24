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
//   9. stunnel-participant.conf: a certificate is one account's. bound-b's
//      certificate cannot log in as bound-a, nor can a client that asks for no
//      participant, nor a TLS session saved with bound-b's certificate and
//      reopened under bound-a's name (sessionResume = no).
//  10. Revoking bound-b's certificate: a new list and a SIGHUP shut it out and
//      leave bound-a in.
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
#include "TlsSidecarSupport.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <string>
#include <vector>

using namespace OrderMatcher;
using namespace gwtest;
using namespace tlstest;

namespace {

constexpr const char*   kUser   = "firm-a";
constexpr const char*   kSecret = "not-a-real-secret";   // synthetic
constexpr ParticipantId kSeller = 7;
constexpr ParticipantId kBuyer  = 8;
constexpr SymbolId      kSymbol = 1;
constexpr Price         kPrice  = 10000;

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
bool loggedIn(TestClient& c, uint16_t port, const char* user = kUser) {
    if (!c.connect(port)) return false;
    c.setRecvTimeout(10);
    GatewayResponseV2 r{};
    return c.sendLogin(user, kSecret, 1) && c.recvResponseV2(r) &&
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

// A client certificate naming `name`, as docs/Runbook.md issues one.
void issueClient(const std::string& name) {
    std::ofstream(g_dir + "/" + name + ".ext") << "subjectAltName=DNS:" << name << "\nextendedKeyUsage=clientAuth\n";
    require(sh("cd '" + g_dir + "' && exec >>openssl.log 2>&1 && "
               "openssl req -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 -nodes -keyout " + name +
               ".key -out " + name + ".csr -subj /CN=" + name + " && "
               "openssl x509 -req -in " + name + ".csr -CA ca.crt -CAkey ca.key -CAcreateserial -out " + name +
               ".crt -days 1 -extfile " + name + ".ext") == 0, "openssl could not issue " + name);
}

// The CA's revocation list, with `name`'s certificate added to it.
void writeRevocationList(const std::string& name = {}) {
    const std::string ca = "openssl ca -config crl.cnf -keyfile ca.key -cert ca.crt ";
    std::ofstream(g_dir + "/crl.cnf") << "[ca]\ndefault_ca=d\n[d]\ndatabase=index\ncrlnumber=crlnumber\n"
                                         "default_md=sha256\ndefault_crl_days=1\n";
    require(sh("cd '" + g_dir + "' && exec >>openssl.log 2>&1 && touch index && "
               "{ [ -e crlnumber ] || echo 01 >crlnumber; } && " +
               (name.empty() ? std::string{} : ca + "-revoke " + name + ".crt && ") +
               ca + "-gencrl -out crl.new && mv crl.new client-ca.crl") == 0,
            "openssl could not write the revocation list");
}

// How many connections the sidecar with this log has carried to the engine from
// `address`, that is, as that participant.
int carriedAs(const std::string& address) {
    const std::string text = readFile(g_dir + "/server-bound.log");
    const std::string line = "connected remote server from " + address + ":";
    int n = 0;
    for (size_t at = text.find(line); at != std::string::npos; at = text.find(line, at + 1)) ++n;
    return n;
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
    std::ofstream(creds) << kUser << ":" << kSecret << ":" << kSeller << "," << kBuyer << "\n"
                         << "bound-a:" << kSecret << ":9:from=127.0.1.1\n"
                         << "bound-b:" << kSecret << ":10:from=127.0.1.2\n";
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

    // 9. A certificate is one account's. The participants' sections go after
    //    the order port's, as docs/Runbook.md appends them.
    issueClient("bound-a");
    issueClient("bound-b");
    writeRevocationList();
    const uint16_t bound = freePort();
    const std::string crl = g_dir + "/client-ca.crl";
    const auto participant = [&](const std::string& name, const std::string& address) {
        std::string conf = configFrom(deploy + "/stunnel-participant.conf",
                                      {{"sni", "order-entry:" + name}, {"local", address}, {"checkHost", name},
                                       {"connect", loopback(gw)}, {"cert", g_dir + "/server.crt"},
                                       {"key", g_dir + "/server.key"}, {"CAfile", ca}, {"CRLfile", crl}});
        const size_t at = conf.find("[firm-a]");
        require(at != std::string::npos, "stunnel-participant.conf has no [firm-a] section");
        return conf.replace(at, 8, "[" + name + "]");
    };
    startStunnel("server-bound",
                 configFrom(deploy + "/stunnel.conf",
                            {{"accept", "0.0.0.0:" + std::to_string(bound)}, {"connect", loopback(gw)},
                             {"cert", g_dir + "/server.crt"}, {"key", g_dir + "/server.key"},
                             {"verifyChain", "yes"}, {"CAfile", ca}, {"CRLfile", crl}}) +
                     participant("bound-a", "127.0.1.1") + participant("bound-b", "127.0.1.2"),
                 bound);
    const pid_t boundPid = g_children.back();
    // A client's port into the sidecar, presenting `cert` and asking for `sni`
    // (none when empty: the shipped client file's default).
    const auto clientOf = [&](const std::string& cert, const std::string& sni) {
        std::map<std::string, std::string> v{{"connect", loopback(bound)}, {"CAfile", ca},
                                             {"checkHost", "localhost"}, {"cert", g_dir + "/" + cert + ".crt"},
                                             {"key", g_dir + "/" + cert + ".key"}};
        if (!sni.empty()) v["sni"] = sni;
        const uint16_t port = freePort();
        v["accept"] = loopback(port);
        startStunnel("client-" + cert + "-as-" + sni, configFrom(deploy + "/stunnel-client.conf", v), port);
        return port;
    };
    const auto canLogIn = [](uint16_t port, const char* user) {
        TestClient c;
        return loggedIn(c, port, user);
    };
    const uint16_t aAsA = clientOf("bound-a", "bound-a"), bAsB = clientOf("bound-b", "bound-b");
    const uint16_t bAsA = clientOf("bound-b", "bound-a"), bAsNobody = clientOf("bound-b", "");
    require(canLogIn(aAsA, "bound-a") && canLogIn(bAsB, "bound-b"),
            "a participant with its own certificate and secret could not log in");
    require(!canLogIn(bAsB, "bound-a"), "bound-b's certificate and bound-a's secret logged in as bound-a");
    require(!canLogIn(bAsA, "bound-a"), "bound-b's certificate was taken under bound-a's name");
    require(!canLogIn(bAsNobody, "bound-a"), "naming no participant got round the certificate check");
    require(!canLogIn(gw, "bound-a"), "bound-a logged in past the sidecar");
    std::printf("  ok  a certificate logs in to its own account and no other\n");

    // A TLS session remembers that a certificate was checked, not which name it
    // was checked for. stdin stays open a second: the session arrives after the
    // handshake.
    for (const std::string version : {"-tls1_3", "-tls1_2"}) {
        const std::string s = "(sleep 1) | openssl s_client -connect " + loopback(bound) + " -CAfile '" + ca + "' " +
                              version + " -cert '" + g_dir + "/bound-b.crt' -key '" + g_dir + "/bound-b.key' ";
        const std::string saved = g_dir + "/session" + version;
        sh(s + "-servername bound-b -sess_out '" + saved + "' >/dev/null 2>&1");
        const int before = carriedAs("127.0.1.1");
        sh(s + "-servername bound-a -sess_in '" + saved + "' >/dev/null 2>&1");
        require(carriedAs("127.0.1.1") == before,
                "a " + version + " session saved as bound-b was reopened as bound-a");
    }
    require(carriedAs("127.0.1.1") > 0, "the sidecar's log names no participant's address, so that shows nothing");
    std::printf("  ok  a saved TLS session does not carry one certificate into another account\n");

    // 10. Revocation.
    writeRevocationList("bound-b");
    require(kill(boundPid, SIGHUP) == 0, "could not signal the sidecar");
    bool shutOut = false;
    for (int i = 0; i < 50 && !shutOut; ++i) {
        usleep(100 * 1000);
        shutOut = !canLogIn(bAsB, "bound-b");
    }
    require(shutOut, "a revoked certificate still logs in");
    require(canLogIn(aAsA, "bound-a"), "revoking bound-b's certificate shut out bound-a");
    std::printf("  ok  a revoked certificate is refused after SIGHUP; the others still log in\n");

    if (const char* n = std::getenv("OB_TLS_RTT_SAMPLES")) measure(gw, client, std::atoi(n));

    stopChildren();
    if (sh("rm -rf '" + g_dir + "'") != 0) std::fprintf(stderr, "could not remove %s\n", g_dir.c_str());
    std::printf("PASS: OrderEngine behind deploy/tls: orders and reports through TLS 1.2+, "
                "nothing in plaintext, nothing off loopback but the TLS port\n");
    return 0;
}
