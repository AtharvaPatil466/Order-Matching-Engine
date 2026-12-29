// AdminPromoteTest — POST /promote makes a standby trade, so everything that
// must stop it is checked here over a real socket: no token, a wrong token, a
// port run without auth, no body, the wrong body, a node that replicates
// nothing, one that is not a standby, and one whose old primary is still
// connected. Each leaves promote() uncalled. A good request calls it once, and
// what was asked with the token is in the audit file, one JSON line each. Then
// GET /replication and the gauges.

#include "AdminServer.h"
#include "MatchingEngine.h"
#include "TempPath.h"

#include <cerrno>
#include <arpa/inet.h>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <mutex>
#include <netinet/in.h>
#include <sstream>
#include <string>
#include <sys/socket.h>
#include <unistd.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

using namespace OrderMatcher;

namespace {

const std::string kToken = "not-a-real-token";
const std::string kGood = AdminServer::kPromoteConfirmation;

void require(bool ok, const std::string& what) {
    if (ok) return;
    std::fprintf(stderr, "FAIL: %s\n", what.c_str());
    std::exit(1);
}
bool has(const std::string& s, const std::string& part) { return s.find(part) != std::string::npos; }

std::string ask(uint16_t port, const std::string& request) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    const timeval tv{10, 0};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    require(::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0, "connect");
    require(::send(fd, request.data(), request.size(), MSG_NOSIGNAL) == ssize_t(request.size()), "send");
    std::string out;
    char buf[4096];
    // An interrupted read is not the end: see TestClient::recvAll.
    for (ssize_t n; (n = ::recv(fd, buf, sizeof buf, 0)) > 0 || (n < 0 && errno == EINTR);)
        if (n > 0) out.append(buf, size_t(n));
    ::close(fd);
    return out;
}

std::string bearer(const std::string& token) {
    return token.empty() ? "" : "Authorization: Bearer " + token + "\r\n";
}
std::string get(uint16_t port, const std::string& path, const std::string& token = kToken) {
    return ask(port, "GET " + path + " HTTP/1.1\r\n" + bearer(token) + "\r\n");
}
std::string post(uint16_t port, const std::string& body, const std::string& token = kToken) {
    return ask(port, "POST /promote HTTP/1.1\r\n" + bearer(token) + "Content-Length: " +
                              std::to_string(body.size()) + "\r\n\r\n" + body);
}

// The node a test drives in place of the standby and the shipper.
struct FakeNode {
    std::mutex m;
    ReplicationStatus status;
    std::atomic<int> promotions{0};
    std::string failWith;
    std::string audit = uniqueTempPath("promotions.log");

    ReplicationControl control() {
        return {[] { return ReplicationIdentity{"venue-1", "node-b", 0xabcd, 4}; },
                [this] { std::lock_guard<std::mutex> l(m); return status; },
                [this](uint64_t& term, std::string& err) {
                    ++promotions;
                    if (!failWith.empty()) { err = failWith; return false; }
                    std::lock_guard<std::mutex> l(m);
                    status.role = ReplicationStatus::Role::Primary;
                    term = status.term += 1;
                    return true;
                },
                audit};
    }
    void set(const ReplicationStatus& s) { std::lock_guard<std::mutex> l(m); status = s; }
    std::string audited() const {
        std::ifstream in(audit);
        std::stringstream s;
        s << in.rdbuf();
        return s.str();
    }
    ~FakeNode() { std::remove(audit.c_str()); }
};

ReplicationStatus deadPrimary() {
    ReplicationStatus s;
    s.role = ReplicationStatus::Role::Standby;
    s.peer = "node-a";
    s.term = 1;
    s.shippedIndex = 120;
    s.ackedIndex = 117;
    s.lagRecords = 3;
    s.lagBytes = 384;
    s.secondsSinceAck = 12.5;
    return s;
}

}  // namespace

