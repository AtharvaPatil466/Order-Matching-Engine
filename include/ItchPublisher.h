#pragma once

// ItchPublisher — converts one OrderBook's engine events into ITCH 5.0 wire
// frames. Bound to a single OrderBook at construction (so it knows its symbol
// and can look up resting orders for the side/price the EventListener path
// doesn't surface); fan out via MultiplexListener for a full multi-symbol feed.
// Sink `void(std::string_view)` is transport-agnostic: tests accumulate to a
// string, production wires to UDP multicast or the SHM fan-out.
//
// Mapping (per ITCH 5.0):
//   onBookVisible(Rest), id unknown       → 'A' AddOrder
//   onBookVisible(Rest), id already live  → 'D' then 'A' (iceberg slice refresh:
//                                            the new slice is a new arrival at
//                                            the back of the queue)
//   onBookVisible(Reduce)                 → 'X' OrderCancel (shares removed)
//   onTrade                               → 'E' Executed (per live side), or
//                                            'C' Executed With Price when the
//                                            fill is away from the announced
//                                            price; an auction-cross fill is
//                                            always a non-printable 'C'
//   onUncross                             → one 'Q' Cross Trade: the cross's
//                                            price and volume, counted once
//   onOrderUpdate(Filled, remaining=0)    → 'D' Delete (order off the book)
//   onOrderUpdate(Cancelled)              → 'D' Delete
//   onOrderUpdate(Rejected)               → nothing (rejects are private)
//   onOrderUpdate(PartiallyFilled)        → nothing ('E' was the public event)
//
// Adds are driven by onBookVisible, NOT onOrderUpdate(Accepted). Accepted is
// the private owner ack: it fires for hidden orders, reports an iceberg's true
// size rather than its slice, and fires before matching — so a feed built on it
// broadcasts the full incoming size of an order that may never rest. Publishing
// from the displayed-book channel instead means hidden and reserve quantity
// never reach the wire at all.
//
// Live order IDs are tracked internally so 'D' only follows a prior 'A', and
// 'E' only fires for sides we publicly announced. That same rule is what keeps
// hidden orders off the feed end-to-end: they are never 'A'-announced, so their
// executions and deletes find no tracked id and are dropped.
//
// Threading (P3-1): synchronous by default — engine calls serialize the frame
// and invoke the sink inline on the matching thread. enableAsyncPublishing()
// decouples it: engine-facing calls only push a small POD RawEvent onto a
// lock-free MPSC ring (MpscQueue) and a dedicated worker thread drains it, runs
// the live-order state machine, serializes, and invokes the sink. MPSC because
// the matching thread (A/E/D) and control thread (S/R/H/Q) are independent
// producers; the single consumer keeps the live-order map lock-free.
// Lifecycle: stopAsyncPublishing() may race live producers — an admission gate
// keeps them out of the ring while it is drained and freed (LF-5). Destruction
// still needs every event source quiesced first; the worker drains on stop.
//
// Loss (MD-9). Two ways back, one per mode:
//  - Behind the gateway (the binary) the publisher is a book's downstream
//    listener on the gateway's event thread, in SYNC mode. The gateway's queue
//    drops an event when full, so the live book can be ahead of what has been
//    delivered; the publisher therefore never reads the book to resync. It
//    resyncs only from a BookSnapshotEvent delivered in order
//    (onBookSnapshot): an 'S' ITCH_SE_RESYNC marker, a 'D' for every order the
//    feed announced, an 'H' with the snapshot's state, then an 'A' for every
//    snapshot entry in the snapshot's (priority) order.
//  - In ASYNC mode (a library user that attaches the publisher to the book
//    itself) an event that finds the ring full is dropped and marks a resync.
//    The worker then takes the book's lock (the book dispatches under it, so
//    the matching thread can add nothing meanwhile), drains what was queued
//    before the cut, and encodes the 'S' marker, a 'D' for every order the
//    feed announced and an 'A' for every displayed order in priority order;
//    it sends them once the lock is released, so the sink never runs under
//    it. A snapshot delivered in async mode only marks this resync: the ring
//    carries PODs, not books.
// ponytail: the self-resync cuts the live book under its lock, which is right
// only when every event reaches this publisher under that lock. A source that
// releases events later (the gateway's durable report path, MatchingEngine's
// durable client acks) can land events on either side of that cut and
// double-apply them on the wire, so such a source drives the publisher in
// sync mode and supplies the cut itself as a BookSnapshotEvent. If async mode
// is ever needed behind one, carry the snapshot through the ring (a pointer to
// a heap copy) instead of reading the book.
//
// In SYNC mode that MPSC framing is a statement about the ring only, not a
// licence: serializeAndSend() — and therefore the sink — runs on the calling
// thread, so two callers means two threads in liveOrders_ and in whatever the
// sink owns. Downstream, MoldUDP64Publisher now asserts in debug builds that
// its sequence counter is only ever advanced from one thread (MoldUDP64.h,
// assertPublishThread()), so adding a second synchronous publish site fails
// loudly there instead of silently corrupting the wire.

