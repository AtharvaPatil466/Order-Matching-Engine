// AdminReadHandoverTest — an admin read of a book waits for the request its
// worker is running, and for none of those queued behind it.
//
// The worker takes the book's lock again within nanoseconds of letting it go,
// so a reader asleep on it was woken too late, over and over: with
// --journal-sync immediate, whose appends sync under that lock, one read of a
// saturated book took seconds (benchmarks/AdminReadBenchmark). The worker now
// hands the book over between requests when a read is waiting.
//
// Nothing here is timed. A listener holds the worker inside a request, under
// the lock; orders are queued behind it; a read is seen to be waiting; the
// worker is let go. What the read then shows says how many requests ran first.
//
//   * /book, /audit, /auction and /otr show exactly the request in progress.
//   * A kill switch hands the book over between two of its cancels.
//   * A read that waited while the journal halted answers journal_halted, not
//     the order the halt left without a record on disk.
//   * /health and /readyz answer while a read waits; what else is asked queues
//     behind it, and past kMaxQueued is refused at once.
//   * A read of a book whose worker does not come back is answered book_busy
//     after a while, and holds nothing else that is asked; once the worker is
//     back the book is served again.

#include "AdminServer.h"
#include "GatewayProcess.h"
#include "MatchingEngine.h"
#include "TempPath.h"

#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <functional>
#include <string>
#include <thread>
#include <vector>

namespace OrderMatcher {
struct AdminServerTestAccess {
    static void setStuckWait(AdminServer& a, std::chrono::milliseconds wait) { a.stuckWait_ = wait; }
};
}  // namespace OrderMatcher

using namespace OrderMatcher;

namespace {

constexpr SymbolId      kSym    = 0;
constexpr ParticipantId kSeller = 7;
constexpr ParticipantId kBuyer  = 8;
constexpr Price         kPrice  = 100;
constexpr OrderId       kQueued = 2000;   // behind the request in progress
constexpr int           kRounds = 5;      // without the handover a read may still win one

// Holds the worker inside the first request that changes a `side` level.
struct Gate : EventListener {
    Side action{};
    std::atomic<bool> armed{false}, held{false}, open{false};
    std::function<void()> beforeLeaving;
    void onMarketData(const MarketDataUpdate& u) override {
        if (u.side != action || !armed.exchange(false)) return;
        held.store(true);
        while (!open.load()) std::this_thread::yield();
        if (beforeLeaving) beforeLeaving();
    }
};

void until(const std::function<bool()>& what) {
    while (!what()) std::this_thread::yield();   // ctest's timeout is the limit
}

struct Venue {
    MatchingEngine engine;
    AdminServer    admin{engine, 0};
    Gate           gate;

