// AdminControlsTest — POST /controls over a real socket, on an engine that runs
// workers and a journal as OrderEngine does: a blocked participant's resting
// orders go and its new ones are refused, a halt stops a symbol or all of them,
// releasing one releases only that one, a restart keeps them, and nobody
// without the token, no replica and no deposed primary gets anything done.
// Behind a worker, or a journal, that does not finish, a control is answered 202
// all the same: what it refuses is refused, the other workers' cancels are made,
// the port goes on, and asking again says 200 only once it is done and stored.
// Threads are held on latches, so nothing here is a race won by sleeping.

#include "AdminServer.h"
#include "MatchingEngine.h"
#include "TempPath.h"

#include <cerrno>
#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <latch>
#include <mutex>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

namespace OrderMatcher {
struct AdminServerTestAccess {
    static void setControlWait(AdminServer& a, std::chrono::milliseconds wait) { a.controlWait_ = wait; }
};
struct MatchingEngineTestAccess {
    static std::mutex& journalMutex(MatchingEngine& e) { return e.journalMutex_; }
};
}  // namespace OrderMatcher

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

// Each ask waits for the change again, so this is no busy loop.
void untilDone(uint16_t port, const std::string& query, const std::string& state) {
    std::string reply;
    for (int i = 0; i < 600 && !has(reply, "HTTP/1.1 200 OK"); ++i) reply = post(port, query);
    said(reply, state);
}

// Two workers, a journal, and a step-end hook that syncs, as the order port has
// them; worker 0 (symbol 2) can be held at its step end.
struct Venue {
    std::string journal = uniqueTempPath("controls_stuck.journal");
    MatchingEngine engine;
    std::latch reached{1}, released{1};
    std::atomic<bool> armed{false};
    AdminServer admin{engine, 0};
    uint16_t port{0};

    Venue() {
        engine.addSymbol(1);
        engine.addSymbol(2);
        require(engine.enableJournal(journal, Journal::SyncPolicy::GroupCommit), "journal");
        engine.setStepEndHook([this](size_t w) {
            if (w == engine.workerOf(2) && armed.exchange(false)) {
                reached.count_down();
                released.wait();
            }
            (void)engine.syncJournalForReports();
        });
        engine.startAsync(2);
        require(engine.workerOf(1) != engine.workerOf(2), "a worker each");
        admin.setAdminToken(kToken);
        AdminServerTestAccess::setControlWait(admin, std::chrono::milliseconds(200));
        admin.setReady(true);
        require(admin.start(), "admin start");
        port = admin.port();
    }
    ~Venue() {
        admin.stop();
        engine.stopAsync();
        std::remove(journal.c_str());
    }
    RejectReason submit(SymbolId s, OrderId id, ParticipantId p) {
        return engine.submitOrder(s, id, p, Side::Buy, kPx, 10, OrderType::Limit).rejectReason;
    }
    void hold(SymbolId s = 2) {
        armed = true;
        require(submit(s, 100, 9) == RejectReason::None, "the order the worker sticks in");
        reached.wait();
    }
};