#include "EventListener.h"
#include "ItchProtocol.h"
#include "MpscQueue.h"
#include "OrderBook.h"
#include "Types.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string_view>
#include <thread>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace OrderMatcher {

class ItchPublisher : public EventListener {
public:
    using SendBytes = std::function<void(std::string_view)>;
    using ClockFn   = std::function<uint64_t()>;

    // MD-8: the book refuses at admission what ITCH's 32-bit fields cannot
    // carry. ponytail: never cleared — a book that once fed ITCH keeps the
    // limit; clear it with book.setItchFieldLimits(false) if that matters.
    ItchPublisher(OrderBook& book, SendBytes send)
        : book_(book), send_(std::move(send)) { book_.setItchFieldLimits(true); }

    ~ItchPublisher() override { stopAsyncPublishing(); }

    ItchPublisher(const ItchPublisher&)            = delete;
    ItchPublisher& operator=(const ItchPublisher&) = delete;

    // Inject a clock for deterministic test assertions. The default is
    // nanoseconds since UTC midnight from system_clock — the time of day
    // ITCH's 48-bit timestamp carries. (It was steady_clock: time since
    // boot, which is no time of day — MD-16.) A venue on another day
    // boundary (Nasdaq uses US Eastern) injects its own. The timestamp is
    // captured on the caller thread at event time (so async serialization
    // preserves it); set the clock before any traffic / before
    // enableAsyncPublishing().
    void setClock(ClockFn clock) { clock_ = std::move(clock); }

    // ── P3-1: off-thread (decoupled) publishing ─────────────────────
    // Spin up the dedicated publisher thread and route every subsequent
    // event through the lock-free ring instead of serializing inline.
    // Idempotent. `ringCapacity` must be a power of two (MpscQueue
    // requirement); the default is generous enough that a keeping-up
    // consumer never drops under normal load.
    void enableAsyncPublishing(size_t ringCapacity = (size_t{1} << 16)) {
        if (async_.load(std::memory_order_acquire)) return;
        ring_ = std::make_unique<MpscQueue<RawEvent>>(ringCapacity);
        running_.store(true, std::memory_order_release);
        async_.store(true, std::memory_order_release);
        worker_ = std::thread(&ItchPublisher::publisherLoop, this);
    }

    // Stop the worker and revert to inline publishing. Drains whatever
    // is still queued (single-threaded once the worker is joined) so no
    // captured event is lost. Safe to call when async was never enabled.
    //
    // LF-5: closes the ring's admission gate first and waits out producers
    // already inside a push, so none can push into the ring once it is
    // drained and freed. A producer that arrives meanwhile waits in dispatch()
    // until this returns, then publishes inline after the drained backlog.
    //
    // A producer publishes from inside the book's own operations, so it reaches
    // dispatch() holding the book lock, and a resync (MD-9) takes that lock.
    // The gate therefore closes only once this thread holds the book lock:
    // closing it first left a producer waiting at the gate with the lock held
    // while the worker's or this thread's resync waited for the lock
    // (ItchStopResyncDeadlockTest). The worker is joined with the gate open, so
    // nothing waits on the gate while it may be resyncing.
    void stopAsyncPublishing() {
        if (!async_.load(std::memory_order_acquire)) return;
        running_.store(false, std::memory_order_release);
        if (worker_.joinable()) worker_.join();

        std::vector<std::string> frames;
        capture_ = &frames;
        book_.withBookLock([&] {
            // Under the book lock no book-side producer is inside dispatch();
            // the gate waits out the rest (control-thread events), which hold
            // no lock.
            ringGate_.fetch_or(kRingClosed, std::memory_order_acq_rel);
            while (ringGate_.load(std::memory_order_acquire) != kRingClosed) {
                std::this_thread::yield();
            }
            if (ring_) {
                if (resyncPending_.load(std::memory_order_acquire)) resyncLocked();
                RawEvent e;
                while (ring_->pop(e)) serializeAndSend(e);
                ring_.reset();
            }
        });
        capture_ = nullptr;
        for (const std::string& f : frames) send_(f);
        // Off only now: a producer that reads it off publishes inline at once,
        // so it must not overtake these frames or race on capture_.
        async_.store(false, std::memory_order_release);
        // A producer that arrived meanwhile publishes inline, after these.
        // Clear only the bit: a store(0) erased the count of a producer between
        // its two gate RMWs, and its decrement then wrapped into "closed".
        ringGate_.fetch_and(~kRingClosed, std::memory_order_release);
    }

