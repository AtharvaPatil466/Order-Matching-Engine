// ReplicationSidecarMtlsTest — lane ops: the replication link through the
// shipped mutual-TLS sidecars, and nobody else through them.
//
// WHY. The link carries the journal and speaks no TLS and asks no password:
// what keeps a stranger from reading every order, or from feeding a standby a
// journal of their own, is deploy/tls/stunnel-replication-{primary,standby}.conf.
// This runs those files with only addresses and certificate paths changed.
//
// Behind the primary's sidecar stands a stand-in for the shipper that greets
// whoever reaches it, so "gets nothing" is checked on bytes: the greeting is
// what a peer would have to be kept from, and the shipper's own handshake never
// runs to hide a hole here.
//
//   1. node-b's sidecar, certificate and all: bytes cross both ways.
//   2. No certificate; one from another CA; one from the cluster CA that names
//      another node; plaintext: each gets no byte, and the shipper sees no
//      connection.
//   3. The standby's side: a primary with another CA's certificate, or one that
//      names another node, is not believed.
//   4. TLS 1.2 is refused.
//   5. The three-node file (stunnel-replication-quorum.conf), both ends in one:
//      node-b and node-c reach node-a and each other's listeners are told apart;
//      the cluster's own certificate for a fourth node gets nothing.
//
// Needs stunnel4 (or stunnel) and openssl; without them it exits 77 and ctest
// reports a skip. CI's "Ubuntu io_uring Journal" lane installs both and runs it
// directly, where 77 fails.
//
// Usage: ReplicationSidecarMtlsTest <path-to-deploy/tls>

#include "TlsSidecarSupport.h"

#include <atomic>
#include <poll.h>
#include <sys/time.h>
#include <thread>

using namespace tlstest;

