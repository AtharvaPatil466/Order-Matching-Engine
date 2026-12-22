#pragma once

#include "Types.h"

namespace OrderMatcher {

// Forward declarations
struct Trade;
struct OrderUpdate;
struct MarketDataUpdate;
struct BookVisibleUpdate;
struct UncrossReport;
struct TradingStateUpdate;
struct BookSnapshotEvent;
struct Order;

// Virtual interface replacing std::function callbacks.
// Zero-cost dispatch via vtable — no heap allocation, no type erasure overhead.
// The matching engine and order book call through this interface on every trade,
// order update, and market data change.
//
// Users subclass and override only the events they care about.
// Default implementations are no-ops for convenience.

class EventListener {
public:
    virtual ~EventListener() = default;

    // Called on every trade execution
    virtual void onTrade(const Trade& /*trade*/) {}

    // Called on every order status change (accept, fill, cancel, reject)
    virtual void onOrderUpdate(const OrderUpdate& /*update*/) {}

    // Called on every book change (add, modify, delete price level)
    virtual void onMarketData(const MarketDataUpdate& /*update*/) {}

    // Called when the PUBLICLY DISPLAYED book changes at order granularity.
    //
    // Distinct from onOrderUpdate, which is the private owner-facing channel:
    // that one fires for hidden orders and reports true size, because the
    // order's owner is entitled to both. This one is the public projection —
    // hidden orders never appear on it, and icebergs report only their current
    // slice. An order-level market-data feed (ITCH) must be driven from HERE,
    // not from onOrderUpdate, or it rebroadcasts private state to the world.
    virtual void onBookVisible(const BookVisibleUpdate& /*update*/) {}

    // Called once per uncross that printed, after its onTrade calls (each of
    // which carries Trade::auctionCross). Not called in a silent replay.
    virtual void onUncross(const UncrossReport& /*report*/) {}

    // Called once per actual trading-state change, under the book lock, after
    // the change. Not called in a silent replay. See TradingStateUpdate.
    virtual void onTradingState(const TradingStateUpdate& /*update*/) {}

    // A consistent cut of the displayed book (see BookSnapshotEvent). The book
    // never fires this itself: whoever orders the book's events (the gateway's
    // durable report path) produces it, after the events it supersedes.
    virtual void onBookSnapshot(const BookSnapshotEvent& /*snapshot*/) {}

    // Fired on the engine listener only (OrderBook::setEngineListener), and not
    // in replay: `qty` of this participant's working quantity on `side` left
    // the book without trading. The reservation ledger's way back; see
    // OrderBook::releaseWorking.
    virtual void onWorkingReleased(ParticipantId /*participant*/, Side /*side*/,
                                   Quantity /*qty*/) {}

    // Engine listener only, not in replay, under the book lock: a replace or
    // modify of `order` that passed the book's own checks, about to give it
    // `newPrice` and a total of `newTotal` with `newLeaves` working. None lets
    // it through, with any growth in leaves already reserved; anything else
    // refuses it and the order stays as it was.
    virtual RejectReason onAmend(const Order& /*order*/, Price /*newPrice*/,
                                 Quantity /*newTotal*/, Quantity /*newLeaves*/) {
        return RejectReason::None;
    }
};

// Null listener singleton — avoids nullptr checks on hot path.
// All methods are no-ops (base class defaults).
inline EventListener& nullListener() {
    static EventListener instance;
    return instance;
}

} // namespace OrderMatcher