    bool     asyncEnabled()   const { return async_.load(std::memory_order_acquire); }
    // Events the matching/control thread could not enqueue because the
    // ring was full (consumer fell behind). Non-zero means market data
    // was dropped — size the ring larger or speed up the sink. Each loss is
    // followed by a resync on the wire (see the header comment).
    uint64_t droppedEvents()  const { return droppedEvents_.load(std::memory_order_relaxed); }
    // Events drained + serialized by the worker (async) or inline (sync).
    uint64_t eventsProcessed() const { return eventsProcessed_.load(std::memory_order_relaxed); }

    // Emit a 'S' (SystemEvent) bookend manually. Subscribers expect
    // these at session boundaries (start/end of market, halts); the
    // publisher has no concept of "session" so it doesn't generate
    // these autonomously.
    void publishSystemEvent(char eventCode) {
        if (!send_) return;
        RawEvent e;
        e.kind = RawEvent::Kind::SystemEvent;
        e.c0   = eventCode;
        e.ts   = now();
        dispatch(e);
    }

    // Emit a 'R' (Stock Directory) for this publisher's book. Real
    // venues publish these at the start of a trading session so
    // subscribers know which symbols are listed before any 'A'
    // arrives. Default field values reflect a typical equity
    // symbol; override per book if needed.
    void publishStockDirectory(char marketCategory = 'Q',
                               char financialStatus = 'N',
                               uint32_t roundLotSize = 100,
                               char roundLotsOnly = 'N') {
        if (!send_) return;
        RawEvent e;
        e.kind = RawEvent::Kind::StockDirectory;
        e.c0   = marketCategory;
        e.c1   = financialStatus;
        e.u32  = roundLotSize;
        e.reason4[0] = roundLotsOnly;
        e.ts   = now();
        dispatch(e);
    }

    // Emit a 'H' (Trading Action) for `state`. onTradingState() calls this
    // with the state the event names, so behind the gateway the wire says the
    // state the book changed to, not whatever state it is in when the event is
    // delivered. Pass `reason` as a 4-char ASCII code (e.g. "MWC1" for
    // market-wide circuit breaker level 1, "T1" for volatility halt, "    "
    // for none).
    void publishTradingAction(TradingState state, const char reason4[4] = "    ") {
        if (!send_) return;
        dispatch(tradingAction(state, reason4, now()));
    }

    // The same, with the book's current state. Read on the CALLER thread (the
    // book is only safely readable there), so call it only where the book is:
    // a library user's control thread, never a listener behind the gateway.
    void publishTradingAction(const char reason4[4] = "    ") {
        publishTradingAction(book_.getTradingState(), reason4);
    }

    // Emit a 'Q' (Cross Trade) for an auction-uncross print.
    // Distinct from a continuous-matching trade — used when
    // reporting the aggregate volume and discovered price at the
    // open, close, or post-halt resumption.
    void publishCrossTrade(uint64_t shares, Price crossPrice,
                           uint64_t matchNumber, char crossType) {
        if (!send_) return;
        RawEvent e;
        e.kind         = RawEvent::Kind::CrossTrade;
        e.shares       = shares;
        e.price        = crossPrice;
        e.tradeOrMatch = matchNumber;
        e.c0           = crossType;
        e.ts           = now();
        dispatch(e);
    }

