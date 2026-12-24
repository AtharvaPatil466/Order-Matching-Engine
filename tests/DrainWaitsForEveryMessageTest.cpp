// DrainWaitsForEveryMessageTest — waitForDrain() returns only once everything
// queued before it has been applied, while other threads keep submitting.
//
// A producer counts an order as submitted after its push. waitForDrain() used
// that count as its target, so an order the worker finished before its producer
// counted it stood in for the caller's own message, and the wait ended with that
// message still queued: a halt reported done that had not happened. Many
// producers on one worker, so some are preempted between the two steps; the
// old code failed 3 runs of 3 (5 to 22 early returns each).

#include "MatchingEngine.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <thread>
#include <vector>

using namespace OrderMatcher;

int main() {
    constexpr SymbolId kSymbol = 1;
    constexpr int kProducers = 16;
    constexpr auto kRunFor = std::chrono::seconds(3);

    MatchingEngine engine;
    engine.addSymbol(kSymbol);
    engine.startAsync(1);

    std::atomic<bool> stop{false};
    std::vector<std::thread> producers;
    for (int p = 0; p < kProducers; ++p) {
        producers.emplace_back([&engine, &stop, p] {
            // Cancels of orders that never existed: the cheapest message.
            for (OrderId id = 1; !stop.load(std::memory_order_relaxed); ++id) {
                engine.submitCancel(kSymbol, id, static_cast<ParticipantId>(p + 1));
                std::this_thread::yield();   // a short queue: thousands of state changes a second
            }
        });
    }

    uint64_t flips = 0, early = 0;
    const auto end = std::chrono::steady_clock::now() + kRunFor;
    while (std::chrono::steady_clock::now() < end) {
        const TradingState to = flips++ % 2 ? TradingState::Continuous : TradingState::Halted;
        if (engine.setTradingStateBatch({kSymbol}, to) != 1) {
            ++early;
            while (engine.getOrderBook(kSymbol)->getTradingState() != to) std::this_thread::yield();
        }
    }
    stop.store(true);
    for (auto& t : producers) t.join();
    engine.stopAsync();

    std::printf("%llu state changes, %llu returned before they were applied\n",
                static_cast<unsigned long long>(flips), static_cast<unsigned long long>(early));
    return early == 0 && flips > 0 ? 0 : 1;
}
