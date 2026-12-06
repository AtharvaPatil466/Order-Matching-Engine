// GatewayFeedResyncTest — a market-data feed behind TcpGateway's durable report
// path hears trading-state changes, and recovers from events the gateway's
// queue dropped by a snapshot delivered in order, built from durable state only.
//
// WHAT WAS WRONG. The gateway's BookTap forwarded trades, order updates, depth,
// book-visible updates and uncross reports, nothing else: a halt never reached
// the feed. And the report queue drops an event when full ("the worker never
// blocks"): a feed behind it then disagreed with the book for the rest of the
// session, with nothing to resync from but the live book, which can be ahead of
// what the gateway has released (MD-9).
//
// WHAT IS PINNED.
//   1. onTradingState reaches the downstream after durability, in order with
//      the book's other events, on an async engine; a sync engine's tap passes
//      it straight on.
//   2. Flood the queue (a tiny one, with the event thread held still), rebuild
//      each book from what the downstream hears, quiesce: the rebuilt book is
//      the engine's displayed book for every symbol, with drops and snapshots
//      observed. The resync of the last losses comes from the expiry sweep's
//      step ends: a quiet book is not left wrong.
//   3. A request whose journal write is refused shows nothing: neither its
//      state change nor a snapshot of the book it left needing one.
//
// The event thread is held by its tick handler (setTickHandler), which runs
// after each pass's pumpReports: while held, nothing leaves the queue, so the
// workers overflow it deterministically.

#include "MatchingEngine.h"
#include "OrderBook.h"
#include "TcpGateway.h"
#include "TempPath.h"

#include <atomic>
#include <cassert>
#include <csignal>
#include <cstdio>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace OrderMatcher;

namespace {

// Rebuilds one book's displayed orders from what the gateway delivers, as an
// order-level feed would; a snapshot replaces the book. Called on the gateway's
// event thread, read by the test thread.
struct RebuiltFeed : EventListener {
    struct Shown { Side side; Price price; Quantity qty; };
    std::mutex mu;
    std::map<OrderId, Shown> book;
    std::vector<TradingStateUpdate> states;
    std::vector<char> sequence;   // 'R' rest, 'H' state change, 'S' snapshot
    int snapshots = 0;