    uint64_t addsEmitted()              const { return addsEmitted_.load(std::memory_order_relaxed); }
    uint64_t executedEmitted()          const { return executedEmitted_.load(std::memory_order_relaxed); }
    uint64_t cancelsEmitted()           const { return cancelsEmitted_.load(std::memory_order_relaxed); }
    uint64_t deletesEmitted()           const { return deletesEmitted_.load(std::memory_order_relaxed); }
    uint64_t tradingActionsEmitted()    const { return tradingActionsEmitted_.load(std::memory_order_relaxed); }
    uint64_t directoriesEmitted()       const { return directoriesEmitted_.load(std::memory_order_relaxed); }
    uint64_t crossTradesEmitted()       const { return crossTradesEmitted_.load(std::memory_order_relaxed); }
    uint64_t messagesEmitted()          const { return messagesEmitted_.load(std::memory_order_relaxed); }
    uint64_t resyncsEmitted()           const { return resyncsEmitted_.load(std::memory_order_relaxed); }
    // NOTE: liveOrderCount() reflects worker-thread-owned state in async
    // mode; read it only after the ring has drained (tests quiesce first).
    size_t   liveOrderCount()           const { return liveOrders_.size(); }

    // ── EventListener overrides ─────────────────────────────────────────

    void onBookVisible(const BookVisibleUpdate& u) override {
        if (!send_) return;
        RawEvent e;
        switch (u.action) {
        case BookVisibleUpdate::Action::Rest:   e.kind = RawEvent::Kind::Add;    break;
        case BookVisibleUpdate::Action::Reduce: e.kind = RawEvent::Kind::Cancel; break;
        // Off the book but not cancelled. 'D' is the right wire form either
        // way — a subscriber cannot act on an order that is no longer there,
        // and the re-Rest that follows arrives as a fresh 'A'.
        case BookVisibleUpdate::Action::Remove: e.kind = RawEvent::Kind::Delete; break;
        }
        e.orderId = u.orderId;
        e.side    = u.side;
        e.shares  = u.quantity;
        e.price   = u.price;
        e.ts      = now();
        dispatch(e);
    }

    void onOrderUpdate(const OrderUpdate& u) override {
        if (!send_) return;
        switch (u.status) {
        case OrderStatus::Accepted:
            // Not a public event — see the header comment. The 'A' comes from
            // onBookVisible(Rest), which knows the displayed size.
            break;
        case OrderStatus::Cancelled:
        case OrderStatus::CancelledBySTP:
        case OrderStatus::Filled: {
            RawEvent e;
            e.kind     = RawEvent::Kind::Delete;
            e.orderId  = u.orderId;
            // A Filled delete is preceded/followed by an Executed that carries
            // the maker side; a Cancel has no trade. The serializer needs this
            // to know whether an 'E' is still pending for this order.
            e.fromFill = (u.status == OrderStatus::Filled);
            e.ts       = now();
            dispatch(e);
            break;
        }
        case OrderStatus::PartiallyFilled:
        case OrderStatus::Rejected:
        case OrderStatus::New:
        case OrderStatus::Triggered:   // a parked stop was never 'A'-announced
            // No wire event — see header comment.
            break;
        }
    }

    void onTrade(const Trade& t) override {
        if (!send_) return;
        // Each side of the trade gets its own 'E' iff we previously
        // 'A'-announced that order. Liveness is resolved at serialize
        // time (the worker owns the live-order map), so both sides are
        // always enqueued; the state machine drops the ones we never
        // advertised. Order preserved: buy side then sell side.
        RawEvent buy;
        buy.kind         = RawEvent::Kind::Executed;
        buy.orderId      = t.buyOrderId;
        buy.shares       = t.quantity;
        buy.price        = t.price;
        buy.tradeOrMatch = t.tradeId;
        buy.cross        = t.auctionCross;
        buy.ts           = now();
        dispatch(buy);

        RawEvent sell;
        sell.kind         = RawEvent::Kind::Executed;
        sell.orderId      = t.sellOrderId;
        sell.shares       = t.quantity;
        sell.price        = t.price;
        sell.tradeOrMatch = t.tradeId;
        sell.cross        = t.auctionCross;
        sell.ts           = buy.ts;
        dispatch(sell);
    }

