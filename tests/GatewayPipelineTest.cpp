// GatewayPipelineTest — the order port's event thread serves every session
// while one session's request waits for its durability (lane pipeline).
//
// WHAT WAS WRONG. On an async engine TcpGateway::processMessage waited in
// engine.waitForDrain() after each accepted request, so the one thread that
// reads, answers and flushes every session sat out that request's journal
// sync, and every other worker's queue with it. With --report-store the same
// thread also ran the store's write and sync once per pass that released
// reports. While either ran, no other session was read or answered.
//
// WHAT IS PINNED. Each case runs OrderEngine's shape (async engine, Immediate
// journal, execution reports) and holds one thread on a latch, deterministic:
//   stepEnd: a request on worker 0 is held at its step end, between its
//            journal sync and its release (TcpGatewayTestAccess's step-end
//            window); a request on another symbol, another worker, is
//            answered meanwhile, and the held one once it is let go.
//   store:   the report store's sync is held before it starts (the store-sync
//            window); a second session's request is answered meanwhile, no
//            report reaches a socket before its record is synced, and both
//            sessions' reports arrive once it is let go.
//   resume:  a resume while a sync is held is answered at the stored end, the
//            replay runs meanwhile, and the report being synced reaches the
//            resumed session once, live, after it.
// Each case's 5-second receive timeout only turns a hang into a failure.

#include "GatewayStreamClient.h"
#include "MatchingEngine.h"
#include "ParticipantAuth.h"
#include "TempPath.h"

#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <utility>
#include <vector>
#include <sys/socket.h>

namespace OrderMatcher {
struct TcpGatewayTestAccess {
    static void setStepEndWindow(TcpGateway& g, std::function<void(size_t)> fn) {
        g.stepEndWindow_ = std::move(fn);
    }
    static void setStoreSyncWindow(TcpGateway& g, std::function<void()> fn) {
        g.storeSyncWindow_ = std::move(fn);
    }
};
}  // namespace OrderMatcher

using namespace OrderMatcher;