    explicit Venue(Side action) {
        engine.addSymbol(kSym);
        gate.action = action;
        engine.getOrderBook(kSym)->setEventListener(&gate);
    }
    void start() {
        engine.startAsync(1);
        admin.setAuthDisabled(true);
        assert(admin.start());
    }
    ~Venue() {
        admin.stop();
        engine.stopAsync();
    }
    void submit(OrderId id, ParticipantId who, Side side, Quantity qty, Price price = kPrice) {
        assert(engine.submitOrder(kSym, id, who, side, price, qty, OrderType::Limit).isAccepted());
    }
    // GET `path` while the worker is held, then let the worker go.
    std::string readAcrossTheGate(const std::string& path) {
        std::string body;
        std::thread reader([&] { body = gwtest::httpGet(admin.port(), path); });
        until([&] { return engine.getOrderBook(kSym)->readerWaiting(); });
        gate.open.store(true);
        reader.join();
        return body;
    }
};

// In an auction nothing trades, so each queued sell shows in every view: one
// more share offered, one more paired, one more order of the seller's.
void aReadWaitsForOneRequest() {
    const struct { const char* path; const char* expected; } kViews[] = {
        {"/book?symbolId=0", "\"asks\":[{\"price\":100,\"qty\":1,\"orders\":1}]"},
        {"/audit?symbolId=0", "\"asks\":[{\"price\":100,\"qty\":1,\"orders\":1}]"},
        {"/auction?symbolId=0", "\"pairedVolume\":1,"},
        {"/otr?participantId=7", "\"ordersSubmitted\":1,"},
    };
    for (int round = 0; round < kRounds; ++round) {
        for (const auto& view : kViews) {
            Venue v(Side::Buy);
            v.start();
            v.engine.setTradingStateBatch({kSym}, TradingState::AuctionOpen);
            v.gate.armed.store(true);
            v.submit(1, kSeller, Side::Sell, 1);
            v.submit(2, kBuyer, Side::Buy, kQueued);
            until([&] { return v.gate.held.load(); });
            for (OrderId id = 3; id < 3 + kQueued; ++id) v.submit(id, kSeller, Side::Sell, 1);

            const std::string body = v.readAcrossTheGate(view.path);
            if (body.find(view.expected) == std::string::npos) {
                std::printf("%s: %s\n", view.path, body.c_str());
                assert(false && "the read waited behind requests queued after it");
            }
        }
    }
}

void aKillSwitchHandsOverBetweenCancels() {
    constexpr OrderId kResting = 1000;
    for (int round = 0; round < kRounds; ++round) {
        Venue v(Side::Sell);
        v.start();
        for (OrderId id = 1; id <= kResting; ++id) v.submit(id, kSeller, Side::Sell, 1);
        v.engine.waitForDrain();
        v.gate.armed.store(true);
        std::thread kill([&] { v.engine.setKillSwitch(true); });
        until([&] { return v.gate.held.load(); });
        const std::string body = v.readAcrossTheGate("/book?symbolId=0");
        kill.join();
        const std::string left = "\"orders\":" + std::to_string(kResting - 1) + "}";
        if (body.find(left) == std::string::npos) {
            std::printf("/book: %s\n", body.c_str());
            assert(false && "the read waited for the rest of the sweep");
        }
    }
}

void aReadThatWaitedOutAHaltRefuses() {
    const std::string path = uniqueTempPath("admin_read_handover.wal");
    std::remove(path.c_str());
    {
        Venue v(Side::Buy);
        assert(v.engine.enableJournal(path));
        // Nothing commits by itself, so the order is recorded in memory only.
        v.engine.setStepEndHook([&](size_t) { (void)v.engine.syncJournalForReports(); });
        v.start();
        v.submit(1, kSeller, Side::Sell, 1, kPrice + 1);
        v.engine.waitForDrain();
        // The disk refuses the record of the order the book already holds.
        v.gate.beforeLeaving = [&] {
            std::remove(path.c_str());
            v.engine.commitJournal();
        };
        v.gate.armed.store(true);
        v.submit(2, kBuyer, Side::Buy, 1);
        until([&] { return v.gate.held.load(); });
        const std::string body = v.readAcrossTheGate("/book?symbolId=0");
        assert(v.engine.getJournal()->halted());
        if (body.find("journal_halted") == std::string::npos) {
            std::printf("/book: %s\n", body.c_str());
            assert(false && "a halted engine's book was served");
        }
    }
    std::remove(path.c_str());
}

void probesDoNotWaitForARead() {
    Venue v(Side::Buy);
    v.admin.setReady(true);
    v.start();
    v.gate.armed.store(true);
    v.submit(1, kBuyer, Side::Buy, 1);
    until([&] { return v.gate.held.load(); });
    std::thread reader([&] { (void)gwtest::httpGet(v.admin.port(), "/book?symbolId=0"); });
    until([&] { return v.engine.getOrderBook(kSym)->readerWaiting(); });

    // Were they to wait for the read, this would hang: the gate is shut.
    assert(gwtest::httpGet(v.admin.port(), "/health").find("\"ok\"") != std::string::npos);
    assert(gwtest::httpGet(v.admin.port(), "/readyz").find("\"ready\"") != std::string::npos);

    constexpr int kTooMany = 3;
    std::atomic<int> refused{0}, served{0};
    std::vector<std::thread> others;
    for (size_t i = 0; i < AdminServer::kMaxQueued + kTooMany; ++i)
        others.emplace_back([&] {
            const std::string body = gwtest::httpGet(v.admin.port(), "/version");
            (body.find("busy") != std::string::npos ? refused : served).fetch_add(1);
        });
    until([&] { return refused.load() == kTooMany; });
    assert(served.load() == 0);
    assert(gwtest::httpGet(v.admin.port(), "/health").find("\"ok\"") != std::string::npos);
    v.gate.open.store(true);
    reader.join();
    for (auto& t : others) t.join();
    assert(served.load() == static_cast<int>(AdminServer::kMaxQueued) && refused.load() == kTooMany);
}

void aReadOfAStuckBookLetsThePortGo() {
    Venue v(Side::Buy);
    AdminServerTestAccess::setStuckWait(v.admin, std::chrono::milliseconds(50));
    v.start();
    v.gate.armed.store(true);
    v.submit(1, kBuyer, Side::Buy, 1);
    until([&] { return v.gate.held.load(); });
    // Were the port held, each of these would hang: the gate is shut.
    for (const char* path : {"/book?symbolId=0", "/audit?symbolId=0", "/auction?symbolId=0", "/otr?participantId=8"})
        assert(gwtest::httpGet(v.admin.port(), path).find("book_busy") != std::string::npos);
    assert(gwtest::httpGet(v.admin.port(), "/controls").find("allHalted") != std::string::npos);
    v.gate.open.store(true);
    until([&] {
        return gwtest::httpGet(v.admin.port(), "/book?symbolId=0").find("\"orders\":1}") != std::string::npos;
    });
}

}  // namespace

int main() {
    aReadWaitsForOneRequest();
    aKillSwitchHandsOverBetweenCancels();
    aReadThatWaitedOutAHaltRefuses();
    probesDoNotWaitForARead();
    aReadOfAStuckBookLetsThePortGo();
    std::puts("AdminReadHandoverTest passed");
    return 0;
}