    // MD-6: the cross is reported once, as a 'Q' with its price and volume;
    // its executions went out as non-printable 'C's, so a subscriber that
    // sums printable executions, 'P' and 'Q' counts the cross's volume once.
    // The match number is the cross's first execution's.
    void onUncross(const UncrossReport& r) override {
        char type = ITCH_CROSS_TYPE_INTRADAY;
        switch (r.fromState) {
        case TradingState::PreOpen:
        case TradingState::AuctionOpen:       type = ITCH_CROSS_TYPE_OPENING; break;
        case TradingState::AuctionClose:      type = ITCH_CROSS_TYPE_CLOSING; break;
        case TradingState::VolatilityAuction: type = ITCH_CROSS_TYPE_HALT;    break;
        default: break;
        }
        publishCrossTrade(r.volume, r.price, r.firstTradeId, type);
    }

    void onTradingState(const TradingStateUpdate& u) override {
        publishTradingAction(u.state);
    }

    // MD-9 resync from a delivered cut (see the header comment). Never reads
    // the book.
    void onBookSnapshot(const BookSnapshotEvent& s) override {
        if (!send_) return;
        if (async_.load(std::memory_order_acquire)) {
            resyncPending_.store(true, std::memory_order_release);
            return;
        }
        const uint64_t ts = now();
        emitResyncHead(ts);
        serializeAndSend(tradingAction(s.state, "    ", ts));
        for (const auto& o : s.orders) emitAdd(o.orderId, o.side, o.displayed, o.price, ts);
    }

    void onMarketData(const MarketDataUpdate&) override {
        // ITCH operates at the order level. Price-level aggregates
        // are redundant with the per-order A/E/X/D stream.
    }

private:
    struct LiveOrder {
        Side     side;
        Quantity shares;            // current leaves (decremented on fills)
        Price    price;
        // A fully-filled resting order's Delete (from notifyOrderUpdate(Filled))
        // must not tear the order down before its 'E' fires. The book delivers
        // the trade first (MatchingRules Rule 2.5; until GTDIFF-7 match() sent
        // the maker's Filled ahead of its batched trade). If a source ever
        // sends D-then-E anyway, the delete is stashed here (no emit, no erase)
        // and the pending Executed emits 'E' first, then flushes this 'D'.
        bool     pendingDelete{false};
        uint64_t pendingDeleteTs{0};  // original delete event timestamp
    };

    // POD event carried through the ring. One flat struct (no union) —
    // trivially copyable, ~56 bytes, which the MPSC queue copies by
    // value. Per-kind fields are documented inline.
    struct RawEvent {
        enum class Kind : uint8_t {
            Add, Executed, Cancel, Delete,
            SystemEvent, StockDirectory, TradingAction, CrossTrade
        };
        Kind     kind{Kind::Add};
        Side     side{Side::Buy};    // Add
        bool     fromFill{false};    // Delete: true iff driven by Filled (vs Cancel)
        bool     cross{false};       // Executed: an auction-cross fill (MD-6)
        char     c0{' '};            // SystemEvent code / StockDir marketCat /
                                     // TradingAction wireState / CrossTrade type
        char     c1{' '};            // StockDir financialStatus
        char     reason4[4]{' ', ' ', ' ', ' '};  // TradingAction reason /
                                                  // StockDir roundLotsOnly in [0]
        uint32_t u32{0};             // StockDir roundLotSize
        OrderId  orderId{0};         // Add / Executed / Cancel / Delete order ref
        Quantity shares{0};          // Add displayed qty / Executed trade qty /
                                     // Cancel shares removed / CrossTrade shares
        Price    price{0};           // Add price / Executed trade price /
                                     // CrossTrade cross price
        uint64_t tradeOrMatch{0};    // Executed tradeId / CrossTrade matchNumber
        uint64_t ts{0};              // timestamp captured at event time
    };

    // Route an event: non-blocking ring push when decoupled, else inline.
    // ponytail: two RMWs per event on the gate, async mode only; no binary
    // runs async publishing today. Fold the gate into the ring if it matters.
    void dispatch(const RawEvent& e) {
        if (async_.load(std::memory_order_acquire)) {
            // async_ is read again inside the gate: a producer that saw it on
            // can reach the gate after a whole teardown has freed the ring.
            if (!(ringGate_.fetch_add(1, std::memory_order_acquire) & kRingClosed) &&
                async_.load(std::memory_order_acquire)) {
                if (!ring_->push(e)) {
                    droppedEvents_.fetch_add(1, std::memory_order_relaxed);
                    resyncPending_.store(true, std::memory_order_release);
                }
                ringGate_.fetch_sub(1, std::memory_order_release);
                return;
            }
            // Teardown in progress (or done): wait for its drain, then publish inline.
            ringGate_.fetch_sub(1, std::memory_order_release);
            while (ringGate_.load(std::memory_order_acquire) & kRingClosed) {
                std::this_thread::yield();
            }
        }
        serializeAndSend(e);
    }

