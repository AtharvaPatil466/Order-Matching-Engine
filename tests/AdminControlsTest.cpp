// AdminControlsTest — POST /controls over a real socket, on an engine that runs
// workers and a journal as OrderEngine does: a blocked participant's resting
// orders go and its new ones are refused, a halt stops a symbol or all of them,
// releasing one releases only that one, a restart keeps them, and nobody
// without the token, no replica and no deposed primary gets anything done.

#include "AdminServer.h"
#include "MatchingEngine.h"
#include "TempPath.h"

#include <cerrno>
#include <arpa/inet.h>
#include <cstdio>
#include <cstdlib>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <unistd.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

using namespace OrderMatcher;

namespace {

const std::string kToken = "not-a-real-token";
constexpr Price kPx = 1000000;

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
std::string post(uint16_t port, const std::string& query, const std::string& token = kToken) {
    return ask(port, "POST /controls" + query + " HTTP/1.1\r\n" + bearer(token) + "\r\n");
}
void refused(const std::string& reply, const char* status, const std::string& what) {
    require(has(reply, std::string("HTTP/1.1 ") + status), what + ": got " + reply);
}
void said(const std::string& reply, const std::string& state) {
    require(has(reply, "HTTP/1.1 200 OK") && has(reply, state), "wanted " + state + ", got " + reply);
}

RejectReason buy(MatchingEngine& e, SymbolId s, OrderId id, ParticipantId p) {
    const RejectReason r = e.submitOrder(s, id, p, Side::Buy, kPx, 10, OrderType::Limit).rejectReason;
    e.waitForDrain();
    return r;
}
size_t resting(MatchingEngine& e, SymbolId s) {
    size_t n = 0;
    e.getOrderBook(s)->forEachOrderLocked([&](const Order&) { ++n; });
    return n;
}

}  // namespace

int main() {
    const std::string journal = uniqueTempPath("controls.journal");
    {
        MatchingEngine engine;
        engine.addSymbol(1);
        engine.addSymbol(2);
        require(engine.enableJournal(journal, Journal::SyncPolicy::GroupCommit), "journal");
        engine.startAsync(2);
        AdminServer admin(engine, 0);
        admin.setAdminToken(kToken);
        bool deposed = false;
        admin.setDeposedCheck([&] { return deposed; });
        require(admin.start(), "admin start");
        const uint16_t port = admin.port();

        refused(post(port, "?halt=all"), "503", "a node that is not ready");
        admin.setReady(true);
        refused(post(port, "?halt=all", ""), "401", "no token");
        refused(post(port, "?halt=all", "wrong"), "401", "a wrong token");
        deposed = true;
        refused(post(port, "?halt=all"), "409", "a deposed primary");
        deposed = false;
        for (const char* bad : {"?", "?stop=1", "?halt", "?halt=", "?halt=1x", "?halt=-1", "?block=all",
                                "?block=", "?halt=1&halt=2", "?resume=99999999999999999999"})
            refused(post(port, bad), "400", bad);
        refused(post(port, "?halt=77"), "404", "an unknown symbol");
        refused(post(port, "?halt=4294967297"), "404", "a symbol past 32 bits");   // not symbol 1
        refused(post(port, "?block=" + std::to_string(MatchingEngine::MAX_PARTICIPANTS)), "404",
                "a participant past the last");
        said(get(port, "/controls"), R"({"allHalted":false,"haltedSymbols":[],"blockedParticipants":[]})");
        require(!has(get(port, "/controls?halt=all"), "true"), "a GET changed something");

        // Block: its orders go, on every symbol, and it can place no more.
        require(buy(engine, 1, 1, 7) == RejectReason::None && buy(engine, 2, 2, 7) == RejectReason::None &&
                    buy(engine, 1, 3, 8) == RejectReason::None, "orders before any control");
        said(post(port, "?block=7"), R"("blockedParticipants":[7])");
        require(resting(engine, 1) == 1 && resting(engine, 2) == 0, "only participant 8's order is left");
        require(buy(engine, 1, 4, 7) == RejectReason::KillSwitchActive, "a blocked participant's order");
        require(buy(engine, 1, 5, 8) == RejectReason::None, "another participant's order");

        // Halt one, halt all; releasing all leaves the one, and the block.
        said(post(port, "?halt=2"), R"("haltedSymbols":[2])");
        require(buy(engine, 2, 6, 8) == RejectReason::KillSwitchActive, "an order on a halted symbol");
        said(post(port, "?halt=all"), R"("allHalted":true)");
        require(buy(engine, 1, 7, 8) == RejectReason::KillSwitchActive, "an order while all is halted");
        said(post(port, "?resume=all"), R"({"allHalted":false,"haltedSymbols":[2],"blockedParticipants":[7]})");
        require(buy(engine, 1, 8, 8) == RejectReason::None, "an order after the resume");
        require(buy(engine, 1, 9, 7) == RejectReason::KillSwitchActive, "the block outlives the resume");
        admin.stop();
        engine.stopAsync();
    }
    {
        // A restart keeps them; then each is released.
        MatchingEngine engine;
        engine.addSymbol(1);
        engine.addSymbol(2);
        require(engine.enableJournal(journal, Journal::SyncPolicy::GroupCommit), "journal again");
        engine.replayJournal();
        engine.startAsync(2);
        AdminServer admin(engine, 0);
        admin.setAdminToken(kToken);
        admin.setReady(true);
        require(admin.start(), "admin start");
        const uint16_t port = admin.port();
        said(get(port, "/controls"), R"({"allHalted":false,"haltedSymbols":[2],"blockedParticipants":[7]})");
        require(buy(engine, 1, 20, 7) == RejectReason::KillSwitchActive, "blocked after a restart");
        said(post(port, "?unblock=7"), R"("blockedParticipants":[])");
        said(post(port, "?resume=2"), R"("haltedSymbols":[])");
        require(buy(engine, 2, 21, 7) == RejectReason::None, "released");
        admin.stop();
        engine.stopAsync();
    }
    std::remove(journal.c_str());
    {
        MatchingEngine engine;
        engine.addSymbol(1);
        AdminServer open(engine, 0);
        open.setAuthDisabled(true);
        open.setReady(true);
        require(open.start(), "admin start");
        refused(post(open.port(), "?halt=all"), "403", "a port without a token");
        open.stop();

        AdminServer replica(engine, 0);
        replica.setAdminToken(kToken);
        replica.setReady(true);
        replica.setReplication({[] { return ReplicationIdentity{"venue-1", "node-b", 0xabcd, 4}; },
                                [] {
                                    ReplicationStatus s;
                                    s.role = ReplicationStatus::Role::Standby;
                                    return s;
                                },
                                [](uint64_t&, std::string&) { return false; }, "unused"});
        require(replica.start(), "admin start");
        refused(post(replica.port(), "?halt=all"), "409", "a replica");
        replica.stop();
        require(!engine.getKillSwitch().engaged(), "a refused request changed the engine");
    }
    std::puts("AdminControlsTest passed");
    return 0;
}