int main() {
    MatchingEngine engine;
    engine.start();

    FakeNode node;
    node.set(deadPrimary());
    AdminServer admin(engine, 0);
    admin.setAdminToken(kToken);
    admin.setReplication(node.control());
    admin.setReady(true);
    require(admin.start(), "admin start");
    const uint16_t port = admin.port();
    // A load balancer must not route to a standby, whatever its owner said.
    require(has(get(port, "/readyz", ""), "HTTP/1.1 503") &&
                has(get(port, "/readyz", ""), "{\"status\":\"standby\"}"), "/readyz on a standby");

    const auto refused = [&](const std::string& reply, const char* status, const std::string& why,
                             const std::string& what) {
        require(has(reply, std::string("HTTP/1.1 ") + status) && has(reply, why),
                what + ": got " + reply);
        require(node.promotions == 0, what + ": promote() was called");
    };

    // The token. Neither reaches the audit file: a stranger must not fill it.
    refused(post(port, kGood, ""), "401", "unauthorized", "no token");
    refused(post(port, kGood, "wrong-token-here"), "401", "unauthorized", "wrong token");
    refused(post(port, kGood, kToken + "x"), "401", "unauthorized", "token with a suffix");
    require(node.audited().empty(), "an unauthenticated request was written to the audit file");

    // The method, the path and the body.
    refused(get(port, "/promote"), "405", "POST /promote", "GET /promote");
    refused(ask(port, "POST /promote HTTP/1.1\r\n" + bearer(kToken) + "\r\n"), "400",
            "Content-Length", "no body");
    refused(ask(port, "POST /promote HTTP/1.1\r\n" + bearer(kToken) +
                               "Content-Length: 5000\r\n\r\n"),
            "400", "Content-Length", "an oversized body");
    require(has(ask(port, "POST /metrics HTTP/1.1\r\n" + bearer(kToken) + "\r\n"),
                "Method not allowed"), "POST elsewhere was served");
    for (const std::string body : {"yes", "old primary is not dead", "old primary is dead?", "\n",
                                   "OLD PRIMARY IS DEAD"})
        refused(post(port, body), "400", "kill or power off the old primary first", "body '" + body + "'");

    // The node.
    ReplicationStatus s = deadPrimary();
    s.connected = true;
    node.set(s);
    refused(post(port, kGood), "409", "node-a is still connected", "a primary still connected");
    s = deadPrimary();
    s.role = ReplicationStatus::Role::Primary;
    node.set(s);
    refused(post(port, kGood), "409", "not a standby", "a primary");
    require(has(node.audited(), "\"event\":\"promote_refused\"") &&
                has(node.audited(), "node-a is still connected"),
            "a refusal with the token is not in the audit file");

    // GET /replication and the gauges.
    s = deadPrimary();
    s.lastRefusal = "cluster \"other\"\n";
    node.set(s);
    const std::string view = get(port, "/replication");
    for (const char* field :
         {"\"role\":\"standby\"", "\"clusterId\":\"venue-1\"", "\"nodeId\":\"node-b\"",
          "\"configHash\":\"000000000000abcd\"", "\"term\":1", "\"connected\":false",
          "\"peer\":\"node-a\"", "\"ackedIndex\":117", "\"lagRecords\":3", "\"lagBytes\":384",
          "\"secondsSinceAck\":12.5", "\"higherTermSeen\":false",
          "\"lastRefusal\":\"cluster \\\"other\\\"\\u000a\""})
        require(has(view, field), std::string("/replication lacks ") + field + ": " + view);
    require(has(get(port, "/replication", ""), "HTTP/1.1 401"), "/replication without a token");
    const std::string metrics = get(port, "/metrics"), prom = get(port, "/prometheus");
    require(has(metrics, "\"replicationRole\":2,") && has(metrics, "\"replicationLagRecords\":3,") &&
                has(metrics, "\"replicationLastAckAgeSeconds\":12,") &&
                has(metrics, "\"replicationConnected\":0,"), "/metrics: " + metrics);
    require(has(prom, "\nreplicationLagBytes 384\n"), "/prometheus lacks replicationLagBytes");
    s.secondsSinceAck = -1;
    node.set(s);
    require(has(get(port, "/replication"), "\"secondsSinceAck\":null"), "no ack yet is not null");
    require(has(get(port, "/metrics"), "\"replicationLastAckAgeSeconds\":0,"),
            "with no ack yet the age does not count from the start");

    // A promotion that fails says why, and may be asked for again.
    node.set(deadPrimary());
    node.failWith = "term file: disk full";
    const std::string failed = post(port, kGood);
    require(has(failed, "HTTP/1.1 500") && has(failed, "disk full") && node.promotions == 1,
            "a failed promotion: " + failed);
    node.failWith.clear();
    const std::string done = post(port, kGood + "\n");
    require(has(done, "HTTP/1.1 200") && has(done, "{\"promoted\":true,\"term\":2}") &&
                node.promotions == 2, "the promotion: " + done);
    require(has(get(port, "/readyz", ""), "HTTP/1.1 200"), "/readyz once promoted");
    const std::string again = post(port, kGood);
    require(has(again, "HTTP/1.1 409") && node.promotions == 2, "a second promotion: " + again);
    const std::string audit = node.audited();
    for (const char* event : {"promote_failed", "\"event\":\"promote_requested\"",
                              "\"event\":\"promoted\"", "last record 117 of term 1", "term 2",
                              "\"node\":\"node-b\"", "\"from\":\"127.0.0.1:"})
        require(has(audit, event), std::string("the audit file lacks ") + event + ":\n" + audit);
    admin.stop();

    // With auth waived, reads are open and promotion is not.
    FakeNode open;
    open.set(deadPrimary());
    AdminServer noAuth(engine, 0);
    noAuth.setAuthDisabled(true);
    noAuth.setReplication(open.control());
    require(noAuth.start(), "admin start without auth");
    require(has(get(noAuth.port(), "/replication", ""), "\"role\":\"standby\""), "/replication, auth waived");
    for (const std::string& token : {std::string(), kToken})
        require(has(post(noAuth.port(), kGood, token), "HTTP/1.1 403") && open.promotions == 0,
                "a port without a token promoted");
    noAuth.stop();

    // An audit file that cannot be written stops a promotion before it starts.
    FakeNode deaf;
    deaf.set(deadPrimary());
    ReplicationControl c = deaf.control();
    c.auditPath = uniqueTempPath("no-such-directory") + "/promotions.log";
    AdminServer unaudited(engine, 0);
    unaudited.setAdminToken(kToken);
    unaudited.setReplication(c);
    require(unaudited.start(), "admin start");
    require(has(post(unaudited.port(), kGood), "cannot write the audit file") && deaf.promotions == 0,
            "promoted without an audit line");
    unaudited.stop();

    // In a quorum the vote fences the old primary: no phrase, and it may be alive.
    FakeNode voter;
    ReplicationStatus follows = deadPrimary();
    follows.connected = true;
    follows.durableIndex = 117;
    follows.committedIndex = 115;
    follows.peers = {{"node-b", true, 116}, {"node-c", false, 0}};
    voter.set(follows);
    ReplicationControl q = voter.control();
    q.quorum = true;
    AdminServer member(engine, 0);
    member.setAdminToken(kToken);
    member.setReplication(q);
    require(member.start(), "admin start");
    const std::string membership = get(member.port(), "/replication");
    require(has(membership, "\"role\":\"replica\"") && has(membership, "\"durableIndex\":117") &&
                has(membership, "\"committedIndex\":115") &&
                has(membership, "{\"nodeId\":\"node-b\",\"connected\":true,\"ackedIndex\":116}"), "/replication in a quorum: " + membership);
    require(has(post(member.port(), "", "wrong-token-here"), "HTTP/1.1 401") && voter.promotions == 0,
            "a quorum node was promoted without the token");
    voter.failWith = "no quorum granted term 2";
    require(has(post(member.port(), ""), "no quorum granted term 2") && voter.promotions == 1,
            "a lost vote is not told");
    voter.failWith.clear();
    require(has(ask(member.port(), "POST /promote HTTP/1.1\r\n" + bearer(kToken) + "\r\n"),
                "\"promoted\":true") && voter.promotions == 2, "a vote won, asked for without a body");
    require(has(post(member.port(), ""), "HTTP/1.1 409") && voter.promotions == 2, "the primary, again");
    // Until its disk has the newer term it is still here, and primary of nothing.
    follows.role = ReplicationStatus::Role::Primary;
    follows.higherTermSeen = true;
    voter.set(follows);
    require(has(get(member.port(), "/replication"), "\"role\":\"deposed\""), "a deposed primary's role");
    member.stop();

    FakeNode third;
    ReplicationStatus keeps = deadPrimary();
    keeps.journalOnly = true;
    third.set(keeps);
    q = third.control();
    q.quorum = true;
    AdminServer witness(engine, 0);
    witness.setAdminToken(kToken);
    witness.setReplication(q);
    require(witness.start(), "admin start");
    require(has(get(witness.port(), "/replication"), "\"role\":\"witness\""), "/replication on a witness");
    // It leads to hand its records on, and nothing may take it for a primary that trades.
    const std::string leads = post(witness.port(), "");
    require(has(leads, "HTTP/1.1 200") && has(leads, "\"trading\":false") && third.promotions == 1,
            "a witness asked to lead: " + leads);
    keeps.role = ReplicationStatus::Role::Primary;
    third.set(keeps);
    witness.setReady(true);
    require(has(get(witness.port(), "/replication"), "\"role\":\"leading-witness\""), "/replication on a leading witness");
    const std::string ready = get(witness.port(), "/readyz");
    require(has(ready, "HTTP/1.1 503") && has(ready, "witness_leads_nobody_trades"), "/readyz on a leading witness: " + ready);
    require(has(get(witness.port(), "/metrics"), "\"replicationRole\":3"), "the gauge of a leading witness");
    require(has(post(witness.port(), ""), "promote an engine now") && third.promotions == 1, "a leading witness, again");
    witness.stop();

    // A node that replicates nothing.
    AdminServer single(engine, 0);
    single.setAdminToken(kToken);
    require(single.start(), "admin start");
    require(has(get(single.port(), "/replication"), "{\"role\":\"none\"}"), "/replication on a single node");
    require(has(post(single.port(), kGood), "HTTP/1.1 409"), "a single node took a promotion");
    single.stop();
    engine.stop();
    std::puts("PASS: POST /promote needs the token, the confirmation and a standby whose primary is "
              "gone; /replication and the gauges say where it stands");
    return 0;
}
