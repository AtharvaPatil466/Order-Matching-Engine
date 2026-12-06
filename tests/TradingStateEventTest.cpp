// TradingStateEventTest — a book tells its listener when its trading state
// changes (EventListener::onTradingState), so an order-level feed can publish
// ITCH 'H'.
//
// WHAT WAS MISSING. The contract (TradingStateUpdate, onTradingState) existed
// and nothing fired it: a halt, a breaker trip, a reopen or a session
// transition changed the book with no event a feed could see.
//
// WHAT IS PINNED. Exactly one event per actual change, on every path that
// changes the state — a direct transition, a halt and its resume, the breaker
// trip inside an order, the volatility reopen, a session's PreOpen, the
// engine's batch path on async workers, the session end — carrying the state
// left and the state entered, fired after the change. None for a no-op
// transition, none for one the table refuses, none in replay.

#include "EventListener.h"
#include "MatchingEngine.h"
#include "OrderBook.h"
#include "TempPath.h"

#include <cassert>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <string>
#include <variant>
#include <vector>

using namespace OrderMatcher;

namespace {

constexpr Price kRef = 10000;

// Records every state change, and what the book said its state was when the
// event arrived (it must already be the new one). Workers call it in the
// async case, so it locks.
struct Recorder : EventListener {
    const OrderBook* book = nullptr;
    std::mutex mu;
    std::vector<TradingStateUpdate> changes;
    std::vector<TradingState> seenByListener;
    std::vector<char> sequence;   // 'T' trade, 'H' state change, in arrival order
    void onTradingState(const TradingStateUpdate& u) override {
        std::lock_guard<std::mutex> lock(mu);
        changes.push_back(u);
        sequence.push_back('H');
        if (book) seenByListener.push_back(book->getTradingState());
    }
    void onTrade(const Trade&) override {
        std::lock_guard<std::mutex> lock(mu);
        sequence.push_back('T');
    }
    size_t count() {
        std::lock_guard<std::mutex> lock(mu);
        return changes.size();
    }
};

bool accepted(const AddOrderResult& r) { return std::holds_alternative<OrderId>(r); }

void expectChange(Recorder& rec, size_t index, SymbolId sym, TradingState from, TradingState to) {
    std::lock_guard<std::mutex> lock(rec.mu);
    assert(rec.changes.size() > index && "a state change fired no event");
    const TradingStateUpdate& u = rec.changes[index];
    assert(u.symbolId == sym);
    assert(u.fromState == from && "the event named the wrong state left");
    assert(u.state == to && "the event named the wrong state entered");
    assert(u.timestamp != 0);
    if (rec.book) {
        assert(rec.seenByListener[index] == to && "the event fired before the change");
    }
}

// Halt, a refused edge, the resume, the breaker trip and the reopen.
void bookPaths() {
    OrderBook book(7);
    Recorder rec;
    rec.book = &book;
    book.setEventListener(&rec);

    assert(book.setTradingState(TradingState::Continuous));   // already there
    assert(rec.count() == 0 && "a no-op transition fired an event");

    assert(book.setTradingState(TradingState::Halted));
    assert(rec.count() == 1);
    expectChange(rec, 0, 7, TradingState::Continuous, TradingState::Halted);

    // A halt resumes only to the state it was entered from.
    assert(!book.setTradingState(TradingState::AuctionOpen));
    assert(rec.count() == 1 && "a refused transition fired an event");

    assert(book.setTradingState(TradingState::Continuous));
    assert(rec.count() == 2);
    expectChange(rec, 1, 7, TradingState::Halted, TradingState::Continuous);

    // The breaker trips inside an order whose print would leave the band.
    book.setCircuitBreakerThreshold(0.05);
    book.setReferencePrice(kRef);
    assert(accepted(book.addOrder(1, 1, Side::Sell, kRef + kRef / 10, 100, OrderType::Limit)));
    assert(accepted(book.addOrder(2, 2, Side::Buy, kRef + kRef / 10, 100, OrderType::Limit)));
    assert(book.getTradingState() == TradingState::VolatilityAuction);
    assert(rec.count() == 3 && "the breaker trip fired no event");
    expectChange(rec, 2, 7, TradingState::Continuous, TradingState::VolatilityAuction);

    // The reopen: the reopening cross prints, then the book is Continuous.
    assert(book.resumeVolatilityAuction());
    assert(rec.count() == 4);
    expectChange(rec, 3, 7, TradingState::VolatilityAuction, TradingState::Continuous);
    {
        std::lock_guard<std::mutex> lock(rec.mu);
        assert(rec.sequence.size() == 5 && rec.sequence[3] == 'T' && rec.sequence[4] == 'H' &&
               "the reopening cross must print before the state change it ends with");
    }
    assert(!book.resumeVolatilityAuction());   // not in one any more
    assert(rec.count() == 4);
    std::puts("  halt, resume, breaker trip and reopen each fire one event; a refusal none");
}

// A session: PreOpen, the opening auction, the open, the close.
void sessionPath() {
    OrderBook book(3);
    Recorder rec;
    rec.book = &book;
    book.setEventListener(&rec);
    assert(book.beginSession(20000));
    assert(book.setTradingState(TradingState::AuctionOpen));
    assert(book.setTradingState(TradingState::Continuous));
    assert(book.setTradingState(TradingState::PostClose));
    assert(!book.setTradingState(TradingState::Continuous));   // closed for the day
    assert(rec.count() == 4);
    expectChange(rec, 0, 3, TradingState::Continuous, TradingState::PreOpen);
    expectChange(rec, 1, 3, TradingState::PreOpen, TradingState::AuctionOpen);
    expectChange(rec, 2, 3, TradingState::AuctionOpen, TradingState::Continuous);
    expectChange(rec, 3, 3, TradingState::Continuous, TradingState::PostClose);
    std::puts("  a session's transitions each fire one event");
}

// The engine's batch path runs each transition on the book's worker.
void engineBatchPath() {
    MatchingEngine engine;
    engine.addSymbol(0);
    engine.addSymbol(1);
    Recorder r0, r1;
    r0.book = engine.getOrderBook(0);
    r1.book = engine.getOrderBook(1);
    engine.getOrderBook(0)->setEventListener(&r0);
    engine.getOrderBook(1)->setEventListener(&r1);
    engine.startAsync(2);

    assert(engine.setTradingStateBatch({0, 1}, TradingState::Halted) == 2);
    assert(engine.setTradingStateBatch({0, 1}, TradingState::Halted) == 2);       // no-op
    assert(engine.setTradingStateBatch({0, 1}, TradingState::AuctionOpen) == 0);   // refused
    assert(engine.setTradingStateBatch({0, 1}, TradingState::Continuous) == 2);
    assert(engine.endTradingSession({0, 1}) == 0);   // PostClose; no DAY orders to cancel
    engine.stopAsync();

    for (Recorder* rec : {&r0, &r1}) {
        assert(rec->count() == 3 && "one event per change, none for a no-op or a refusal");
        const SymbolId sym = rec == &r0 ? 0 : 1;
        expectChange(*rec, 0, sym, TradingState::Continuous, TradingState::Halted);
        expectChange(*rec, 1, sym, TradingState::Halted, TradingState::Continuous);
        expectChange(*rec, 2, sym, TradingState::Continuous, TradingState::PostClose);
    }
    std::puts("  the engine's batch path and the session end fire one event per book");
}

// A sync engine with durable acks puts its DurabilityGate between the book and
// the listener; the change still arrives, once its record is on disk.
void durableGatePassesItOn() {
    const std::string path = uniqueTempPath("trading_state_gate.wal");
    std::filesystem::remove(path);
    {
        MatchingEngine engine;
        engine.addSymbol(0);
        Recorder rec;
        engine.getOrderBook(0)->setEventListener(&rec);
        assert(engine.enableJournal(path, Journal::SyncPolicy::Immediate));
        assert(engine.enableDurableClientAcks(true));
        engine.start();
        assert(engine.setTradingStateBatch({0}, TradingState::Halted) == 1);
        assert(rec.count() == 1 && "the durability gate swallowed the state change");
        expectChange(rec, 0, 0, TradingState::Continuous, TradingState::Halted);
    }
    std::filesystem::remove(path);
    std::puts("  a sync engine's durability gate passes the change on");
}

// Replay re-applies journaled transitions without announcing them.
void replayIsSilent() {
    const std::string path = uniqueTempPath("trading_state_event.wal");
    std::filesystem::remove(path);
    {
        MatchingEngine live;
        live.addSymbol(0);
        assert(live.enableJournal(path, Journal::SyncPolicy::Immediate));
        live.start();
        assert(live.setTradingStateBatch({0}, TradingState::Halted) == 1);
        assert(live.setTradingStateBatch({0}, TradingState::Continuous) == 1);
        assert(live.setTradingStateBatch({0}, TradingState::AuctionOpen) == 1);
    }
    MatchingEngine restarted;
    restarted.addSymbol(0);
    Recorder rec;
    restarted.getOrderBook(0)->setEventListener(&rec);
    assert(restarted.enableJournal(path, Journal::SyncPolicy::Immediate));
    restarted.replayJournal();
    assert(restarted.getOrderBook(0)->getTradingState() == TradingState::AuctionOpen &&
           "replay did not restore the state, so this test proves nothing");
    assert(rec.count() == 0 && "replay announced a transition");

    OrderBook book(1);
    Recorder direct;
    book.setEventListener(&direct);
    book.setReplayMode(true);
    assert(book.setTradingState(TradingState::Halted));
    assert(direct.count() == 0 && "a book in replay mode announced a transition");
    std::filesystem::remove(path);
    std::puts("  replay is silent");
}

}  // namespace

int main() {
    bookPaths();
    sessionPath();
    engineBatchPath();
    durableGatePassesItOn();
    replayIsSilent();
    std::puts("TradingStateEventTest passed");
    return 0;
}