namespace {

const std::string kGreeting = "journal-bytes-of-the-primary";
const std::string kHello = "hello-from-the-standby";

// Greets every connection, then reads what it says.
class FakeShipper {
public:
    FakeShipper() {
        fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t n = sizeof a;
        require(::bind(fd_, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0 && ::listen(fd_, 8) == 0 &&
                    ::getsockname(fd_, reinterpret_cast<sockaddr*>(&a), &n) == 0,
                "the fake shipper cannot listen");
        port_ = ntohs(a.sin_port);
        th_ = std::thread([this] { serve(); });
    }
    ~FakeShipper() {
        stop_ = true;
        th_.join();
        ::close(fd_);
    }
    uint16_t port() const { return port_; }
    int connections() const { return connections_; }
    bool heardHello() const { return heardHello_; }

private:
    void serve() {
        while (!stop_) {
            pollfd p{fd_, POLLIN, 0};
            if (::poll(&p, 1, 50) <= 0) continue;
            const int c = ::accept(fd_, nullptr, nullptr);
            if (c < 0) continue;
            ++connections_;
            const timeval tv{10, 0};
            ::setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
            const bool sent = ::send(c, kGreeting.data(), kGreeting.size(), 0) == ssize_t(kGreeting.size());
            std::string got;
            char buf[128];
            while (sent && got.size() < kHello.size()) {
                const ssize_t n = ::recv(c, buf, sizeof buf, 0);
                if (n <= 0) break;
                got.append(buf, size_t(n));
            }
            if (got == kHello) heardHello_ = true;
            ::close(c);
        }
    }
    int fd_{-1};
    uint16_t port_{0};
    std::atomic<bool> stop_{false}, heardHello_{false};
    std::atomic<int> connections_{0};
    std::thread th_;
};

// Dial `port`, say hello, and return what comes back before the other end
// closes: "" when nothing did.
std::string dial(uint16_t port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    const timeval tv{10, 0};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    require(::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0, "cannot dial a sidecar");
    std::string got;
    if (::send(fd, kHello.data(), kHello.size(), 0) == ssize_t(kHello.size())) {
        char buf[256];
        for (ssize_t n; got.size() < kGreeting.size() && (n = ::recv(fd, buf, sizeof buf, 0)) > 0;)
            got.append(buf, size_t(n));
    }
    ::close(fd);
    return got;
}

// A CA `ca`, and with it a certificate `file` naming `node`.
void issue(const std::string& ca, const std::string& file, const std::string& node) {
    const std::string ec = " -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 -nodes";
    std::ofstream(g_dir + "/" + file + ".ext")
        << "subjectAltName=DNS:" << node << "\nextendedKeyUsage=serverAuth,clientAuth\n";
    const int rc =
        sh("cd '" + g_dir + "' && exec >>openssl.log 2>&1 && "
           "{ test -f " + ca + ".crt || openssl req -x509" + ec + " -keyout " + ca + ".key -out " + ca +
           ".crt -days 1 -subj /CN=" + ca + "; } && "
           "openssl req" + ec + " -keyout " + file + ".key -out " + file + ".csr -subj /CN=" + node + " && "
           "openssl x509 -req -in " + file + ".csr -CA " + ca + ".crt -CAkey " + ca +
           ".key -CAcreateserial -out " + file + ".crt -days 1 -extfile " + file + ".ext");
    require(rc == 0, "openssl could not issue " + file);
}

std::string loopback(uint16_t p) { return "127.0.0.1:" + std::to_string(p); }

}  // namespace

int main(int argc, char** argv) {
    if (argc != 2) {
        std::fprintf(stderr, "usage: %s <deploy/tls>\n", argv[0]);
        return 2;
    }
    const std::string deploy = argv[1];
    g_stunnel = onPath("stunnel4") ? "stunnel4" : onPath("stunnel") ? "stunnel" : "";
    if (g_stunnel.empty() || !onPath("openssl")) {
        std::printf("SKIP: stunnel and openssl are needed (apt-get install stunnel4 openssl)\n");
        return 77;  // skip-ok: no stunnel or openssl on this host; CI's io_uring lane installs both
    }
    std::signal(SIGPIPE, SIG_IGN);
    g_dir = uniqueTempPath("repl-tls");
    require(sh("rm -rf '" + g_dir + "' && mkdir -p '" + g_dir + "'") == 0, "cannot make " + g_dir);
    issue("cluster-ca", "node-a", "node-a");
    issue("cluster-ca", "node-b", "node-b");
    issue("cluster-ca", "node-c", "node-c");
    issue("other-ca", "stranger", "node-b");      // the right name, the wrong CA
    issue("other-ca", "impostor", "node-a");

    FakeShipper shipper;
    const auto primaryConf = [&](uint16_t accept, const std::string& cert, const FakeShipper& behind) {
        return configFrom(deploy + "/stunnel-replication-primary.conf",
                          {{"accept", "0.0.0.0:" + std::to_string(accept)}, {"connect", loopback(behind.port())},
                           {"cert", g_dir + "/" + cert + ".crt"}, {"key", g_dir + "/" + cert + ".key"},
                           {"CAfile", g_dir + "/cluster-ca.crt"}});
    };
    const auto standbyConf = [&](uint16_t accept, uint16_t primary, const std::string& cert) {
        return configFrom(deploy + "/stunnel-replication-standby.conf",
                          {{"accept", loopback(accept)}, {"connect", loopback(primary)},
                           {"cert", g_dir + "/" + cert + ".crt"}, {"key", g_dir + "/" + cert + ".key"},
                           {"CAfile", g_dir + "/cluster-ca.crt"}});
    };
    const uint16_t tls = freePort();
    startStunnel("primary", primaryConf(tls, "node-a", shipper), tls);

    // 1. The standby.
    const uint16_t good = freePort();
    startStunnel("standby", standbyConf(good, tls, "node-b"), good);
    const std::string got = dial(good);
    require(got == kGreeting, "node-b's sidecar did not carry the link: got '" + got + "'");
    for (int i = 0; i < 200 && !shipper.heardHello(); ++i) usleep(50 * 1000);
    require(shipper.heardHello(), "what the standby said never reached the shipper");
    std::printf("  ok  node-b through both sidecars: bytes both ways\n");

    // 2. Everyone else, at a sidecar of their own whose shipper must never see
    //    a connection (startStunnel's bare TCP probes included).
    FakeShipper unseen;
    const uint16_t shut = freePort();
    startStunnel("primary-shut", primaryConf(shut, "node-a", unseen), shut);
    const auto getsNothing = [&](const std::string& reply, const std::string& who) {
        require(reply.empty() && unseen.connections() == 0,
                who + " got '" + reply + "', and the shipper saw " +
                    std::to_string(unseen.connections()) + " connection(s)");
        std::printf("  ok  %s gets nothing\n", who.c_str());
    };
    // The standby's file with its certificate lines taken out.
    std::string bare = standbyConf(0, shut, "node-b"), noCert;
    std::istringstream lines(bare);
    for (std::string l; std::getline(lines, l);)
        if (l.rfind("cert =", 0) != 0 && l.rfind("key =", 0) != 0) noCert += l + "\n";
    const uint16_t p1 = freePort();
    const std::string zero = "accept = " + loopback(0);
    noCert.replace(noCert.find(zero), zero.size(), "accept = " + loopback(p1));
    startStunnel("no-certificate", noCert, p1);
    getsNothing(dial(p1), "a peer without a certificate");
    const uint16_t p2 = freePort();
    startStunnel("stranger", standbyConf(p2, shut, "stranger"), p2);
    getsNothing(dial(p2), "a certificate for node-b from another CA");
    const uint16_t p3 = freePort();
    startStunnel("node-c", standbyConf(p3, shut, "node-c"), p3);
    getsNothing(dial(p3), "the cluster's certificate for node-c");
    getsNothing(dial(shut), "a plaintext peer");

    // 3. A primary the standby must not believe. Each imposter forwards to the
    //    same greeting, so silence is the standby's sidecar refusing.
    const auto notBelieved = [&](const std::string& cert, const std::string& who) {
        const uint16_t fake = freePort(), local = freePort();
        startStunnel("as-" + cert, primaryConf(fake, cert, shipper), fake);
        startStunnel("standby-to-" + cert, standbyConf(local, fake, "node-b"), local);
        const std::string reply = dial(local);
        require(reply.empty(), "the standby believed " + who + ": got '" + reply + "'");
        std::printf("  ok  the standby takes nothing from %s\n", who.c_str());
    };
    notBelieved("impostor", "a primary named node-a by another CA");
    notBelieved("node-c", "the cluster's node-c");

    // 4. The protocol floor, with a certificate that would pass.
    const std::string probe = "openssl s_client -connect " + loopback(tls) + " -cert '" + g_dir +
                              "/node-b.crt' -key '" + g_dir + "/node-b.key' -CAfile '" + g_dir +
                              "/cluster-ca.crt' ";
    const auto protocol = [&](const std::string& opts) {
        sh(probe + opts + " </dev/null >'" + g_dir + "/s_client.out' 2>&1");
        const std::string text = readFile(g_dir + "/s_client.out");
        const size_t at = text.find("New, TLSv");
        return at == std::string::npos ? std::string{} : text.substr(at + 5, 7);
    };
    require(protocol("") == "TLSv1.3", "node-b's certificate did not get TLS 1.3");
    require(protocol("-tls1_2").empty(), "TLS 1.2 was accepted");
    std::printf("  ok  TLS 1.3 only\n");

    // 5. The quorum's file. `listen` stands for port 9444 of the node `cert` names.
    issue("cluster-ca", "node-d", "node-d");
    const auto quorumConf = [&](const std::string& cert, uint16_t listen, const FakeShipper& behind,
                                uint16_t toB, uint16_t nodeB, uint16_t toC, uint16_t nodeC) {
        std::string text = readFile(deploy + "/stunnel-replication-quorum.conf");
        const auto put = [&](const std::string& what, const std::string& with) {
            const size_t at = text.find("\n" + what);
            require(at != std::string::npos, "stunnel-replication-quorum.conf lacks '" + what + "'");
            text.replace(at + 1, what.size(), with);
        };
        put("cert = /etc/stunnel/certs/node.crt", "cert = " + g_dir + "/" + cert + ".crt");
        put("key = /etc/stunnel/certs/node.key", "key = " + g_dir + "/" + cert + ".key");
        put("CAfile = /etc/stunnel/certs/cluster-ca.crt", "CAfile = " + g_dir + "/cluster-ca.crt");
        put("accept = 0.0.0.0:9444", "accept = 0.0.0.0:" + std::to_string(listen));
        put("connect = 127.0.0.1:9100", "connect = " + loopback(behind.port()));
        put("accept = 127.0.0.1:9101", "accept = " + loopback(toB));
        put("connect = node-b:9444", "connect = " + loopback(nodeB));
        put("accept = 127.0.0.1:9102", "accept = " + loopback(toC));
        put("connect = node-c:9444", "connect = " + loopback(nodeC));
        return text;
    };
    // node-b listens; node-a dials it by the name node-b, and once by the name node-c.
    FakeShipper b;
    const uint16_t bListens = freePort(), aToB = freePort(), aToC = freePort();
    // node-b's own file names node-a and node-c; here it only has to let node-a in.
    std::string bConf = quorumConf("node-b", bListens, b, freePort(), bListens, freePort(), bListens);
    const std::string second = "checkHost = node-b\ncheckHost = node-c";
    if (const size_t at = bConf.find(second); at != std::string::npos)   // else it lets in anyone: below
        bConf.replace(at, second.size(), "checkHost = node-a\ncheckHost = node-c");
    startStunnel("quorum-b", bConf, bListens);
    startStunnel("quorum-a", quorumConf("node-a", freePort(), shipper, aToB, bListens, aToC, bListens), aToB);
    require(dial(aToB) == kGreeting, "node-a did not reach node-b through the quorum's files");
    require(dial(aToC).empty(), "node-a took node-b for node-c");
    // Into node-a: node-c gets in, node-d with a certificate of the same CA does not.
    FakeShipper a;
    const uint16_t aListens = freePort();
    startStunnel("quorum-a-in", quorumConf("node-a", aListens, a, freePort(), aListens, freePort(), aListens), aListens);
    const uint16_t fromC = freePort(), fromD = freePort();
    startStunnel("from-c", standbyConf(fromC, aListens, "node-c"), fromC);
    startStunnel("from-d", standbyConf(fromD, aListens, "node-d"), fromD);
    require(dial(fromC) == kGreeting, "node-c did not reach node-a");
    const int seen = a.connections();
    require(dial(fromD).empty() && a.connections() == seen, "a fourth node of the CA got in");
    std::printf("  ok  the quorum's file: node-b and node-c, each by name, and no fourth node\n");

    stopChildren();
    if (sh("rm -rf '" + g_dir + "'") != 0) std::fprintf(stderr, "could not remove %s\n", g_dir.c_str());
    std::printf("PASS: the replication sidecars carry node-a and node-b to each other and nobody else\n");
    return 0;
}