    // Worker loop (async mode): single consumer of the MPSC ring.
    void publisherLoop() {
        RawEvent e;
        while (running_.load(std::memory_order_acquire)) {
            if (resyncPending_.load(std::memory_order_acquire)) {
                resync();
            } else if (ring_->pop(e)) {
                serializeAndSend(e);
            } else {
                std::this_thread::sleep_for(kIdleSleep);
            }
        }
    }

    // MD-9, see the header comment. Worker thread (or stop, after the join).
    // Encoded under the book lock, sent after it: a slow sink must not stall
    // matching (and a blocked one deadlocked it).
    void resync() {
        std::vector<std::string> frames;
        capture_ = &frames;
        book_.withBookLock([&] { resyncLocked(); });
        capture_ = nullptr;
        for (const std::string& f : frames) send_(f);
    }

    // The resync itself. Caller holds the book lock and has set capture_.
    void resyncLocked() {
        // Cleared before the drain: a drop after this point marks again.
        resyncPending_.store(false, std::memory_order_relaxed);
        // Only what is queued now. Book events cannot arrive (their producers
        // hold the book lock); a control thread can, and draining until empty
        // let it keep the worker here forever while stop waited to join it.
        RawEvent e;
        for (size_t n = ring_->approxSize(); n > 0 && ring_->pop(e); --n) serializeAndSend(e);
        const uint64_t ts = now();
        emitResyncHead(ts);
        book_.forEachDisplayedOrder([&](const Order& o) {
            emitAdd(o.id, o.side, displayQuantity(o), o.price, ts);
        });
    }

    // The start of every resync: the 'S' marker, then a 'D' for every order
    // the feed announced.
    void emitResyncHead(uint64_t ts) {
        uint8_t buf[ITCH_SIZE_SYSTEM_EVENT];
        emit(buf, encodeSystemEvent(buf, locateOf(), nextTracking(), ts, ITCH_SE_RESYNC));
        messagesEmitted_.fetch_add(1, std::memory_order_relaxed);
        resyncsEmitted_.fetch_add(1, std::memory_order_relaxed);
        for (const auto& live : liveOrders_) emitOrderDelete(live.first, ts);
        liveOrders_.clear();
    }

    static RawEvent tradingAction(TradingState state, const char reason4[4], uint64_t ts) {
        RawEvent e;
        e.kind = RawEvent::Kind::TradingAction;
        e.c0   = tradingStateToItch(state);
        for (int i = 0; i < 4; ++i) e.reason4[i] = reason4[i];
        e.ts   = ts;
        return e;
    }