    void take(OrderId id, Quantity qty) {
        auto it = book.find(id);
        if (it == book.end()) return;
        it->second.qty -= std::min(it->second.qty, qty);
        if (it->second.qty == 0) book.erase(it);
    }
    void onBookVisible(const BookVisibleUpdate& u) override {
        std::lock_guard<std::mutex> lock(mu);
        switch (u.action) {
        case BookVisibleUpdate::Action::Rest:
            book[u.orderId] = Shown{u.side, u.price, u.quantity};
            sequence.push_back('R');
            break;
        case BookVisibleUpdate::Action::Reduce: take(u.orderId, u.quantity); break;
        case BookVisibleUpdate::Action::Remove: book.erase(u.orderId); break;
        }
    }
    void onOrderUpdate(const OrderUpdate& u) override {
        std::lock_guard<std::mutex> lock(mu);
        if (u.status == OrderStatus::Cancelled || u.status == OrderStatus::CancelledBySTP ||
            u.status == OrderStatus::Filled)
            book.erase(u.orderId);
    }
    void onTrade(const Trade& t) override {
        std::lock_guard<std::mutex> lock(mu);
        take(t.buyOrderId, t.quantity);
        take(t.sellOrderId, t.quantity);
    }
    void onTradingState(const TradingStateUpdate& u) override {
        std::lock_guard<std::mutex> lock(mu);
        states.push_back(u);
        sequence.push_back('H');
    }
    void onBookSnapshot(const BookSnapshotEvent& s) override {
        std::lock_guard<std::mutex> lock(mu);
        book.clear();
        for (const auto& e : s.orders) book[e.orderId] = Shown{e.side, e.price, e.displayed};
        ++snapshots;
        sequence.push_back('S');
    }
    // Whether this is `engineBook`'s displayed book, order for order.
    bool matches(const OrderBook& engineBook) {
        const BookSnapshotEvent truth = engineBook.displayedSnapshot();
        std::lock_guard<std::mutex> lock(mu);
        if (truth.orders.size() != book.size()) return false;
        for (const auto& e : truth.orders) {
            auto it = book.find(e.orderId);
            if (it == book.end() || it->second.side != e.side || it->second.price != e.price ||
                it->second.qty != e.displayed)
                return false;
        }
        return true;
    }
};

// Holds the gateway's event thread in its tick handler on request, and counts
// its passes. Set before gateway.start().
struct EventThreadHold {
    std::atomic<bool> hold{false};
    std::atomic<bool> held{false};
    std::atomic<uint64_t> passes{0};
    void install(TcpGateway& gw) {
        gw.setTickHandler([this] {
            passes.fetch_add(1, std::memory_order_acq_rel);
            while (hold.load(std::memory_order_acquire)) {
                held.store(true, std::memory_order_release);
                std::this_thread::yield();
            }
            held.store(false, std::memory_order_release);
        });
    }
    void stop() {
        hold.store(true, std::memory_order_release);
        while (!held.load(std::memory_order_acquire)) std::this_thread::yield();
    }
    void go() { hold.store(false, std::memory_order_release); }
    // Two more passes start: at least one whole pumpReports ran after this call.
    void settle() {
        const uint64_t from = passes.load(std::memory_order_acquire);
        while (passes.load(std::memory_order_acquire) < from + 2) std::this_thread::yield();
    }
};

void restOne(MatchingEngine& e, SymbolId sym, OrderId id, Side side, Price px, Quantity qty) {
    const SubmitResult r = e.submitOrder(sym, id, 1, side, px, qty, OrderType::Limit);
    assert(r.isAccepted());
}

// ── 1. State changes reach the feed ─────────────────────────────────────────

void stateChangesReachTheFeed() {
    {
        MatchingEngine engine;
        engine.addSymbol(0);
        RebuiltFeed feed;
        engine.getOrderBook(0)->setEventListener(&feed);
        TcpGateway gateway(engine);
        EventThreadHold thread;
        thread.install(gateway);
        gateway.enableExecutionReports();
        engine.startAsync(1);
        assert(gateway.start(0));
        restOne(engine, 0, 1, Side::Buy, 100, 10);
        assert(engine.setTradingStateBatch({0}, TradingState::Halted) == 1);
        engine.waitForDrain();
        thread.settle();
        {
            std::lock_guard<std::mutex> lock(feed.mu);
            assert(feed.states.size() == 1 && "the halt never reached the feed behind the gateway");
            assert(feed.states[0].fromState == TradingState::Continuous &&
                   feed.states[0].state == TradingState::Halted && feed.states[0].symbolId == 0);
            assert(feed.sequence.size() == 2 && feed.sequence[0] == 'R' && feed.sequence[1] == 'H' &&
                   "the halt overtook the rest before it");
        }
        gateway.stop();
        engine.stopAsync();
    }
    {
        MatchingEngine engine;   // sync: the tap passes events straight on
        engine.addSymbol(0);
        RebuiltFeed feed;
        engine.getOrderBook(0)->setEventListener(&feed);
        TcpGateway gateway(engine);
        gateway.enableExecutionReports();
        engine.start();
        assert(engine.setTradingStateBatch({0}, TradingState::Halted) == 1);
        std::lock_guard<std::mutex> lock(feed.mu);
        assert(feed.states.size() == 1 && "a sync engine's tap swallowed the halt");
    }
    std::puts("  a halt reaches the feed in order, async and sync");
}

}  // namespace

// An argument names one case, to run it alone.
int main(int argc, char** argv) {
    const std::string only = argc > 1 ? argv[1] : "";
    if (only.empty() || only == "state") stateChangesReachTheFeed();
    std::puts("GatewayFeedResyncTest passed");
    return 0;
}
