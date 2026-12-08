// DaySweepAmendRaceTest — the worker's unlocked reads of its own books race
// nothing while a session ends. For the Linux TSan lane; elsewhere a smoke and
// accounting test.
//
// WHAT WAS WRONG (round-1 gateway report). In async mode the worker reads a
// book without its lock where only the owner mutates it:
// reportAmendOutcome's getOrder (the order a refused modify or cancel-replace
// describes) and emitReject's sequence draw (an order refused at apply time).
// The session-end DAY sweep cancelled on the caller's thread under the book's
// lock, so those reads raced its writes — a data race TSan reports.
//
// WHAT IS PINNED. Amenders keep the workers refusing (a modify that grows an
// order, a cancel-replace by a non-owner, a market order over its notional cap)
// on DAY orders the session end is cancelling. Under TSan any off-worker
// mutation of the books shows as a race. Everywhere: endTradingSession counts
// every DAY order exactly once and leaves none, and every refusal is answered.

#include "MatchingEngine.h"
#include "OrderBook.h"

#include <atomic>
#include <cassert>
#include <cstdio>
#include <thread>
#include <vector>

using namespace OrderMatcher;

namespace {

constexpr SymbolId kSymbols = 4;
constexpr int kDayPerSymbol = 500;
constexpr ParticipantId kOwner = 7;
constexpr ParticipantId kStranger = 8;
constexpr ParticipantId kTaker = 9;

// Counts refusals the workers report, from any thread.
struct Refusals : EventListener {
    std::atomic<int> amend{0};
    std::atomic<int> notional{0};
    void onOrderUpdate(const OrderUpdate& u) override {
        if (u.rejectReason == RejectReason::FatFingerReject) notional.fetch_add(1);
        else if (u.rejectReason != RejectReason::None) amend.fetch_add(1);
    }
};

OrderId dayId(SymbolId s, int i) { return 1 + s * kDayPerSymbol + i; }

void round(int n) {
    MatchingEngine engine;
    std::vector<std::unique_ptr<Refusals>> listeners;
    for (SymbolId s = 0; s < kSymbols; ++s) {
        engine.addSymbol(s);
        engine.getOrderBook(s)->setCircuitBreakerThreshold(1e9);
        listeners.push_back(std::make_unique<Refusals>());
        engine.getOrderBook(s)->setEventListener(listeners.back().get());
    }
    engine.startAsync(2);
    int rested = 0;
    for (SymbolId s = 0; s < kSymbols; ++s)
        for (int i = 0; i < kDayPerSymbol; ++i)
            rested += engine.submitOrder(s, dayId(s, i), kOwner, Side::Sell, 10000 + i, 10,
                                         OrderType::Limit, 0, 0, TimeInForce::DAY).isAccepted();
    assert(rested == kSymbols * kDayPerSymbol);
    engine.waitForDrain();
    // Now, not before the orders above: any market order is over this cap. A
    // market order has no price to check at submit, so the worker refuses it
    // (checkBookValuedNotional, emitReject).
    for (SymbolId s = 0; s < kSymbols; ++s) {
        engine.setFatFingerLimits(s, 0, 0.0, 1);
        engine.setReferencePrice(s, 10000);
    }

    std::atomic<bool> go{false};
    std::atomic<bool> ended{false};
    std::atomic<int> submitted{0};
    std::atomic<OrderId> nextTakerId{10'000'000};
    std::vector<std::thread> amenders;
    for (SymbolId s = 0; s < kSymbols; ++s) {
        amenders.emplace_back([&, s] {
            while (!go.load(std::memory_order_acquire)) std::this_thread::yield();
            // At least one pass over the book, then until the session has ended.
            for (int pass = 0; pass == 0 || !ended.load(std::memory_order_acquire); ++pass) {
                for (int i = 0; i < kDayPerSymbol; ++i) {
                    const OrderId id = dayId(s, i);
                    int queued = 0;
                    queued += engine.submitModify(s, id, 20, kOwner).isAccepted();   // grows: refused
                    queued += engine.submitCancelReplace(s, id, 10001, 10, kStranger).isAccepted();
                    queued += engine.submitOrder(s, nextTakerId.fetch_add(1), kTaker, Side::Buy,
                                                 0, 10, OrderType::Market).isAccepted();
                    submitted.fetch_add(queued, std::memory_order_relaxed);
                }
            }
        });
    }
    size_t cancelled = 0;
    std::thread closer([&] {
        while (!go.load(std::memory_order_acquire)) std::this_thread::yield();
        std::vector<SymbolId> all;
        for (SymbolId s = 0; s < kSymbols; ++s) all.push_back(s);
        cancelled = engine.endTradingSession(all);
        ended.store(true, std::memory_order_release);
    });

    go.store(true, std::memory_order_release);
    closer.join();
    for (auto& t : amenders) t.join();
    engine.waitForDrain();

    int amendRefusals = 0, notionalRefusals = 0;
    size_t left = 0;
    for (SymbolId s = 0; s < kSymbols; ++s) {
        amendRefusals += listeners[s]->amend.load();
        notionalRefusals += listeners[s]->notional.load();
        engine.getOrderBook(s)->forEachOrderLocked([&](const Order&) { ++left; });
        assert(engine.getOrderBook(s)->getTradingState() == TradingState::PostClose);
    }
    std::printf("round %d: cancelled %zu, left %zu; %d queued, %d amend and %d notional "
                "refusals reported\n",
                n, cancelled, left, submitted.load(), amendRefusals, notionalRefusals);
    assert(cancelled == size_t(kSymbols) * kDayPerSymbol &&
           "the session end did not count every DAY order exactly once");
    assert(left == 0 && "a DAY order outlived the session end");
    // Every amendment and market order queued was refused and its refusal reported.
    assert(amendRefusals + notionalRefusals == submitted.load());
    assert(notionalRefusals > 0 && "no order was refused on the worker (emitReject untested)");
    engine.stopAsync();
}

}  // namespace

int main() {
    for (int n = 0; n < 5; ++n) round(n);
    std::puts("DaySweepAmendRaceTest passed");
    return 0;
}