    // The only place the live-order map / tracking counter / sink are
    // touched. Runs on the caller thread in sync mode, on the worker
    // thread in async mode — never both concurrently.
    void serializeAndSend(const RawEvent& e) {
        switch (e.kind) {
        case RawEvent::Kind::Add: {
            // An id we have already announced means an iceberg slice refresh.
            // The replenished slice joins the back of the queue, which on the
            // wire is a delete of the exhausted slice then a fresh add — the
            // standard encoding for an order that lost its time priority.
            if (liveOrders_.count(e.orderId)) emitOrderDelete(e.orderId, e.ts);
            emitAdd(e.orderId, e.side, e.shares, e.price, e.ts);
            break;
        }
        case RawEvent::Kind::Executed: {
            auto it = liveOrders_.find(e.orderId);
            if (it == liveOrders_.end()) break;
            Quantity prev   = it->second.shares;
            Quantity filled = (e.shares > prev) ? prev : e.shares;
            it->second.shares = prev - filled;
            // 'E' tells subscribers the order traded at the price it was
            // announced with. A cross fill says its price ('C') and is
            // non-printable: the cross's one 'Q' carries the volume (MD-6).
            uint8_t buf[ITCH_SIZE_ORDER_EXECUTED_PX];
            size_t n = (e.price == it->second.price && !e.cross)
                ? encodeOrderExecuted(buf, locateOf(), nextTracking(), e.ts,
                                      static_cast<uint64_t>(e.orderId),
                                      filled, e.tradeOrMatch)
                : encodeOrderExecutedWithPrice(buf, locateOf(), nextTracking(), e.ts,
                                               static_cast<uint64_t>(e.orderId),
                                               filled, e.tradeOrMatch,
                                               /*printable=*/!e.cross, e.price);
            emit(buf, n);
            executedEmitted_.fetch_add(1, std::memory_order_relaxed);
            messagesEmitted_.fetch_add(1, std::memory_order_relaxed);
            // If a Filled delete for this order was stashed ahead of this 'E'
            // (batched-dispatch reorder), the order is now fully executed —
            // flush the deferred 'D' so the wire reads E→D, then erase.
            if (it->second.pendingDelete && it->second.shares == 0) {
                emitOrderDelete(e.orderId, it->second.pendingDeleteTs);
                liveOrders_.erase(it);
            }
            break;
        }
        case RawEvent::Kind::Cancel: {
            // Displayed size shrank with no trade behind it. Untracked ids are
            // dropped for the same reason as Executed — we never announced it.
            auto it = liveOrders_.find(e.orderId);
            if (it == liveOrders_.end()) break;
            Quantity removed = (e.shares > it->second.shares) ? it->second.shares
                                                              : e.shares;
            if (removed == 0) break;
            it->second.shares -= removed;
            uint8_t buf[ITCH_SIZE_ORDER_CANCEL];
            size_t n = encodeOrderCancel(buf, locateOf(), nextTracking(), e.ts,
                                         static_cast<uint64_t>(e.orderId), removed);
            emit(buf, n);
            cancelsEmitted_.fetch_add(1, std::memory_order_relaxed);
            messagesEmitted_.fetch_add(1, std::memory_order_relaxed);
            break;
        }
        case RawEvent::Kind::Delete: {
            auto it = liveOrders_.find(e.orderId);
            if (it == liveOrders_.end()) break;
            // A Filled delete whose Executed hasn't arrived yet (leaves still
            // > 0) must wait: emitting 'D' now would drop the maker's 'E'
            // (the state machine only emits 'E' for tracked orders). Stash it;
            // the pending Executed above will flush it. Cancels and already-
            // executed fills (leaves == 0) delete immediately.
            if (e.fromFill && it->second.shares > 0) {
                it->second.pendingDelete   = true;
                it->second.pendingDeleteTs = e.ts;
                break;
            }
            emitOrderDelete(e.orderId, e.ts);
            liveOrders_.erase(it);
            break;
        }
        case RawEvent::Kind::SystemEvent: {
            uint8_t buf[ITCH_SIZE_SYSTEM_EVENT];
            size_t n = encodeSystemEvent(buf, locateOf(), nextTracking(),
                                         e.ts, e.c0);
            emit(buf, n);
            messagesEmitted_.fetch_add(1, std::memory_order_relaxed);
            break;
        }
        case RawEvent::Kind::StockDirectory: {
            uint8_t buf[ITCH_SIZE_STOCK_DIRECTORY];
            size_t n = encodeStockDirectory(buf, locateOf(), nextTracking(),
                                            e.ts, book_.getSymbolId(),
                                            e.c0, e.c1, e.u32, e.reason4[0], 'C');
            emit(buf, n);
            directoriesEmitted_.fetch_add(1, std::memory_order_relaxed);
            messagesEmitted_.fetch_add(1, std::memory_order_relaxed);
            break;
        }
        case RawEvent::Kind::TradingAction: {
            uint8_t buf[ITCH_SIZE_TRADING_ACTION];
            size_t n = encodeTradingAction(buf, locateOf(), nextTracking(),
                                           e.ts, book_.getSymbolId(),
                                           e.c0, e.reason4);
            emit(buf, n);
            tradingActionsEmitted_.fetch_add(1, std::memory_order_relaxed);
            messagesEmitted_.fetch_add(1, std::memory_order_relaxed);
            break;
        }
        case RawEvent::Kind::CrossTrade: {
            uint8_t buf[ITCH_SIZE_CROSS_TRADE];
            size_t n = encodeCrossTrade(buf, locateOf(), nextTracking(),
                                        e.ts, e.shares, book_.getSymbolId(),
                                        e.price, e.tradeOrMatch, e.c0);
            emit(buf, n);
            crossTradesEmitted_.fetch_add(1, std::memory_order_relaxed);
            messagesEmitted_.fetch_add(1, std::memory_order_relaxed);
            break;
        }
        }
        eventsProcessed_.fetch_add(1, std::memory_order_relaxed);
    }