void aStuckWorkerDoesNotHoldTheAdminPort() {
    Venue v;
    require(buy(v.engine, 1, 1, 7) == RejectReason::None && buy(v.engine, 2, 2, 7) == RejectReason::None,
            "orders before the block");
    v.hold();
    const std::string reply = post(v.port, "?block=7");
    refused(reply, "202", "a block behind a stuck worker");
    require(has(reply, "\"pending\":\"block 7\"") && has(reply, "\"blockedParticipants\":[7]"), reply);
    // The other worker may be slow as well, on a busy host; the stuck one is stuck.
    const std::string stuck = std::to_string(v.engine.workerOf(2));
    require(has(reply, "\"unsweptWorkers\":[" + stuck + "]") || has(reply, "\"unsweptWorkers\":[0,1]"), reply);
    require(v.submit(1, 3, 7) == RejectReason::KillSwitchActive, "blocked at once");
    for (int i = 0; i < 600 && resting(v.engine, 1) != 0; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    require(resting(v.engine, 1) == 0, "the worker that can has cancelled");
    require(resting(v.engine, 2) == 2, "the stuck one has not");

    // The port goes on, for the next participant too.
    said(get(v.port, "/controls"), R"("blockedParticipants":[7])");
    refused(post(v.port, "?block=8"), "202", "a second block");
    require(v.submit(1, 4, 8) == RejectReason::KillSwitchActive, "and it is in force");
    refused(post(v.port, "?block=7"), "202", "asked again, still not done");
    // Released now, its sweep would cancel what it sends afterwards.
    refused(post(v.port, "?unblock=7"), "409", "an unblock before the block is done");

    v.released.count_down();
    untilDone(v.port, "?block=7", R"("blockedParticipants":[7,8])");
    require(resting(v.engine, 2) == 1, "200: every book is swept, participant 9's order left");
    untilDone(v.port, "?unblock=7", R"("blockedParticipants":[8])");
    std::puts("PASS aStuckWorkerDoesNotHoldTheAdminPort");
}

// A halt and its release, both behind the stuck worker, end as asked last.
void aHaltAndItsReleaseBehindAStuckWorker() {
    Venue v;
    v.hold();
    const std::string reply = post(v.port, "?halt=2");
    refused(reply, "202", "a halt behind a stuck worker");
    require(has(reply, "\"pending\":\"halt 2\"") && !has(reply, "unsweptWorkers"), reply);
    require(v.submit(2, 3, 8) == RejectReason::KillSwitchActive, "halted for new orders at once");
    refused(post(v.port, "?resume=2"), "202", "its release");
    v.released.count_down();
    untilDone(v.port, "?resume=2", R"("haltedSymbols":[])");
    require(v.engine.getOrderBook(2)->getTradingState() == TradingState::Continuous, "the book trades again");
    std::puts("PASS aHaltAndItsReleaseBehindAStuckWorker");
}

// The process dies with a halt, or its release, still queued for the stuck
// worker, and another change journaled since. That record must not call the book
// halted, or released: asked again after the restart, 200 has to mean it.
void aRestartBeforeAStuckHaltOrReleaseIsMade(bool release) {
    const std::string copy = uniqueTempPath("controls_stuck_copy.journal");
    {
        Venue v;
        if (release) untilDone(v.port, "?halt=2", R"("haltedSymbols":[2])");
        v.hold(0);   // on the same worker, and not halted
        refused(post(v.port, release ? "?resume=2" : "?halt=2"), "202", "behind a stuck worker");
        v.engine.getKillSwitch().throttle(7, 0.0);   // what ?block=7 does first
        require(v.engine.syncJournalForReports(), "the journal takes it");
        std::filesystem::copy_file(v.journal, copy, std::filesystem::copy_options::overwrite_existing);
        v.released.count_down();
    }
    MatchingEngine engine;
    engine.addSymbol(1);
    engine.addSymbol(2);
    require(engine.enableJournal(copy, Journal::SyncPolicy::GroupCommit), "the journal as it was");
    engine.replayJournal();
    engine.startAsync(2);
    require(engine.getKillSwitch().isThrottled(7), "the later change is there");
    release ? engine.getKillSwitch().unhaltSymbol(2) : engine.getKillSwitch().haltSymbol(2);
    require(engine.getOrderBook(2)->getTradingState() ==
                (release ? TradingState::Continuous : TradingState::Halted),
            release ? "released again, the book trades" : "halted again, the book is halted");
    engine.stopAsync();
    std::remove(copy.c_str());
    std::printf("PASS aRestartBeforeAStuckHaltOrReleaseIsMade (%s)\n", release ? "release" : "halt");
}

// The process dies once one worker has halted its book and the other, stuck, has
// not. The restart must know whose halt that was, or nobody could release it.
void aHaltHalfMadeAtARestartCanBeReleased() {
    const std::string copy = uniqueTempPath("controls_half_copy.journal");
    {
        Venue v;
        v.hold();
        refused(post(v.port, "?halt=all"), "202", "behind a stuck worker");
        while (v.engine.getOrderBook(1)->getTradingState() != TradingState::Halted) std::this_thread::yield();
        require(v.engine.syncJournalForReports(), "the journal takes it");
        std::filesystem::copy_file(v.journal, copy, std::filesystem::copy_options::overwrite_existing);
        v.released.count_down();
    }
    MatchingEngine engine;
    engine.addSymbol(1);
    engine.addSymbol(2);
    require(engine.enableJournal(copy, Journal::SyncPolicy::GroupCommit), "the journal as it was");
    engine.replayJournal();
    engine.startAsync(2);
    const auto state = [&](SymbolId s) { return engine.getOrderBook(s)->getTradingState(); };
    require(state(1) == TradingState::Halted, "the halt that was made is kept");
    engine.getKillSwitch().globalHalt();
    require(state(1) == TradingState::Halted && state(2) == TradingState::Halted, "asked again, all are halted");
    engine.getKillSwitch().releaseGlobalHalt();
    require(state(1) == TradingState::Continuous && state(2) == TradingState::Continuous, "released, all trade");
    engine.stopAsync();
    std::remove(copy.c_str());
    std::puts("PASS aHaltHalfMadeAtARestartCanBeReleased");
}

// A write that does not return, under a policy that holds the journal for it.
void aStuckJournalDoesNotHoldTheAdminPort() {
    Venue v;
    require(buy(v.engine, 1, 1, 7) == RejectReason::None, "an order before the block");
    {
        std::lock_guard<std::mutex> disk(MatchingEngineTestAccess::journalMutex(v.engine));
        const std::string reply = post(v.port, "?block=7");
        refused(reply, "202", "a block the journal has not taken");
        require(has(reply, "\"unsweptWorkers\":[0,1]"), "no worker has swept: " + reply);
        require(v.submit(1, 2, 7) == RejectReason::KillSwitchActive, "blocked at once");
    }
    untilDone(v.port, "?block=7", R"("blockedParticipants":[7])");
    require(resting(v.engine, 1) == 0, "200: swept");
    std::puts("PASS aStuckJournalDoesNotHoldTheAdminPort");
}

}  // namespace

int main() {
    aStuckWorkerDoesNotHoldTheAdminPort();
    aHaltAndItsReleaseBehindAStuckWorker();
    aRestartBeforeAStuckHaltOrReleaseIsMade(false);
    aRestartBeforeAStuckHaltOrReleaseIsMade(true);
    aHaltHalfMadeAtARestartCanBeReleased();
    aStuckJournalDoesNotHoldTheAdminPort();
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
