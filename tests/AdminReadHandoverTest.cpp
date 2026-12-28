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

#include "AdminServer.h"
#include "GatewayProcess.h"
#include "MatchingEngine.h"
#include "TempPath.h"

#include <atomic>
#include <cassert>
#include <cstdio>
#include <functional>
#include <string>
#include <thread>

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

}  // namespace

int main() {
    aReadWaitsForOneRequest();
    aKillSwitchHandsOverBetweenCancels();
    aReadThatWaitedOutAHaltRefuses();
    std::puts("AdminReadHandoverTest passed");
    return 0;
}