namespace {

// One thread stops at arrive() until release(); another waits for it to get there.
struct Hold {
    std::mutex mu;
    std::condition_variable cv;
    bool reached{false}, released{false};
    void arrive() {
        std::unique_lock<std::mutex> lock(mu);
        reached = true;
        cv.notify_all();
        cv.wait(lock, [&] { return released; });
    }
    void awaitArrival() {
        std::unique_lock<std::mutex> lock(mu);
        cv.wait(lock, [&] { return reached; });
    }
    void release() {
        std::lock_guard<std::mutex> lock(mu);
        released = true;
        cv.notify_all();
    }
};

OrderRequest restingBuy(ParticipantId p, SymbolId s, OrderId id) {
    OrderRequest r{};
    r.type = OrderRequest::Type::NewOrder;
    r.symbolId = s;
    r.orderId = id;
    r.participantId = p;
    r.side = Side::Buy;
    r.price = 100;
    r.qty = 10;
    r.orderType = OrderType::Limit;
    r.tif = TimeInForce::GTC;
    return r;
}

bool isAnswer(const GatewayResponse& r) { return r.type == kAck || r.type == kError; }

// A session that never logs in: V1 frames, answers and plain reports.
struct Plain {
    TestClient c;
    std::vector<GatewayResponse> reports;
    explicit Plain(uint16_t port) {
        CHECK(c.connect(port), "connect");
        c.setRecvTimeout(5);
    }
    // The next answer, keeping the reports before it; false if none came.
    bool answer(GatewayResponse& out) {
        while (c.recvResponse(out)) {
            if (isAnswer(out)) return true;
            reports.push_back(out);
        }
        return false;
    }
    bool awaitAccepted(OrderId id) {
        for (const auto& r : reports)
            if (r.type == kUpdate && r.orderId == id) return true;
        GatewayResponse r{};
        while (c.recvResponse(r)) {
            reports.push_back(r);
            if (r.type == kUpdate && r.orderId == id) return true;
        }
        return false;
    }
    // Nothing waiting on the socket right now.
    bool quiet() {
        char b;
        return ::recv(c.fd(), &b, 1, MSG_PEEK | MSG_DONTWAIT) < 0;
    }
};

struct Venue {
    MatchingEngine engine;
    TcpGateway gateway{engine};
    std::string journal = uniqueTempPath("gw_pipeline_journal");
    std::string store = uniqueTempPath("gw_pipeline_store");
    explicit Venue(bool withStore) {
        engine.addSymbol(0);
        engine.addSymbol(1);
        CHECK(engine.enableJournal(journal, Journal::SyncPolicy::Immediate), "journal");
        gateway.enableExecutionReports();
        std::string err;
        if (withStore) CHECK(gateway.openReportStore(store, err), err.c_str());
    }
    void start() {
        engine.startAsync(2);
        CHECK(engine.workerOf(0) != engine.workerOf(1), "the two symbols share a worker");
        CHECK(gateway.start(0), "gateway start");
    }
    ~Venue() {
        gateway.stop();
        engine.stopAsync();
        std::filesystem::remove(journal);
        std::filesystem::remove(store);
    }
};

void anotherWorkerIsAnsweredWhileAStepEndIsHeld() {
    Venue v(/*withStore=*/false);
    Hold hold;
    std::atomic<bool> armed{true};
    const size_t held = v.engine.workerOf(0);   // fixed before start: identity hash
    TcpGatewayTestAccess::setStepEndWindow(v.gateway, [&](size_t w) {
        if (w == held && armed.exchange(false)) hold.arrive();
    });
    v.start();
    Plain a(v.gateway.port()), b(v.gateway.port());
    CHECK(a.c.sendOrder(restingBuy(1, 0, 1)), "send a");
    hold.awaitArrival();
    CHECK(b.c.sendOrder(restingBuy(2, 1, 1)), "send b");
    GatewayResponse rb{};
    const bool bAnswered = b.answer(rb);
    hold.release();
    CHECK(bAnswered, "symbol 1's request is answered while symbol 0's step end is held");
    CHECK(rb.type == kAck && rb.orderId == 1, "and it is an Ack");
    GatewayResponse ra{};
    CHECK(a.answer(ra) && ra.type == kAck && ra.orderId == 1, "the held request's Ack follows");
    std::puts("PASS anotherWorkerIsAnsweredWhileAStepEndIsHeld");
}

void anotherSessionIsAnsweredWhileAStoreSyncIsHeld() {
    Venue v(/*withStore=*/true);
    Hold hold;
    std::atomic<bool> armed{true};
    TcpGatewayTestAccess::setStoreSyncWindow(v.gateway, [&] {
        if (armed.exchange(false)) hold.arrive();
    });
    v.start();
    Plain a(v.gateway.port()), b(v.gateway.port());
    CHECK(a.c.sendOrder(restingBuy(1, 0, 1)), "send a");
    GatewayResponse ra{};
    CHECK(a.answer(ra) && ra.type == kAck, "a's Ack");
    hold.awaitArrival();   // a's Accepted report is in the store, its sync held
    CHECK(b.c.sendOrder(restingBuy(2, 1, 1)), "send b");
    GatewayResponse rb{};
    const bool bAnswered = b.answer(rb);
    const bool aQuiet = a.quiet();
    hold.release();
    CHECK(bAnswered, "a second session is answered while the store's sync is held");
    CHECK(rb.type == kAck && rb.orderId == 1, "and it is an Ack");
    CHECK(aQuiet && a.reports.empty(), "no report reaches a socket before its record is synced");
    CHECK(a.awaitAccepted(1), "a's report arrives once the sync is let go");
    CHECK(b.awaitAccepted(1), "and b's");
    std::puts("PASS anotherSessionIsAnsweredWhileAStoreSyncIsHeld");
}

// A resume while a sync runs is answered at the stored end; the report being
// synced reaches the resuming session live, once, after the replay.
void aResumeDuringAStoreSyncEndsAtTheStoredEnd() {
    ParticipantAuth auth;
    auth.addCredential("p1", "s", {1});
    Venue v(/*withStore=*/true);
    v.gateway.setParticipantAuth(&auth);
    Hold hold;
    std::atomic<int> syncs{0};
    TcpGatewayTestAccess::setStoreSyncWindow(v.gateway, [&] {
        if (++syncs == 2) hold.arrive();
    });
    v.start();
    OrderMatcher::Session a(v.gateway.port(), "p1", "s");
    CHECK(a.request(restingBuy(1, 0, 1)).r.type == kAck, "order 1");
    CHECK(a.await([](const Frame& f) { return f.r.type == kUpdate && f.r.orderId == 1; }),
          "order 1's report, stored by the first sync");
    CHECK(a.request(restingBuy(1, 0, 2)).r.type == kAck, "order 2");
    hold.awaitArrival();   // order 2's report is being synced
    OrderMatcher::Session c(v.gateway.port(), "p1", "s");
    const Frame ack = c.resume(1, 0);
    const bool replayed = c.await(streamSeq(1, 1));
    hold.release();
    CHECK(ack.r.type == kAck && ack.r.sequenceId == 1,
          "the resume's end is the stored end, not the report being synced");
    CHECK(replayed, "number 1 is replayed while number 2 is being synced");
    CHECK(c.await(streamSeq(1, 2)), "number 2 reaches the resumed session once synced");
    std::vector<uint64_t> seen;
    for (const Frame& f : c.reports)
        if (f.tagged && f.stream.participant == 1) seen.push_back(f.stream.streamSeq);
    CHECK((seen == std::vector<uint64_t>{1, 2}), "1 then 2, once each");
    std::puts("PASS aResumeDuringAStoreSyncEndsAtTheStoredEnd");
}

}  // namespace

int main(int argc, char** argv) {
    // One case by name, or every case.
    const std::string only = argc > 1 ? argv[1] : "";
    const std::pair<const char*, void (*)()> cases[] = {
        {"stepEnd", anotherWorkerIsAnsweredWhileAStepEndIsHeld},
        {"store", anotherSessionIsAnsweredWhileAStoreSyncIsHeld},
        {"resume", aResumeDuringAStoreSyncEndsAtTheStoredEnd},
    };
    for (const auto& [name, run] : cases)
        if (only.empty() || only == name) run();
    return 0;
}