    void emit(const uint8_t* buf, size_t n) {
        const std::string_view frame(reinterpret_cast<const char*>(buf), n);
        if (capture_) capture_->emplace_back(frame);
        else          send_(frame);
    }

    // Track, encode and send an Add Order.
    void emitAdd(OrderId orderId, Side side, Quantity shares, Price price, uint64_t ts) {
        liveOrders_[orderId] = LiveOrder{side, shares, price};
        uint8_t buf[ITCH_SIZE_ADD_ORDER];
        emit(buf, encodeAddOrder(buf, locateOf(), nextTracking(), ts,
                                 static_cast<uint64_t>(orderId), side, shares,
                                 book_.getSymbolId(), price));
        addsEmitted_.fetch_add(1, std::memory_order_relaxed);
        messagesEmitted_.fetch_add(1, std::memory_order_relaxed);
    }

    // Encode + send an Order Delete and bump counters. Does NOT touch
    // liveOrders_ — the caller owns the erase (it may hold an iterator).
    void emitOrderDelete(OrderId orderId, uint64_t ts) {
        uint8_t buf[ITCH_SIZE_ORDER_DELETE];
        size_t n = encodeOrderDelete(buf, locateOf(), nextTracking(), ts,
                                     static_cast<uint64_t>(orderId));
        emit(buf, n);
        deletesEmitted_.fetch_add(1, std::memory_order_relaxed);
        messagesEmitted_.fetch_add(1, std::memory_order_relaxed);
    }

    // Symbol id + 1: ITCH reserves stock locate 0 for system-wide messages.
    // ponytail: wraps for symbol ids >= 65535; ItchVenueFeed refuses those
    // books, a standalone publisher does not check.
    uint16_t locateOf() const {
        return static_cast<uint16_t>(book_.getSymbolId() + 1);
    }

    uint16_t nextTracking() {
        // Per-publisher monotonic, wraps at 65536. Touched only by the
        // active serialize thread (caller in sync, worker in async), so
        // it needs no synchronization.
        return trackingCounter_++;
    }

    uint64_t now() const {
        return clock_ ? clock_() : itchTimeOfDayNs();
    }

    static constexpr std::chrono::microseconds kIdleSleep{50};

    OrderBook&                                   book_;
    SendBytes                                    send_;
    ClockFn                                      clock_;
    std::unordered_map<OrderId, LiveOrder>       liveOrders_;
    std::vector<std::string>*                    capture_{nullptr};  // set during resync()
    uint16_t                                     trackingCounter_{0};

    // Async decoupling state.
    std::unique_ptr<MpscQueue<RawEvent>>         ring_;
    std::thread                                  worker_;
    std::atomic<bool>                            async_{false};
    std::atomic<bool>                            running_{false};
    // LF-5 admission gate: producers inside a ring push, plus kRingClosed
    // while stopAsyncPublishing() tears the ring down.
    std::atomic<uint64_t>                        ringGate_{0};
    static constexpr uint64_t                    kRingClosed = uint64_t{1} << 63;
    std::atomic<uint64_t>                        droppedEvents_{0};
    std::atomic<bool>                            resyncPending_{false};  // MD-9
    std::atomic<uint64_t>                        eventsProcessed_{0};

    // Counters are atomic so external observers (tests / metrics) can
    // read them while the worker thread writes.
    std::atomic<uint64_t>                        addsEmitted_{0};
    std::atomic<uint64_t>                        executedEmitted_{0};
    std::atomic<uint64_t>                        cancelsEmitted_{0};
    std::atomic<uint64_t>                        deletesEmitted_{0};
    std::atomic<uint64_t>                        tradingActionsEmitted_{0};
    std::atomic<uint64_t>                        directoriesEmitted_{0};
    std::atomic<uint64_t>                        crossTradesEmitted_{0};
    std::atomic<uint64_t>                        messagesEmitted_{0};
    std::atomic<uint64_t>                        resyncsEmitted_{0};
};

}  // namespace OrderMatcher
