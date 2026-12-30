#pragma once

#include "Order.h"
#include "IntrusiveList.h"
#include "MemoryPool.h"
#include "FlatPriceMap.h"
#include "FlatHashMap.h"
#include "EventListener.h"
#include "RingBuffer.h"
#include "SelfTradeProtection.h"
#include "BatchRiskValidator.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <functional>
#include <mutex>
#include <new>
#include <optional>
#include <type_traits>
#include <variant>
#include <vector>
#include <cstdint>
#include <limits>

// addOrder's step helpers (declared far below) are an extraction for
// readability only — addOrder was a single ~510-line function and is the
// engine's hot path, so the steps on its always-executed route have to end up
// as the same straight-line code they came out of. Clang's inliner costs
// several of them at 180–1630 against a 45–250 threshold and declines
// (visible with -Rpass-missed=inline), which measured as a reproducible ~2%
// throughput loss on HonestBenchmark Path A. So those steps say so explicitly.
// The steps that are genuinely cold — rejectOrder, parkOnCloseOrder,
// restPeggedOrder — deliberately do NOT carry this: leaving them out of line
// keeps the hot path's instruction footprint small.
#if defined(__GNUC__) || defined(__clang__)
#define OB_ALWAYS_INLINE [[gnu::always_inline]] inline
#else
#define OB_ALWAYS_INLINE inline
#endif

namespace OrderMatcher {

class Gauge;  // Metrics.h — pointer only; avoids pulling Metrics into this header

struct Trade {
    uint64_t tradeId;
    OrderId buyOrderId;
    OrderId sellOrderId;
    ParticipantId buyerId;
    ParticipantId sellerId;
    Price price;
    Quantity quantity;
    uint64_t timestamp;
    uint64_t sequenceNumber;
    SymbolId symbolId = 0;
    // Side of the aggressing (taker) order; the resting order is the maker.
    // Set for continuous-match trades; auction-cross trades keep the default
    // (a call auction has no single aggressor — fees treat the buyer as taker).
    Side aggressorSide = Side::Buy;
    // One execution of an auction uncross. The cross as a whole is reported
    // once, by EventListener::onUncross (MD-6).
    bool auctionCross = false;
};

// One uncross that printed, reported after its executions so a market-data
// feed can publish the cross once (ITCH 'Q') instead of counting every
// execution's volume on both sides (MD-6).
struct UncrossReport {
    SymbolId     symbolId = 0;
    Price        price = 0;          // the clearing price
    Quantity     volume = 0;         // shares executed in the cross
    uint64_t     firstTradeId = 0;   // tradeId of the cross's first execution
    TradingState fromState = TradingState::Continuous;  // the auction it ended
};

// A single continuous-match fill, buffered on the stack inside OrderBook::match
// so the per-fill onTrade dispatch and trade-fill audit logging can be flushed
// in ONE batch after the matching loop instead of firing interleaved with book
// mutation on every fill. Wraps the fully-formed Trade — every downstream sink
// (listeners + structured audit log) is derived from it, so no other per-fill
// state needs buffering.
//
// Raw storage, not a Trade member (PERF-1): match() declares kMaxFillsPerOrder
// of these on the stack per call, and Trade's default member initialisers made
// that declaration write every slot — ~20 KB of stores per match(), most of an
// x86 L1d, before the first fill. A slot holds a Trade only once set() runs.
struct FillEvent {
    alignas(Trade) unsigned char storage[sizeof(Trade)];
    void set(const Trade& t) { ::new (static_cast<void*>(storage)) Trade(t); }
    const Trade& trade() const {
        return *std::launder(reinterpret_cast<const Trade*>(storage));
    }
};
static_assert(std::is_trivially_default_constructible_v<FillEvent>,
              "match()'s fill buffer must not be initialised on every call");
static_assert(std::is_trivially_destructible_v<Trade>,
              "FillEvent never runs ~Trade()");

// Market Data: single price level
struct PriceLevel {
    Price price;
    Quantity totalQuantity;
    uint32_t orderCount;
};

// Market Data: L2 Depth Snapshot
struct MarketDataSnapshot {
    SymbolId symbolId;
    // Fixed-size arrays instead of vectors — no allocation
    static constexpr size_t MAX_DEPTH = 20;
    PriceLevel bids[MAX_DEPTH];
    PriceLevel asks[MAX_DEPTH];
    size_t bidCount = 0;
    size_t askCount = 0;
    // Every price level on each side, hidden-only levels included — taken
    // under the same lock as the depth, for readers off the owning thread.
    size_t bidLevels = 0;
    size_t askLevels = 0;
    Price lastTradePrice;
    Quantity lastTradeQty;
    uint64_t timestamp;
};

// Market Data: incremental update
struct MarketDataUpdate {
    enum class Action : uint8_t { Add, Modify, Delete };
    Action action;
    Side side;
    PriceLevel level;
    uint64_t timestamp;
    uint64_t sequenceNumber;
};

// Market Data: order-level view of the DISPLAYED book (L3 / MBO).
//
// The public counterpart to OrderUpdate. OrderUpdate is the private
// owner-facing channel — it fires for hidden orders and carries true size,
// because the submitting participant is entitled to both. BookVisibleUpdate
// is what the rest of the market is allowed to see: hidden orders never
// produce one, and an iceberg reports only its current display slice.
//
// Most removals are NOT represented here: they arrive as
// OrderUpdate{Cancelled|Filled}, and a subscriber that only ever learned
// about publicly-displayed orders will not recognise the id of a hidden one —
// so those deletes filter themselves. Remove exists for the one case with no
// such notification: an order lifted off the book mid-operation, which is
// still very much alive and must not be reported as cancelled to its owner.
struct BookVisibleUpdate {
    enum class Action : uint8_t {
        // The order is now displayed at this price with this size, at the
        // BACK of the queue. Covers both a first rest and an iceberg slice
        // refresh; a subscriber that already knows the id should treat it as
        // delete-then-add, which is how the refreshed slice's loss of time
        // priority is conveyed on the wire.
        Rest,
        // Displayed size shrank with no trade behind it (a modify-down).
        // `quantity` is the amount REMOVED, not the new resting size —
        // matching ITCH 'X' Order Cancel semantics.
        Reduce,
        // The order has left the displayed book but is NOT cancelled — it is
        // being repriced and will re-Rest. Emitted so the order stops being
        // tracked before it matches: a replaced order crossing the spread is
        // an aggressor, and reporting its fills against the stale pre-replace
        // entry would publish the trade twice, the second time at the wrong
        // size. `quantity` is unused.
        Remove,
    };
    Action   action;
    OrderId  orderId;
    Side     side;
    Price    price;
    Quantity quantity;
    uint64_t timestamp;
    uint64_t sequenceNumber;
};

// The book's trading state changed: a session transition, a breaker trip, a
// reopen, a halt. Public, like BookVisibleUpdate: an order-level feed reports
// it as ITCH 'H'. Fired once per actual change, under the book lock, after the
// change; not in replay.
struct TradingStateUpdate {
    SymbolId     symbolId = 0;
    TradingState fromState = TradingState::Continuous;
    TradingState state = TradingState::Continuous;
    uint64_t     timestamp = 0;
};

// The displayed book of one symbol at a cut P of that book's event stream:
// every event of the book delivered before this one happened before P, every
// event delivered after it happened after P. What a feed that lost events
// rebuilds from, and what a feed starting on a non-empty book starts from.
// `orders` holds what BookVisibleUpdate would have shown: displayed orders
// only (hidden ones never, an iceberg at its current slice), bids then asks,
// each side best price first and in time priority within a level — the order
// OrderBook::forEachDisplayedOrder walks.
struct BookSnapshotEvent {
    struct Entry {
        OrderId  orderId = 0;
        Side     side = Side::Buy;
        Price    price = 0;
        Quantity displayed = 0;
    };
    SymbolId           symbolId = 0;
    TradingState       state = TradingState::Continuous;
    uint64_t           timestamp = 0;
    std::vector<Entry> orders;
    // Where the book's session stands: `state`, or for a halted book the state
    // it was halted from. None before the book's first session begins.
    std::optional<TradingState> session{};
};

// Auction indicative / imbalance snapshot (NASDAQ NOII analogue).
// Computed non-destructively over the resting book plus any parked
// auction market orders, so it can be published continuously during
// PreOpen / AuctionClose / VolatilityAuction without executing trades.
struct AuctionResult {
    bool     hasCross = false;           // a positive volume would cross
    Price    indicativePrice = 0;        // clearing price (0 if !hasCross)
    Quantity pairedVolume = 0;           // matched qty at the clearing price
    Quantity imbalanceQty = 0;           // unmatched qty (at the cross, else book-wide)
    Side     imbalanceSide = Side::Buy;  // surplus side (meaningful iff imbalanceQty > 0)
};

// Order status notification
struct OrderUpdate {
    OrderId orderId;
    OrderStatus status;
    Quantity filledQty;
    Quantity remainingQty;
    Price lastFillPrice;
    RejectReason rejectReason = RejectReason::None;
    uint64_t timestamp;
    uint64_t sequenceNumber;
};

// Pre-trade risk limits per participant
struct RiskLimits {
    Quantity maxOrderSize = 0;       // 0 = no limit
    Price maxOrderNotional = 0;      // 0 = no limit
    Quantity maxPositionSize = 0;    // 0 = no limit
};

// Result type for addOrder: holds the OrderId on success, or a RejectReason on failure
using AddOrderResult = std::variant<OrderId, RejectReason>;

struct ParticipantStats {
    uint64_t ordersSubmitted = 0;
    uint64_t tradesExecuted = 0;
    uint64_t rejectedOrders = 0;
    int64_t netPosition = 0;

    double getOTR() const {
        return static_cast<double>(ordersSubmitted) / std::max(static_cast<uint64_t>(1), tradesExecuted);
    }
};

// Pre-allocated fixed-size array for tracking special order types
// (stop, trailing stop, pegged). Avoids std::vector heap allocation.
template <typename T, size_t MaxSize = 65536>
class FixedVector {
public:
    FixedVector() : size_(0) {}

    // [[nodiscard]]: a full vector refuses the element. Every auction call site
    // once ignored that, and order 16385 was acked into no list at all (AUCT-6).
    [[nodiscard]] bool push_back(const T& val) {
        if (size_ >= MaxSize) [[unlikely]] return false;
        data_[size_++] = val;
        return true;
    }

    void erase_swap(size_t idx) {
        if (idx < size_) {
            data_[idx] = data_[size_ - 1];
            size_--;
        }
    }

    // Erase by value (swap with last)
    bool erase_value(const T& val) {
        for (size_t i = 0; i < size_; i++) {
            if (data_[i] == val) {
                erase_swap(i);
                return true;
            }
        }
        return false;
    }

    // Erase, keeping the rest in order. For lists whose order is a priority:
    // the parked market and on-close orders cross in arrival order (MIDS-4),
    // stops and trailing stops elected by one print execute in it, and pegs
    // reprice (so requeue) in it (Rule 5.7). A swap moved the last arrival
    // into the leaver's slot. ponytail: O(n) shift per removal, n <= MaxSize.
    void erase_ordered(size_t idx) {
        if (idx < size_) {
            std::move(data_ + idx + 1, data_ + size_, data_ + idx);
            size_--;
        }
    }
    bool erase_value_ordered(const T& val) {
        for (size_t i = 0; i < size_; i++) {
            if (data_[i] == val) {
                erase_ordered(i);
                return true;
            }
        }
        return false;
    }

    T& operator[](size_t i) { return data_[i]; }
    const T& operator[](size_t i) const { return data_[i]; }
    size_t size() const { return size_; }
    bool empty() const { return size_ == 0; }
    bool full() const { return size_ >= MaxSize; }
    T* begin() { return data_; }
    T* end() { return data_ + size_; }
    const T* begin() const { return data_; }
    const T* end() const { return data_ + size_; }
    void clear() { size_ = 0; }

private:
    T data_[MaxSize];
    size_t size_;
};

// The write-ahead hook of every OrderBook operation the engine journals: a new
// order, an amend, a cancel, a session transition, an uncross (see modifyOrder
// and recordFirst). A non-owning callable reference (no allocation, the add
// and the cancel are hot): the callable it names must outlive the call it is
// passed to.
struct RecordFn {
    bool (*fn)(void*) = nullptr;
    void* ctx = nullptr;
    template <typename F>
    static RecordFn of(F& f) {
        return {[](void* c) { return (*static_cast<F*>(c))(); }, &f};
    }
    explicit operator bool() const { return fn != nullptr; }
    bool operator()() const { return fn(ctx); }
};

class OrderBook {
public:
    // orderPoolCapacity: number of Order slots to pre-allocate. 0 = engine
    // default, which is the `order_pool_capacity` config key (env
    // OB_ORDER_POOL_CAPACITY), 10,000 slots if unset. A caller-supplied value
    // always wins over config — pool-pressure tests pass a tiny pool to reach
    // the degradation thresholds in a handful of orders.
    //
    // This number decides how many symbols fit on a box: every slot is
    // constructed at startup, so it is resident whether or not an order ever
    // arrives. See "Per-book memory footprint" below.
    explicit OrderBook(SymbolId symbolId = 0, MatchAlgorithm algo = MatchAlgorithm::PriceTime,
                       size_t orderPoolCapacity = 0);

    // Core Actions
    AddOrderResult addOrder(OrderId orderId, ParticipantId participantId, Side side, Price price, Quantity qty, OrderType type,
                  Price stopPrice = 0, Quantity displayQty = 0,
                  TimeInForce tif = TimeInForce::GTC, uint64_t expiryTime = 0,
                  Price stopLimitPrice = 0,
                  PegType pegType = PegType::None, Price pegOffset = 0,
                  Price trailAmount = 0, Quantity minQty = 0, bool hidden = false,
                  bool riskChecksBypassed = false, RecordFn record = {});
    // `requester` is the participant asking. An order it does not own is left
    // alone — see ownedBy() below for why this lives here rather than in the
    // caller. kAnyParticipant means "no check": internal sweeps act for the
    // venue, not for a participant.
    void cancelOrder(OrderId orderId, ParticipantId requester = kAnyParticipant);
    // Write-ahead for an amend: called under bookLock_ once every refusal
    // check has passed and before anything changes. It journals the request;
    // false (the journal refused or is halted) refuses it with JournalHalted
    // and leaves the order exactly as it was, as a restart will find it.
    using RecordFn = OrderMatcher::RecordFn;
    bool modifyOrder(OrderId orderId, Quantity newQty,
                     ParticipantId requester = kAnyParticipant);
    // Same, but reports why it failed. A modify can fail because the order is
    // gone OR because newQty is not a reduction (this engine only shrinks in
    // place); callers that surface a reject reason to a client must be able to
    // tell those apart instead of answering "order not found" to a live order.
    // Unlike cancelReplace, newQty here is the new LEAVES; the order's total
    // drops by the same amount, so nothing executed is misreported.
    bool modifyOrder(OrderId orderId, Quantity newQty, RejectReason& reason,
                     ParticipantId requester = kAnyParticipant,
                     RecordFn record = {});

private:
    // addOrder and cancelReplace with bookLock_ held; the public ones give a
    // refusal's arrival sequence back.
    AddOrderResult addOrderLocked(OrderId orderId, ParticipantId participantId, Side side,
                                  Price price, Quantity qty, OrderType type, Price stopPrice,
                                  Quantity displayQty, TimeInForce tif, uint64_t expiryTime,
                                  Price stopLimitPrice, PegType pegType, Price pegOffset,
                                  Price trailAmount, Quantity minQty, bool hidden,
                                  bool riskChecksBypassed, RecordFn record);
    bool cancelReplaceLocked(OrderId orderId, Price newPrice, Quantity newQty,
                             RejectReason& reason, ParticipantId requester,
                             RecordFn record);

    // Roadmap 1.9 I2: tell the engine's reservation ledger that `qty` of this
    // order's working quantity is gone without trading. A fill goes back through
    // onTrade instead, so what is reserved stays the sum of the live orders'
    // remaining quantity. Replay rebuilds the ledger afterwards.
    void releaseWorking(const Order& order, Quantity qty) {
        if (qty != 0 && !replayMode_)
            engineListener_->onWorkingReleased(order.participantId, order.side, qty);
    }
    // GW-2: a replace or modify is an admission decision for the engine's
    // controls too, not only the book's. See EventListener::onAmend.
    RejectReason admitAmend(const Order& order, Price newPrice, Quantity newTotal,
                            Quantity newLeaves) {
        return replayMode_ ? RejectReason::None
                           : engineListener_->onAmend(order, newPrice, newTotal, newLeaves);
    }

    // Drop `order` from every special-order tracking list that can hold a raw
    // pointer to it. MUST run before the order is returned to the pool: those
    // lists outlive the order, and a stale entry is a dangling pointer that a
    // later sweep will dereference and free again. Type-gated, so the common
    // Limit case costs a couple of predictable branches and no list scan.
    void untrackOrder(Order* order);
    // The types an order off the book can only be parked as, each in its list.
    static bool parkedInAList(OrderType t) {
        return t == OrderType::Stop || t == OrderType::StopLimit || t == OrderType::MIT ||
               t == OrderType::TrailingStop || t == OrderType::Market ||
               t == OrderType::MOC || t == OrderType::LOC;
    }

public:
    // Debug-only structural invariant check over the whole book.
    //
    // The price-level linked lists and orderLookup_ are two views of the same
    // set of live orders, maintained by hand at ~25 sites. When they drift the
    // engine does not fail loudly — it reports depth that does not match its
    // own contents, or frees a node twice. Both happened, and both were found
    // only because a randomised soak happened to walk the right path.
    //
    // It also refuses quantity states no correct book can be in: a resting
    // order with remainingQty == 0 or visibleQty > remainingQty, and any live
    // order whose cumQty + remainingQty != initialQty. (A crossed touch in
    // Continuous is not checked yet; see the TODO naming 1.6-F3.)
    //
    // Returns true if consistent; otherwise false with a description in `err`.
    // Cost is O(orders), so this is a test/debug tool, not a hot-path check.
    bool validateIntegrity(std::string* err = nullptr) const;


    // An iceberg must show at least ceil(total / kMaxIcebergSlices): admission
    // and a growing replace refuse a smaller display with InvalidDisplayQty.
    // Without a floor, one aggressor against a 1,000,000 iceberg showing 1 was
    // a million trades and refreshes under the book lock (MATCH-19).
    // ponytail: one venue-wide ratio; per-symbol display minimums if a venue
    // rule needs them.
    static constexpr Quantity kMaxIcebergSlices = 100;

    // Cancel/Replace. newQty is the order's new TOTAL (FIX OrderQty), shares
    // already executed included — not its new leaves. With cumQty executed:
    //   newQty <= cumQty  -> refused, InvalidQuantity, order untouched;
    //   otherwise         -> initialQty = newQty, remainingQty = newQty - cumQty.
    // A price change, or leaves that stay the same or grow, loses time
    // priority; leaves that shrink at the same price keep it. Journal replay
    // passes the recorded newQty back through this same contract.
    // See docs/MatchingRules.md rule 9.2.
    bool cancelReplace(OrderId orderId, Price newPrice, Quantity newQty,
                       ParticipantId requester = kAnyParticipant);
    // Same, but reports why. A replace can fail because the order is gone,
    // because it is a parked type, because the new price/qty are invalid, or
    // because the requester does not own it — and a client told "order not
    // found" about a live order it simply may not touch has been told the
    // wrong thing. Mirrors modifyOrder's reason-reporting overload above.
    bool cancelReplace(OrderId orderId, Price newPrice, Quantity newQty,
                       RejectReason& reason,
                       ParticipantId requester = kAnyParticipant,
                       RecordFn record = {});

    // Kill switch: cancel all orders for a participant
    uint64_t cancelAllForParticipant(ParticipantId participantId);

    // Auction. `record`, as for a transition; false: refused, nothing crossed.
    bool uncross(RecordFn record = {});

    // Non-destructive auction indicative + imbalance over the current
    // book (NASDAQ NOII analogue). Shares the price-discovery core with
    // uncross() so the published indicative cannot diverge from the price
    // the cross will actually use. Takes the book's shared lock.
    AuctionResult computeAuctionState() const;

    // Reopen a volatility auction: run the reopening cross at the
    // discovered clearing price and return the book to continuous
    // trading, re-anchoring the volatility reference to the reopening
    // print. No-op returning false unless the book is currently in
    // TradingState::VolatilityAuction. A manual Halt is unaffected.
    bool resumeVolatilityAuction();

    // Volatility-auction dwell (roadmap 1.8-H3). A book in VolatilityAuction
    // — tripped by the breaker or entered explicitly — is due to reopen once
    // it has been there for the dwell, measured on the CALLER's clock: the
    // first call after the book entered the state starts it. The engine's
    // periodic expiry hook calls this on the owning thread and reopens a due
    // book through a journaled state change. `record` is
    // called before the clock starts, so a restart keeps it; refused, it does
    // not start. Default 5 minutes, or `volatility_auction_dwell_ms`.
    bool volatilityAuctionDue(uint64_t now, RecordFn record = {});
    void setVolatilityAuctionDwellNs(uint64_t ns) { volatilityDwellNs_ = ns; }
    uint64_t getVolatilityAuctionDwellNs() const { return volatilityDwellNs_; }

    // Time-based expiry: call periodically to expire GTD/DAY orders
    // Cancel any DAY/GTD orders whose expiryTime has elapsed. The
    // optional onExpire callback is invoked once per order BEFORE the
    // cancel runs, with the order's id as the only argument. The engine
    // uses this to journal each expiration as a normal CancelOrder
    // entry, so replay reproduces expirations deterministically without
    // needing a virtual clock. It is write-ahead: onExpire returning false
    // (its record refused) leaves that order and stops the sweep, so every
    // order still resting is one the journal still has.
    using ExpireFn = std::function<bool(OrderId)>;
    void expireOrders(uint64_t currentTime, const ExpireFn& onExpire = {});

    // Lazy expiry (THR-10). A GTD/DAY maker past its expiryTime never trades,
    // whether or not the sweep above has reached it: the match that meets it
    // cancels it, calling onExpire first so the engine journals the cancel ahead
    // of the order that met it, as it does for the sweep. Replay never reads the
    // clock; it applies that cancel. With a record (recordFirst) the operation
    // instead cancels every order due before its own record, through the same
    // onExpire, which may refuse (false: not recorded, the operation is
    // refused). `clock` is in expiryTime's unit, the wall clock when unset.
    // Set before traffic.
    using ExpiryClock = std::function<uint64_t()>;
    void setExpiryHooks(ExpiryClock clock, ExpireFn onExpire) {
        expiryClock_ = std::move(clock);
        onLazyExpire_ = std::move(onExpire);
    }

    // Market Data
    MarketDataSnapshot getSnapshot(size_t depth = 10) const;

    // Risk Management
    void setRiskLimits(ParticipantId participantId, const RiskLimits& limits);

    // ─── LMM/DMM Market-Maker Role ───────────────────────────────────
    void setParticipantRole(ParticipantId p, ParticipantRole role) {
        participantRoles_.insert(p, role);
    }
    ParticipantRole getParticipantRole(ParticipantId p) const {
        const auto* r = participantRoles_.find(p);
        return r ? *r : ParticipantRole::Regular;
    }

    // ─── Self-Trade Prevention (Phase 4, Week 13) ────────────────────
    void setSTPMode(ParticipantId participant, STPMode mode) {
        stpModes_.insert(participant, mode);
    }
    STPMode getSTPMode(ParticipantId participant) const {
        auto* m = stpModes_.find(participant);
        return m ? *m : STPMode::DefaultCancelIncoming;
    }

    // Analytics
    double getVWAP() const { return vwap_; }
    uint64_t getTradeCount() const { return priceUpdates_; }

    // Trade history ring buffer access.
    //
    // CONCURRENCY (SPSC contract): tradeHistory_ is written (push) only by the
    // single worker thread that owns this book, under bookLock_. This accessor
    // returns a CONST reference precisely so a reader on another thread cannot
    // call push()/pop() (both non-const) and break the single-producer/single-
    // consumer invariant. The const observers that remain reachable — size(),
    // empty(), capacity() — touch only the release/acquire atomics head_/tail_,
    // never the buffer storage, so calling them concurrently with the producer's
    // push() is data-race-free. Do NOT add a non-const overload or a path to
    // pop() from a second consumer.
    const RingBuffer<Trade>& getTradeRingBuffer() const { return tradeHistory_; }
    void clearTradeHistory() { /* ring buffer wraps automatically */ }

    void resetStatus() {
        tradingState_ = TradingState::Continuous;
        publishedState_.store(TradingState::Continuous, std::memory_order_release);
        referencePrice_ = 0;
        priceUpdates_ = 0;
        sessionBegun_ = false;
        sessionDate_ = 0;
        preHaltState_ = TradingState::Continuous;
    }

    // Trading state machine (regulator/engine controls; participants observe).
    // Set the trading state. Out-of-line so the structured-event sink
    // can record the transition without leaking the StructuredLog
    // include into this header's downstream consumers. Moving from an
    // accumulation state (PreOpen / AuctionOpen / AuctionClose /
    // VolatilityAuction) to Continuous or PostClose runs uncross() first,
    // under the same lock: the flip is the opening / closing cross.
    //
    // Decision 7: the transition table (docs/MatchingRules.md Rule 7.7) is
    // enforced. A transition off it is refused — the book stays where it
    // was, logs `trading_state_refused`, and the caller sees it in
    // getTradingState(). PreOpen begins a session: from Continuous only
    // before the book's first session (books boot Continuous), and from
    // PostClose only through beginSession() with a later trading date. A
    // halt is a pause: Halted resumes only to the state it was entered from,
    // or ends the session (PostClose).
    // Replay applies what the journal holds without judging it: the engine
    // journals only transitions that were applied.
    // `record` is the transition's write-ahead (recordFirst): called once the
    // table allows the edge and before anything changes. False refuses it:
    // no flip, no cross, no release or cancel, no election, no onTradingState.
    bool setTradingState(TradingState s, RecordFn record = {});  // false: refused
    // Enter PreOpen for trading date `tradingDate` (days since 1970-01-01;
    // 0 = undated, which PostClose refuses). Same rules as above.
    bool beginSession(uint32_t tradingDate, RecordFn record = {});
    uint32_t sessionDate() const { return sessionDate_; }  // 0 = none/undated
    bool sessionBegun() const { return sessionBegun_; }    // dated or not
    // Safe from any thread: reads publishedState_, the atomic copy the owner
    // stores after every change. Admin /auction and checkpoint call it off
    // the worker; tradingState_ itself is the worker's plain copy for the hot
    // path.
    TradingState getTradingState() const { return publishedState_.load(std::memory_order_acquire); }
    // The state a halt resumes to (meaningful while Halted).
    TradingState preHaltState() const { return preHaltState_; }
    // Convenience: legacy callers checking the binary halt flag still work.
    // True iff the book is currently in TradingState::Halted.

    // Configurable circuit breaker
    void setCircuitBreakerThreshold(double threshold) { cbThreshold_ = threshold; }
    // The instrument's price band, [minPrice, maxPrice] in ticks, from config
    // (instrument.<id>.min_price / max_price). Once set, an order or replace
    // priced outside it is refused at admission (STP-8). Before the first
    // order: throws std::logic_error over resting orders, and
    // std::invalid_argument for a band that is empty or wider than the price
    // map. Unset, the band is anchored on the first resting price instead, and
    // only addToBook enforces it.
    void setPriceRange(Price minPrice, Price maxPrice);
    double getCircuitBreakerThreshold() const { return cbThreshold_; }
    void setReferencePrice(Price price) { referencePrice_ = price; }

    // Price-band (LULD-style) admission filter. Distinct from the
    // volatility circuit breaker (a threshold on the same reference, tested
    // against the price of every continuous print; a breach moves the book
    // into VolatilityAuction and logs breaker_trip — see printBand). The band
    // REJECTS
    // individual orders
    // priced outside [ref*(1-pct), ref*(1+pct)] without affecting market
    // state. Both can be active simultaneously.
    //
    // Argument: pct is the fractional half-width (0.05 = ±5%). Pass 0 to
    // disable. Reference price is `referencePrice_`, the same value the
    // breaker uses; if no reference has been seen yet, the band is not
    // applied (orders are admitted unconditionally so the first trade can
    // establish a reference).
    void setPriceBandPct(double pct) { priceBandPct_ = pct < 0 ? 0 : pct; }
    double getPriceBandPct() const   { return priceBandPct_; }

    // Market-order sweep protection: cap how far a market order may walk
    // from the arrival touch price (fractional half-width, e.g. 0.10 = 10%).
    // 0 disables; default 5%. The portion of a market order that would fill
    // beyond the collar is left unfilled (and cancelled), so a single sweep
    // cannot clear the book at runaway prices. Replay re-runs matching, so set
    // it before traffic and to the value the journal was written under.
    void setMarketProtectionPct(double pct) { marketProtectionPct_ = pct < 0 ? 0 : pct; }
    double getMarketProtectionPct() const   { return marketProtectionPct_; }
    // The price a notional cap values an order at (STP-12). A limit-priced order
    // is worth its limit; a Market or trigger order has none, so it is valued at
    // the highest price it can trade at, or, a buy with the collar off, at what
    // the resting asks charge for `qty` (buySweepPrice); a Stop or MIT at its
    // trigger, or as a Market order once that is reached. 0 if there is no price
    // to value it at, which a cap refuses. Takes bookLock_ only for those orders,
    // as a sync engine's caller is not the only thread on the book.
    static constexpr bool valuedOffTheBook(OrderType t) {
        return t == OrderType::Market || t == OrderType::MOC || t == OrderType::Stop ||
               t == OrderType::MIT || t == OrderType::StopLimit || t == OrderType::TrailingStop;
    }
    Price notionalPrice(ParticipantId participantId, Side side, OrderType type, Price price,
                        Quantity qty, Price stopPrice, Price stopLimitPrice,
                        Price trailAmount) const {
        if (!valuedOffTheBook(type)) [[likely]] return price;
        std::lock_guard<std::mutex> lock(bookLock_);
        sweepNow_ = 0;   // this operation's clock
        return notionalPriceLocked(participantId, side, type, price, qty, stopPrice,
                                   stopLimitPrice, trailAmount);
    }

    // Takes bookLock_: the admin /otr endpoint calls this from its own thread
    // while the owning worker inserts into participantRisk_ under that lock.
    ParticipantStats getParticipantStats(ParticipantId id) const {
        const auto lock = lockForRead();
        auto* state = participantRisk_.find(OTRKey(id, symbolId_));
        if (state) {
            ParticipantStats stats;
            stats.ordersSubmitted = state->ordersSubmitted;
            stats.tradesExecuted = state->tradesExecuted;
            stats.rejectedOrders = state->rejectedOrders;
            stats.netPosition = state->currentExposure;
            return stats;
        }
        return ParticipantStats{};
    }

    const ParticipantRiskState* getParticipantRiskState(ParticipantId id) const {
        return participantRisk_.find(OTRKey(id, symbolId_));
    }

    // Depth limit: max price levels per side (0 = unlimited)
    void setMaxDepth(size_t maxLevels) { maxDepthPerSide_ = maxLevels; }
    size_t getMaxDepth() const { return maxDepthPerSide_; }

    // Get all active orders (for snapshots/inspection)
    // Note: returns up to maxOrders pointers into a caller-provided buffer
    size_t getAllOrders(const Order** out, size_t maxOrders) const;

    // Iterate all active orders (for checkpoint — avoids allocation).
    // CALLER MUST hold bookLock_ (or otherwise guarantee no concurrent writer)
    // — this overload does NOT lock. Safe from the owning worker thread; use
    // forEachOrderLocked() from any other thread.
    template<typename Fn>
    void forEachOrder(Fn&& fn) const {
        orderLookup_.forEach([&](OrderId, Order* order) {
            if (order) fn(*order);
        });
    }

    // Same as forEachOrder, but acquires bookLock_ for the whole iteration so
    // it is safe to call from a thread that does NOT own the book — checkpoint,
    // position rebuild. Writers take the lock exclusively, so
    // orderLookup_ cannot be mutated/rehashed mid-walk. The callback must not
    // re-enter a method that takes bookLock_ (no re-entrancy on the non-
    // recursive mutex).
    //
    // Resting orders come first, each level front to back (bids, then asks),
    // then the parked ones, each list front to back: stops, trailing stops,
    // auction market orders, on-close orders. A checkpoint re-adds the orders
    // in this order, so it is the time priority and the queue order it
    // restores; the id map's order queued a level, and then each list, by order
    // id. The list order decides which elected stops
    // run first and which market orders an uncross fills first.
    template<typename Fn>
    void forEachOrderLocked(Fn&& fn) const {
        std::lock_guard<std::mutex> lock(bookLock_);
        const auto level = [&](Price, const OrderList& orders) {
            for (const Order* o = orders.front(); o; o = o->next) fn(*o);
        };
        bids_.forEachLevel(level);
        asks_.forEachLevel(level);
        for (const auto* list : {&stopOrders_, &trailingStopOrders_, &auctionMarketOrders_,
                                 &onCloseOrders_})
            for (const Order* o : *list)
                if (o) fn(*o);
        // An order off the book is in the list its type names (untrackOrder
        // relies on the same rule); anything else off it, none today, still
        // goes, in id order, rather than out of the checkpoint.
        orderLookup_.forEach([&](OrderId, Order* order) {
            if (order && !order->inBook && !parkedInAList(order->type)) fn(*order);
        });
    }

    // The pegs in the order a reprice pass moves them (updatePeggedOrders):
    // the order they queue in at a new price, and which of them a clamp sees
    // already moved. A cancel or fill reorders it, so a checkpoint writes it
    // rather than rebuild it from the levels; restorePegQueue reads it back.
    // Locks like forEachOrderLocked.
    template<typename Fn>
    void forEachPeggedOrderLocked(Fn&& fn) const {
        std::lock_guard<std::mutex> lock(bookLock_);
        for (const Order* o : peggedOrders_)
            if (o) fn(*o);
    }

    // The worker lets bookLock_ go for nanoseconds between two requests, so a
    // reader asleep on it is woken too late, again and again. A reader on another
    // thread takes the lock with lockForRead(), and the worker calls
    // letReadersIn() where the book is whole and it holds no lock: if a read is
    // waiting, it waits until one has the lock. At most one per call, so a
    // stream of reads cannot hold matching up.
    bool readerWaiting() const {
        const uint32_t served = readsServed_.load(std::memory_order_acquire);
        return readsAsked_.load(std::memory_order_acquire) != served;
    }
    void letReadersIn() const {
        const uint32_t served = readsServed_.load(std::memory_order_acquire);
        if (readsAsked_.load(std::memory_order_acquire) == served) [[likely]] return;
        readsServed_.wait(served, std::memory_order_acquire);
    }

    // MD-9: run fn() under bookLock_, a consistent cut of the book (the
    // ITCH resync). fn must not call a method that takes bookLock_.
    template<typename Fn>
    void withBookLock(Fn&& fn) const {
        std::lock_guard<std::mutex> lock(bookLock_);
        fn();
    }

    // Every displayed resting order: bids then asks, each best price first
    // and in time priority within a level. Caller holds bookLock_.
    template<typename Fn>
    void forEachDisplayedOrder(Fn&& fn) const {
        auto walk = [&](Price, const OrderList& level) {
            for (const Order* o = level.front(); o; o = o->next)
                if (!o->isHidden && displayQuantity(*o) > 0) fn(*o);
        };
        bids_.forEachLevel(walk);
        asks_.forEachLevel(walk);
    }

    // The displayed book as a BookSnapshotEvent: forEachDisplayedOrder's walk,
    // each order at its displayed quantity, with this book's trading state.
    // The Locked form: caller holds bookLock_ (withBookLock), so the cut can be
    // ordered against the book's events. The other takes the lock itself.
    BookSnapshotEvent displayedSnapshotLocked() const;
    BookSnapshotEvent displayedSnapshot() const {
        std::lock_guard<std::mutex> lock(bookLock_);
        return displayedSnapshotLocked();
    }

    // Getters
    // H1: getOrder() takes NO lock and hands out a raw pointer into orderPool_.
    // Callers that dereferenced it — every releasePosition(book->getOrder(id))
    // site — read a pooled Order with no lock and no liveness guarantee, which
    // is a use-after-free once a concurrent fill or a shutdown sweep has
    // returned that slot to the pool. Prefer cancelOrderReleasing() below;
    // getOrder() remains for single-threaded tests and read-only inspection.
    const Order* getOrder(OrderId orderId) const;

    // Recovery only: put a checkpoint's order back where it rested or was
    // parked, as it was. Not an arrival — addOrder judged one, and refused a
    // halted or closed book's every order, a trailing stop entered without a
    // price (no last trade until the Counters record after the orders) and a
    // post-only offer an auction's call period crossed. So no admission rule,
    // no match, no sweep or reprice, no reference price seeded: the book it
    // came from had done all of that. Placed by type and the restored state: a
    // resting type behind its level, a stop, trailing stop or auction market
    // order at the back of its list, an on-close order on onCloseOrders_, or
    // where the close released it once the book reached AuctionClose (a halt
    // there keeps it released; PostClose has cancelled every unreleased one).
    // Returns None, or why it could not be placed: a duplicate id, a type
    // that never rests, a full list or pool, a price the book cannot hold.
    // arrivalSeq is the order's age when the checkpoint was taken (Order::
    // arrivalSeq); 0, from a checkpoint written before ages were carried,
    // draws a fresh one as a new arrival would.
    RejectReason restoreOrder(OrderId orderId, ParticipantId participantId, Side side,
                              Price price, Quantity qty, OrderType type, Price stopPrice,
                              Quantity displayQty, TimeInForce tif, uint64_t expiryTime,
                              Price stopLimitPrice, PegType pegType, Price pegOffset,
                              Price trailAmount, Quantity minQty, bool hidden,
                              uint64_t arrivalSeq = 0);

    // Recovery only: mark a parked stop as already elected, frozen at
    // `stopPrice`, the state a checkpoint found it in (see
    // kMaxStopExecutionsPerSweep). It fires on the next sweep. No-op for an
    // order that is not a parked stop.
    void restoreStopElection(OrderId orderId, Price stopPrice);

    // Recovery only: put an un-elected trailing stop's trail back where the
    // checkpoint found it (its trigger, and the extreme that trigger trails).
    // Re-adding it re-derived both from the last trade, or from its own price.
    // No-op for any other order.
    void restoreTrailingStop(OrderId orderId, Price stopPrice);

    // Recovery only: give a snapshot-restored order back the quantity it had
    // executed. A snapshot re-adds the order at its leaves; without its fills
    // a later replace (newQty = new total) would be applied against zero.
    void restoreExecutedQty(OrderId orderId, Quantity cumQty);

    // Recovery only: put back what was left of a resting iceberg's displayed
    // slice; the re-add showed a fresh one. 0, or any other order: no-op.
    void restoreIcebergSlice(OrderId orderId, Quantity visibleQty);

    // Position-relevant fields of an order, returned BY VALUE so no pointer
    // escapes the lock. `found` false means the order was already gone.
    struct OrderExposure {
        ParticipantId participantId{0};
        Side          side{Side::Buy};
        Quantity      remainingQty{0};
        bool          found{false};
        // The order exists but `requester` does not own it. `found` stays
        // false — nothing was cancelled, so there is no exposure to release
        // and a caller that only checks `found` still does the right thing.
        bool          denied{false};
        // Found and owned, but its record was refused: nothing was cancelled.
        bool          refused{false};
    };

    // Cancel the order and report the exposure it was holding, both inside the
    // SAME bookLock_ critical section. This replaces the
    // getOrder()-then-cancelOrder() pattern: the read now provably happens
    // while the order is still alive, and it costs one lock acquisition rather
    // than the two a separate locked getter would add to the cancel hot path.
    // `record` as for modifyOrder: called once the order is found and owned,
    // before it is cancelled; false leaves it resting (found stays true,
    // refused is set).
    OrderExposure cancelOrderReleasing(OrderId orderId,
                                       ParticipantId requester = kAnyParticipant,
                                       RecordFn record = {});
    size_t getBidLevelsCount() const;
    size_t getAskLevelsCount() const;
    SymbolId getSymbolId() const { return symbolId_; }
    bool isHalted() const { return tradingState_ == TradingState::Halted; }

    // Event listener (replaces std::function callbacks).
    //
    // KNOWN HAZARD, deliberately NOT guarded here — see the Phase 0 report.
    // There is exactly ONE public listener slot, and ItchPublisher,
    // MarketMaker and InformedTrader all claim it through this setter. A second claim silently replaces the
    // first, so two protocols (or two agents) on one book means one of them
    // goes deaf with no diagnostic. MarketMaker.h:89 and InformedTrader.h:88
    // collide exactly this way today.
    //
    // An assert here does NOT work: `set(A)` then `set(B)` is the same call
    // sequence whether the caller means "swap between phases" (legitimate,
    // e.g. ManualTest.cpp:1055/1065/1094) or "both listen at once" (a bug).
    // The slot cannot express the difference. Separating them needs an API
    // change — an explicit add/clear contract, or a MultiplexListener the
    // book owns — which is the fan-out work, not this.
    // Current client-facing listener, so a decorator can interpose without the
    // application losing what it registered.
    EventListener* eventListener() const {
        return listener_ == &nullListener() ? nullptr : listener_;
    }

    void setEventListener(EventListener* listener) {
        listener_ = listener ? listener : &nullListener();
        refreshTradeListenerFlag();
    }

    // True iff a real (non-null) trade listener is registered. The fill hot
    // path consults this to skip the per-fill onTrade vtable dispatch entirely
    // when no listener is wired (see match()/matchProRata()).
    bool hasTradeListener() const { return hasTradeListener_; }

    // Secondary, engine-owned listener for internal observation (e.g. OCO
    // contingent-order tracking). Kept separate from the user listener slot
    // above so installing one does not clobber a market-data
    // listener. Receives the same order-update events.
    void setEngineListener(EventListener* listener) {
        engineListener_ = listener ? listener : &nullListener();
        refreshTradeListenerFlag();
    }

    // Emit a rejection notification for an order the engine declined before
    // it ever reached the book (e.g. a hierarchical pre-trade risk breach).
    // Touches no order; notifies listeners so the reject is observable on the
    // same path as in-book rejects. It draws the book's sequence number
    // without bookLock_: safe by ownership, as the engine calls it only from
    // the book's worker, and in async mode only the owning worker mutates a
    // book.
    void emitReject(OrderId orderId, Quantity qty, RejectReason reason) {
        notifyOrderUpdate(orderId, OrderStatus::Rejected, 0, qty, 0, reason);
    }

    // Trade ids continue across a restart (roadmap 1.4-D1). A checkpoint keeps
    // only resting orders, so it records the next id; replay restores it and
    // never lowers it.
    uint64_t nextTradeIdLocked() const {
        std::lock_guard<std::mutex> lock(bookLock_);
        return nextTradeId_;
    }
    void restoreNextTradeId(uint64_t next) {
        std::lock_guard<std::mutex> lock(bookLock_);
        if (next > nextTradeId_) nextTradeId_ = next;
    }
    // Order ages (Order::arrivalSeq) the same way: the checkpoint records the
    // next one, and replay restores it and never lowers it.
    uint64_t nextArrivalLocked() const {
        std::lock_guard<std::mutex> lock(bookLock_);
        return nextArrival_;
    }
    void restoreNextArrival(uint64_t next) {
        std::lock_guard<std::mutex> lock(bookLock_);
        if (next > nextArrival_) nextArrival_ = next;
    }
    // And the band a book with no configured range (setPriceRange) anchored
    // on its first resting price (ensurePriceRange). Restored before any
    // order, or the first one put back re-anchors it and orders the live band
    // held no longer fit (JOURNAL-2). False: configured, or not anchored yet.
    bool anchoredRangeLocked(Price& minPrice) const {
        std::lock_guard<std::mutex> lock(bookLock_);
        if (priceRangeConfigured_ || !bids_.rangeSet()) return false;
        minPrice = bids_.minPrice();
        return true;
    }
    // And when the current volatility auction's dwell started (the caller's
    // clock at its first due-check), so a restart does not start it again
    // (JOURNAL-7). False: not started.
    bool volatilityClockLocked(uint64_t& start) const {
        std::lock_guard<std::mutex> lock(bookLock_);
        start = volatilityClockStart_;
        return volatilityClockStarted_;
    }
    // Replay applies it after the book's TradingStateChange records, whose
    // entry into VolatilityAuction resets the clock.
    void restoreVolatilityClock(uint64_t start) {
        std::lock_guard<std::mutex> lock(bookLock_);
        volatilityClockStarted_ = true;
        volatilityClockStart_ = start;
    }
    // A band already set (configured at boot, or anchored) is kept.
    void restoreAnchoredRange(Price minPrice) {
        std::lock_guard<std::mutex> lock(bookLock_);
        if (bids_.rangeSet()) return;
        bids_.setRange(minPrice);
        asks_.setRange(minPrice);
    }
    // So are the prices the dropped trades left: the last trade (a market-vs-
    // market auction crosses at it) and the breaker's reference, which a book
    // without one re-seeds from its next order; and the last trade's quantity,
    // which market data shows beside its price. 0 restores nothing.
    struct CheckpointPrices { Price lastTrade; Price reference; Quantity lastTradeQty = 0; };
    CheckpointPrices checkpointPricesLocked() const {
        std::lock_guard<std::mutex> lock(bookLock_);
        return {lastTradePrice_, referencePrice_, lastTradeQty_};
    }
    void restorePrices(const CheckpointPrices& p) {
        std::lock_guard<std::mutex> lock(bookLock_);
        if (p.lastTrade != 0) lastTradePrice_ = p.lastTrade;
        if (p.reference != 0) referencePrice_ = p.reference;
        if (p.lastTradeQty != 0) lastTradeQty_ = p.lastTradeQty;
    }
    // And each participant's position and order-to-trade counters here: the
    // maxPositionSize check and /otr read them. Restoring sets them, because
    // the Snapshot records before them counted the resting orders again.
    struct ParticipantPosition {
        ParticipantId participant; int64_t netPosition;
        uint64_t ordersSubmitted; uint64_t tradesExecuted;
    };
    template <typename Fn>
    void forEachPositionLocked(Fn&& fn) const {
        std::lock_guard<std::mutex> lock(bookLock_);
        participantRisk_.forEach([&](const OTRKey& key, const ParticipantRiskState& s) {
            if (s.currentExposure != 0 || s.ordersSubmitted != 0 || s.tradesExecuted != 0)
                fn(ParticipantPosition{key.participant, s.currentExposure,
                                       s.ordersSubmitted, s.tradesExecuted});
        });
    }
    void restorePosition(const ParticipantPosition& p) {
        std::lock_guard<std::mutex> lock(bookLock_);
        auto& s = participantRisk_[OTRKey(p.participant, symbolId_)];
        s.currentExposure = p.netPosition;
        s.ordersSubmitted = p.ordersSubmitted;
        s.tradesExecuted = p.tradesExecuted;
    }

    // A checkpoint's PEG_QUEUE record: the peg goes to the back of the
    // reprice list. Applied in list order, after the orders, they rebuild it.
    void restorePegQueue(OrderId orderId);
    // The released LOC orders the same way (Journal.h SNAPSHOT_LOC_QUEUE).
    template <typename Fn>
    void forEachReleasedLocLocked(Fn&& fn) const {
        std::lock_guard<std::mutex> lock(bookLock_);
        for (OrderId id : locActiveIds_) fn(id);
    }
    void restoreLocQueue(OrderId orderId);

    // Replay mode: re-applies records without re-judging them, and silently.
    void setReplayMode(bool replay) { replayMode_ = muted_ = replay; }
    bool isReplayMode() const { return replayMode_; }
    // Within replay mode, tell the listeners what each record causes, as live
    // (MatchingEngine::setReplayListener). With no listener the event numbers
    // are still drawn, so a replayed book goes on from the live one's.
    void setReplayEvents(bool on) { muted_ = replayMode_ && !on; }

    // The number the book's next event takes; a checkpoint carries it, so a
    // report's sequenceId is the same whoever computes it from the journal.
    uint64_t nextEventSequence() const {
        return nextSequenceNumber_.load(std::memory_order_relaxed);
    }
    void restoreNextEventSequence(uint64_t next) {
        if (next > nextEventSequence()) nextSequenceNumber_.store(next, std::memory_order_relaxed);
    }
    // Replay of an Outcome record (Journal.h): the update as it was told live.
    void replayOutcome(OrderUpdate u) {
        if (muted_) return;
        // The live event drew a number unless the engine told it (reportAmendOutcome).
        if (u.sequenceNumber != 0) u.sequenceNumber = nextSequenceNumber_++;
        listener_->onOrderUpdate(u);
    }

    // MD-8: ITCH carries price and shares in 32 bits. ItchPublisher sets this
    // on its book, and admission (new orders and replaces) then rejects a
    // price or limit outside [0, 2^32) as InvalidPrice and shares >= 2^32 as
    // InvalidQuantity, instead of the encoder truncating them. Set before
    // traffic, like the other setters. Replay never re-judges it.
    void setItchFieldLimits(bool on) { itchFieldLimits_ = on; }

    Price getBestBid() const;
    Price getBestAsk() const;
    Price getMidPrice() const;

    double getOTR(ParticipantId p) const {
        auto* state = participantRisk_.find(OTRKey(p, symbolId_));
        return state ? state->getOTR() : 0.0;
    }

    void setMatchAlgorithm(MatchAlgorithm algo) { matchAlgorithm_ = algo; }

    // ─── P3-8 Order-pool utilization / controlled degradation ─────────
    // Fixed-size Order pool. When it fills, new orders are shed (rejected)
    // BEFORE true exhaustion so resting orders can still be cancelled/matched.
    size_t poolCapacity() const { return orderPool_.capacity(); }
    size_t poolInUse() const { return orderPool_.capacity() - orderPool_.available(); }
    double poolUtilization() const {
        const size_t cap = orderPool_.capacity();
        return cap ? static_cast<double>(cap - orderPool_.available()) /
                         static_cast<double>(cap)
                   : 0.0;
    }
    // Count of new orders shed due to pool pressure (RejectReason::PoolCapacityExceeded).
    uint64_t getPoolRejectCount() const { return poolRejects_; }

    // Current count of orders participant `pid` has resting in this book — the
    // O(1) value backing the self-trade pre-check. Exposed for tests/telemetry;
    // a parity test asserts it equals a ground-truth scan of bids_/asks_.
    uint32_t stpRestingCount(ParticipantId pid) const {
        return pid < kStpMaxParticipants ? stpResting_[pid] : 0;
    }

    // Test-only ground truth: count orders for `pid` ACTUALLY resting in
    // bids_/asks_ by scanning. The O(1) counter (stpRestingCount) must always
    // equal this for any tracked id — the StpOccupancyTest parity assertion.
    uint32_t debugScanRestingCount(ParticipantId pid) const {
        uint32_t n = 0;
        auto count = [&](Price, const OrderList& level) {
            for (const Order* o = level.front(); o; o = o->next)
                if (o->participantId == pid) ++n;
        };
        bids_.forEachLevel(count);
        asks_.forEachLevel(count);
        return n;
    }

    // Degradation thresholds (fractions of pool capacity).
    static constexpr double kPoolWarnPct   = 0.80;  // warn / observe
    static constexpr double kPoolRejectPct = 0.95;  // reject new orders

    // ─── Stop-election fan-out bound ──────────────────────────────────────────
    // How many elected stop orders one sweep will EXECUTE inline on a single
    // incoming order — checkStopOrders() and updateTrailingStops() each get
    // this budget. The rest are latched (isStopTriggered = true) and execute on
    // the next sweep. Public because it is a venue-facing guarantee about
    // single-order latency, and a test pins it.
    //
    // Why a bound exists at all. One trade print can elect every stop resting at
    // or through that price — 16384 of them, the stopOrders_ capacity. Each
    // election runs a full match() plus book mutation plus market-data publish.
    // Measured on this box (Apple Silicon, Release -O3, library assertions on),
    // one order into a book with N stops all elected by its own print:
    //
    //     N       median latency of that ONE order (before this bound)
    //     10        2.2 us
    //     100      23.8 us
    //     1000    397.5 us
    //     10000     2.13 ms
    //
    // against a 237 ns P50. Unbounded in the only sense that matters: the
    // engine's tail became a function of how many stops clients happened to
    // park, not of the engine. (It was never unbounded RECURSION — the sweep
    // takes lastTradePrice by value, so a triggered stop's own fill price
    // cannot elect further stops within the same sweep.)
    //
    // Why 64. An election measured ~210 ns here, so 64 of them is ~13 us of
    // execution work — the same order of magnitude as the O(stops) scan that
    // has to happen anyway, and a tail a venue can state. Lower starves a real
    // flash crash across more messages for no latency win, since the scan then
    // dominates; higher puts the millisecond back.
    //
    // A deferred election is never cancelled: the latch means the next sweep
    // fires it regardless of where the price has moved back to.
    static constexpr size_t kMaxStopExecutionsPerSweep = 64;

private:
    // Update the utilization gauge and, on an upward band crossing, warn (≥80%),
    // note the reject band (≥95%), or raise a critical alert (100%). Cheap:
    // one gauge store + a couple of integer compares. Called on the book's
    // owning worker thread (the addOrder path).
    void updatePoolUtilization(size_t inUse, size_t cap);

    // Internal cancel that does NOT take bookLock_. Public cancelOrder
    // wraps this with a unique_lock; callers that already hold the lock
    // (expireOrders, cancelAllForParticipant) call this directly to
    // avoid self-deadlock on the non-recursive mutex.
    void cancelOrderImpl(OrderId orderId);

    // True if `requester` may act on `orderId`. MUST be called with bookLock_
    // held: it dereferences the pooled Order to read its owner, and reading
    // that without the lock is the use-after-free H1 was about. Missing order
    // is "permitted" so the caller's own not-found handling still runs and
    // reports OrderNotFound rather than an ownership failure.
    bool ownedBy(OrderId orderId, ParticipantId requester) const;

    // Release parked MOC/LOC orders into the book when AuctionClose begins.
    void releaseOnCloseOrders();
    // Cancel any LOC orders remaining in the book after uncross completes.
    void cancelLocOrders();

    // Stack-buffer capacity for the batched per-fill work in match() (onTrade
    // dispatch, trade-fill audit logging, deferred lookup erases). A single
    // aggressive order that produces more fills than this is handled by
    // flush-and-continue inside the loop — the batch is drained and reused, so
    // no fill is ever truncated regardless of sweep depth.
    static constexpr int kMaxFillsPerOrder = 256;

    // Both return the sweep's first print price, 0 if it printed nothing.
    Price match(Order* order);
    Price matchProRata(Order* order);
    // The book's algorithm, for every aggressor: arrival, replace, elected stop.
    Price sweep(Order* order) {
        return matchAlgorithm_ == MatchAlgorithm::ProRata ? matchProRata(order) : match(order);
    }
    bool checkSMP(const Order& incoming, const Order& resting) const;
    Quantity sweepFillQty(const Order& in) const;
    // Market protection's collar: the farthest price a Market order may reach
    // from the opposite touch. Callers check it is on and the side is not empty.
    Price marketCollar(const FlatPriceMap& opposite, bool isBuy) const {
        const Price touch = opposite.bestPrice();
        return isBuy ? collarAbove(touch) : touch - collarBand(touch);
    }
    Price collarBand(Price touch) const {
        return static_cast<Price>(static_cast<double>(touch) * marketProtectionPct_);
    }
    Price collarAbove(Price touch) const {
        const Price band = collarBand(touch);
        return band > std::numeric_limits<Price>::max() - touch
                   ? std::numeric_limits<Price>::max() : touch + band;
    }
    Price notionalPriceLocked(ParticipantId participantId, Side side, OrderType type, Price price,
                              Quantity qty, Price stopPrice, Price stopLimitPrice,
                              Price trailAmount) const;
    Price buySweepPrice(ParticipantId participantId, OrderType type, Quantity qty) const;

    void runTriggerSweeps(Price firstPrint);
    // THR-10. One branch on the hot path: expiryTime shares the cache line the
    // fill reads participantId from (Order.h), and is 0 for most orders.
    bool makerExpired(const Order& o) const { return o.expiryTime != 0 && expiredNow(o); }
    bool expiredNow(const Order& o) const;
    uint64_t expiryClockNow() const;
    void expireMaker(Order* o);
    // Cancels the orders due at currentTime but `except`, at most
    // kMaxExpiryBatch, and returns how many. `refused`: onExpire refused one,
    // which stays, and the batch stopped there.
    size_t expireDueLocked(uint64_t currentTime, const ExpireFn& onExpire, bool& refused,
                           OrderId except = 0);
    void checkStopOrders(Price lowPrint, Price highPrint);
    void latchElection(Order& order);   // latch + report Triggered, once
    Order* minQtyShortInCross(const AuctionResult& res) const;
    void updateTrailingStops(Price firstPrint, Price lastPrint);
    void updatePeggedOrders();
    // Cancel any market orders parked during an auction without
    // executing them (no candidate price, no counterparties, etc.).
    void cancelAuctionMarketOrders();

    // Shared auction price-discovery core. Assumes the caller already
    // holds bookLock_ (uncross() holds it unique; computeAuctionState()
    // holds it shared). Pure read — never mutates the book. Applies the
    // full venue tie-break cascade: max executable volume → min imbalance
    // → min distance to reference price → market-pressure side.
    AuctionResult discoverUncrossPrice() const;
    // Lock-free bodies of uncross() / setTradingState(), so a transition can
    // run the cross under the same bookLock_ as the flip (H4).
    void uncrossLocked();
    bool setTradingStateLocked(TradingState s, uint32_t tradingDate = 0, RecordFn record = {});
    // Write-ahead (Rule 2.7). With no record (no journal, or replay) true at
    // once. Otherwise: every order due on this operation's expiry clock but
    // `self` (the operation's own order) leaves first, each cancel recorded
    // before it is applied (onLazyExpire_); then the operation's own record.
    // From there to the end of the operation (endRecordedApply) the clock is
    // not read, so the book applies it exactly as replay will: replay applies
    // those cancels and then the operation, never reading a clock. False: a
    // record was refused; the cancels before it stand (they are on disk) and
    // the operation changes nothing else.
    bool recordFirst(RecordFn record, OrderId self);
    // Its first half alone, for an admission that reads what may expire.
    bool expireBeforeRecord(OrderId self);
    void endRecordedApply() { recordedApply_ = false; }
    bool transitionAllowed(TradingState to, uint32_t tradingDate) const;
    // H5: the orders STP takes out before discovery (see the definition).
    AuctionResult planAuctionSelfCrosses(std::vector<Order*>& victims) const;
    AuctionResult discoverExcluding(const std::vector<Order*>& sortedExcluded) const;
    void stpCancelAuctionOrder(Order* o);
    void updateAnalytics(Price price, Quantity qty, ParticipantId p1 = 0, ParticipantId p2 = 0);
    // The volatility breaker's one question, asked of every continuous print
    // (MR-2, FORMAL-1): may a print at this price happen now? The prices a
    // print may happen at around `reference`, cbThreshold_ either side; all
    // of them with no reference yet, or in a lean build. Integer bounds,
    // built once per sweep, so the per-fill test is two compares.
    struct PrintBand {
        Price lo;
        Price hi;
        bool admits(Price px) const { return px >= lo && px <= hi; }
    };
    PrintBand printBand(Price reference) const;
    // A print at `px` failed the band: in Continuous, the book enters
    // VolatilityAuction and breaker_trip is logged. Precondition: bookLock_ held.
    void tripBreaker(Price px);

    // H2: the PURE admission checks — no state mutation, no events, no
    // reject notifications. Returns RejectReason::None if the order may be
    // admitted. Shared so cancelReplace applies the same gates as a new
    // order; addOrder still runs its own inline copies because those are
    // interleaved with side effects (referencePrice_ init,
    // rejectedOrders accounting) that a replace must
    // NOT trigger. Folding addOrder onto this is a mechanical follow-up.
    RejectReason checkAdmission(ParticipantId participantId, Side side,
                                Price price, Quantity qty, OrderType type,
                                bool riskChecksBypassed);

    // ── addOrder decomposition ───────────────────────────────────────────────
    // addOrder takes bookLock_ ONCE at the top and holds it to the end; every
    // helper below is one step of that sequence and therefore shares a single
    // precondition: bookLock_ is ALREADY HELD by the caller. bookLock_ is a
    // plain std::mutex and is NOT recursive — a helper that re-takes it
    // deadlocks on the spot. All of them are defined in OrderBook.cpp directly
    // above their only call site, so the compiler can fold them back into the
    // hot path they were split out of.
    //
    // Two signalling conventions, both preserving addOrder's original
    // early-return shape exactly:
    //   * admit* / validate* / screen* -> std::optional<...>: nullopt means
    //     "passed, keep going"; a value means "addOrder returns this, now".
    //   * park*                        -> std::optional<AddOrderResult>:
    //     nullopt means "not handled here, keep going"; a value is the finished
    //     result (an OrderId for a parked order, or a reject reason).
    // See the matching section header in OrderBook.cpp for the details.
    RejectReason rejectOrder(OrderId orderId, ParticipantId participantId,
                             Quantity qty, RejectReason reason);
    std::optional<RejectReason> admitForTradingState(OrderId orderId, ParticipantId participantId,
                                                     Quantity qty, OrderType type);
    OB_ALWAYS_INLINE std::optional<RejectReason> validateOrderRequest(OrderId orderId, ParticipantId participantId,
                                                     Price price, Quantity qty, OrderType type,
                                                     Quantity& displayQty,
                                                     Price stopLimitPrice, Price stopPrice,
                                                     Price trailAmount);
    RejectReason checkItchFieldWidths(Price price, Quantity qty, Price stopLimitPrice) const;
    std::optional<RejectReason> admitPoolPressure(OrderId orderId, ParticipantId participantId,
                                                  Quantity qty);
    OB_ALWAYS_INLINE std::optional<RejectReason> admitPriceBand(OrderId orderId, ParticipantId participantId,
                                               Price price, Quantity qty, OrderType type);
    std::optional<RejectReason> admitPostOnly(OrderId orderId, ParticipantId participantId,
                                              Side side, Price price, Quantity qty, OrderType type);
    std::optional<RejectReason> admitParkCapacity(OrderId orderId, ParticipantId participantId,
                                                  Quantity qty, OrderType type);
    // The accumulation states: orders are admitted but nothing matches until
    // the uncross.
    bool inAuctionState() const {
        return tradingState_ == TradingState::PreOpen      ||
               tradingState_ == TradingState::AuctionOpen  ||
               tradingState_ == TradingState::AuctionClose ||
               tradingState_ == TradingState::VolatilityAuction;
    }
    void announceAccepted(const Order& order);
    OB_ALWAYS_INLINE Order* allocateAndRegisterOrder(OrderId orderId, ParticipantId participantId, Side side,
                                    Price price, Quantity qty, OrderType type, Price stopPrice,
                                    Quantity displayQty, TimeInForce tif, uint64_t expiryTime,
                                    Price stopLimitPrice, PegType pegType, Price pegOffset,
                                    Price trailAmount, Quantity minQty, bool hidden);
    std::optional<AddOrderResult> parkOnCloseOrder(OrderId orderId, ParticipantId participantId,
                                                   Side side, Price price, Quantity qty,
                                                   OrderType type, TimeInForce tif,
                                                   uint64_t expiryTime, RecordFn record);
    // The record of a new order that is in the lookup (Accepted told): false
    // takes it out again and refuses it, JournalHalted.
    bool recordAdmitted(Order* order, Quantity qty, RecordFn record);
    Price bestNonPegPrice(Side side) const;
    Price pegPrice(Side side, Price fallback, PegType pegType, Price pegOffset) const;
    Price behindOppositeTouch(Side side, Price price) const;
    std::optional<RejectReason> admitPeg(OrderId orderId, ParticipantId participantId, Side side,
                                         Price price, Quantity qty, PegType pegType,
                                         Price pegOffset);
    void restPeggedOrder(Order* order, OrderId orderId, Side side, Price price, Quantity qty,
                         PegType pegType, Price pegOffset);
    OB_ALWAYS_INLINE std::optional<OrderId> parkNonMatchingOrder(Order* order, OrderId orderId, Side side,
                                                Price price, Quantity qty, OrderType type,
                                                PegType pegType, Price pegOffset,
                                                Price trailAmount);
    OB_ALWAYS_INLINE std::optional<RejectReason> screenFOK(Order* order, OrderId orderId,
                                          Quantity qty, OrderType type);
    OB_ALWAYS_INLINE std::optional<OrderId> screenMinQty(Order* order, OrderId orderId, Quantity qty,
                                        OrderType type, Quantity minQty);
    // Rest or finish an order after it matched. `cumBefore` is its cumQty
    // before this match: an order that traded and rests is reported
    // PartiallyFilled (GTS-4). New orders and elected stops pass 0.
    OB_ALWAYS_INLINE void finalizeRemainingQty(Order* order, OrderId orderId, Side side, Price price,
                              OrderType type, Quantity cumBefore = 0);
    bool checkRiskLimits(ParticipantId participantId, Side side, Price price, Quantity qty);

    // STP DecreaseAndCancel: shrink both by the smaller remaining quantity;
    // true => the resting order reached zero and must be cancelled.
    bool stpDecreaseBoth(Order* incoming, Order* resting);
    // C1: finalize an order that STP removed mid-match. True => deallocated,
    // caller must not rest or touch it. Shared by all four match() call sites.
    // C1: remove a resting order under STP, reporting CancelledBySTP. Shared
    // by match(), matchProRata() and uncross(). `lvl` must be book's best level.
    void stpCancelRestingOrder(Order* victim, OrderList* lvl, FlatPriceMap& book);
    void restateLevel(const Order& order, Quantity displayBefore);

    bool finalizeIfStpCancelled(Order* order);

    void notifyOrderUpdate(OrderId orderId, OrderStatus status, Quantity filledQty, Quantity remainingQty,
                           Price lastFillPrice = 0, RejectReason reason = RejectReason::None);
    void notifyMarketData(MarketDataUpdate::Action action, Side side, Price price);
    // Callers MUST have already filtered hidden orders — this does not
    // re-check isHidden, because Reduce needs the caller's before/after
    // display sizes anyway and a single filter point is easier to audit.
    void notifyBookVisible(BookVisibleUpdate::Action action, OrderId orderId,
                           Side side, Price price, Quantity quantity);

    void removeFromBook(Order* order);
    // false: depth limit or price range — the order is NOT in the book and the
    // caller must finish it (MATCH-11: two callers ignored this and left an
    // acked, live order in no price level).
    [[nodiscard]] bool addToBook(Order* order);
    bool canAddToBook(const Order* order) const;
    void ensurePriceRange(Price price);

    // ── Self-trade-protection occupancy (P1-2) ───────────────────────────────
    // Per-participant count of orders currently RESTING in THIS book, so the
    // pre-match self-trade check is an O(1) array lookup instead of the former
    // O(depth) scan of every crossable level. Maintained via Order::inBook:
    // stpNoteAdded on book entry (addToBook), stpNoteRemoved on every book exit
    // (cancel / fill / STP removal / expiry / uncross). Non-idempotent add +
    // idempotent remove: a missed removal site can only OVERcount -> the STP path
    // runs when it need not (safe, slower), never UNDERcount -> a self-trade slips
    // through (unsafe). Ids >= kStpMaxParticipants are untracked; stpNoneResting
    // returns false for them so they take the full STP path (conservative).
    static constexpr size_t kStpMaxParticipants = 1024;

    void stpNoteAdded(Order* order) {
        order->inBook = true;
        const ParticipantId pid = order->participantId;
        if (pid < kStpMaxParticipants) ++stpResting_[pid];
    }
    void stpNoteRemoved(Order* order) {
        if (!order->inBook) return;  // parked / never rested / already removed
        order->inBook = false;
        const ParticipantId pid = order->participantId;
        if (pid < kStpMaxParticipants && stpResting_[pid] > 0) --stpResting_[pid];
    }
    // True iff this participant has NO order a fill could self-match against.
    // Out-of-range ids conservatively return false (run the full STP path).
    bool stpNoneResting(ParticipantId pid) const {
        return pid < kStpMaxParticipants && stpResting_[pid] == 0;
    }

    // ─── Per-book memory footprint ────────────────────────────────────
    //
    // Every member below is allocated AND touched at construction (the pool
    // constructs each Order, the maps memset their storage), so an empty book
    // is fully resident from the moment it exists. This is what caps the
    // symbol count per process, so it is worth being able to compute:
    //
    //   orderPool_      P x 192 B          (P = order_pool_capacity)
    //   orderLookup_    2P(rounded to a power of 2) x 24 B
    //   tradeHistory_   T x 80 B           (T = trade_history_capacity)
    //   bids_ + asks_   ~1.7 MiB           (2 x 200,001-tick directory + bitmaps)
    //   FixedVectors    0.75 MiB           (6 x 16,384 slots + stpResting_)
    //
    // Measured with mach_task_basic_info over 10 books, empty (macOS, Release):
    //
    //   P = 200,000  57.9 MiB/book      P = 10,000  10.3 MiB/book
    //   P = 100,000  32.8 MiB/book      P =  1,000   7.9 MiB/book
    //
    // The default P is 10,000 (`order_pool_capacity`); T is 65,536
    // (`trade_history_capacity`). At the default, 100 symbols ≈ 1 GB. Raising
    // P to 200,000 makes the same 100 symbols ≈ 5.8 GB, so size it from the
    // symbol's real peak resting-order count, not from the biggest number that
    // fits — the pool sheds new orders at 95% (see the P3-8 path in
    // OrderBook.cpp), so the headroom above that peak is what buys safety.
    // The floor (everything but the pool, its lookup and the ring) is ~2.5 MiB
    // per book and is not currently configurable.

    // Mutex protecting the book's mutable state. Writers (addOrder,
    // cancelOrder, modifyOrder, cancelReplace, expireOrders,
    // cancelAllForParticipant, uncross) and the snapshot/auction readers
    // (getSnapshot, computeAuctionState) all take an exclusive lock. Without
    // this, a snapshot read could observe a side-flipping cancelReplace
    // mid-flight and return a torn view (an order on both sides) — exactly
    // the scenario the deleted Snapshot.tla spec produced as a counterexample
    // (SnapshotLockedBroken.cfg reproduces it).
    //
    // A plain std::mutex (not shared_mutex) because the engine's
    // single-writer-per-book worker-thread model has no writer-vs-writer
    // contention, and snapshot reads are rare and off the hot path — so
    // concurrent-reader throughput is not worth the 3-5x more expensive
    // uncontended write-lock of a shared_mutex. The exclusive read-lock only
    // serializes the (infrequent) reader against the writer, which the
    // shared_mutex already did anyway.
    mutable std::mutex bookLock_;
    // Reads that asked for bookLock_ through lockForRead(), and that got it.
    mutable std::atomic<uint32_t> readsAsked_{0};
    mutable std::atomic<uint32_t> readsServed_{0};
    std::unique_lock<std::mutex> lockForRead() const {
        readsAsked_.fetch_add(1, std::memory_order_acq_rel);
        std::unique_lock<std::mutex> lock(bookLock_);
        readsServed_.fetch_add(1, std::memory_order_acq_rel);
        readsServed_.notify_all();
        return lock;
    }

    // Bids: Descending Price (flat array, O(1) best-bid)
    FlatPriceMap bids_;
    // Asks: Ascending Price (flat array, O(1) best-ask)
    FlatPriceMap asks_;

    // STP occupancy counter (see stpNoteAdded/stpNoteRemoved). Zero-initialized;
    // uint32 x 1024 = 4 KiB per book. Indexed by participant id (< bound).
    uint32_t stpResting_[kStpMaxParticipants]{};

    // Pending orders by type — pre-allocated fixed vectors (no heap allocation).
    // Memory note: each `FixedVector<Order*, 16384>` is 128 KiB; the members
    // below total ~0.75 MiB per OrderBook regardless of utilization. That is
    // the smallest term in the footprint above (the pool and its lookup
    // dominate), so it is not where to start if a symbol budget is tight.
    FixedVector<Order*, 16384> stopOrders_;
    FixedVector<Order*, 16384> trailingStopOrders_;
    FixedVector<Order*, 16384> peggedOrders_;
    // Market orders submitted during PreOpen / AuctionOpen / AuctionClose.
    // Parked here instead of in the FlatPriceMap (they have no limit
    // price). At uncross time they are inserted at the discovered uncross
    // price and execute against limit liquidity; any remainder is
    // cancelled at the end of the uncross.
    FixedVector<Order*, 16384> auctionMarketOrders_;
    // matchProRata's per-level allocation scratch (MR-4); reserved up front.
    struct ProRataAlloc { Order* order; Quantity qty; };
    static constexpr size_t kProRataReserve = 1024;
    std::vector<ProRataAlloc> proRataScratch_;
    // MOC/LOC orders parked before AuctionClose. Released when the book
    // transitions to AuctionClose: MOC→auctionMarketOrders_, LOC→limit book.
    FixedVector<Order*, 16384> onCloseOrders_;
    // OrderIds of LOC orders released into the limit book during AuctionClose;
    // cancelled after uncross() completes.
    FixedVector<OrderId, 16384> locActiveIds_;

    // Pre-allocated Order storage. `order_pool_capacity` slots x 192 B, all
    // constructed (and therefore resident) at construction.
    //
    // DECLARED BEFORE orderLookup_ ON PURPOSE: the ctor sizes the lookup from
    // orderPool_.capacity(), which is only well-defined if the pool is
    // initialized first. Members initialize in declaration order, so this line
    // is what makes "the lookup can never be smaller than its own pool" a
    // property of the code rather than of a comment. Do not reorder.
    ObjectPool<Order> orderPool_;
    // O(1) Lookup — open-addressing hash map (replaces std::unordered_map).
    // Sized from orderPool_ and frozen (disallowRehash) so matching never
    // allocates; see the ctor in OrderBook.cpp.
    FlatHashMap<OrderId, Order*> orderLookup_;

    // ─── P3-8 pool-pressure state (owning worker thread only) ─────────
    // Per-symbol utilization gauge in the global MetricsRegistry (set in ctor).
    Gauge* poolGauge_ = nullptr;
    // Last-observed pressure band (0 normal, 1 warn ≥80%, 2 reject ≥95%,
    // 3 exhausted 100%). Used to log/alert only on upward transitions.
    int poolPressureBand_ = 0;
    // New orders shed due to pool pressure.
    uint64_t poolRejects_ = 0;

    // Event listener (replaces std::function callbacks — zero-cost vtable dispatch)
    EventListener* listener_ = &nullListener();
    // Secondary engine-internal listener (OCO tracking); see setEngineListener.
    EventListener* engineListener_ = &nullListener();

    // Cached: true iff either listener slot holds a real (non-null) listener.
    // Lets the fill hot path skip the onTrade vtable dispatch when nothing is
    // wired. Refreshed by setEventListener/setEngineListener.
    bool hasTradeListener_ = false;
    void refreshTradeListenerFlag() {
        hasTradeListener_ = (listener_ != &nullListener()) ||
                            (engineListener_ != &nullListener());
    }

    // Replay mode flag — re-applies records without re-judging them.
    bool replayMode_{false};
    // No events and no event numbers: a silent replay, or an order put back.
    bool muted_{false};
    bool itchFieldLimits_{false};  // MD-8, see setItchFieldLimits

    // Identity
    SymbolId symbolId_;
    MatchAlgorithm matchAlgorithm_;

    uint64_t nextTradeId_{1};
    uint64_t nextArrival_{1};   // Order::arrivalSeq's source; a checkpoint carries it
    Price lastTradePrice_{0};
    Quantity lastTradeQty_{0};
    bool priceRangeConfigured_{false};  // setPriceRange, not the first-rest anchor
    // Atomic so a future lock-free reader path cannot race with the
    // writer's increment. Today every caller
    // already serializes under unique_lock(bookLock_), so this is
    // defensive; cost is zero on the writer-only fast path.
    std::atomic<uint64_t> nextSequenceNumber_{1};

    // Analytics
    double vwap_ = 0.0;
    Quantity totalQty_ = 0;
    double cumulativePrice_ = 0.0;
    size_t priceUpdates_ = 0;

    // Safety
    Price referencePrice_{0};
    TradingState tradingState_{TradingState::Continuous};
    bool     sessionBegun_{false};  // decision 7: a PreOpen has happened
    uint32_t sessionDate_{0};       // its trading date; 0 = undated
    std::atomic<TradingState> publishedState_{TradingState::Continuous};  // see getTradingState
    TradingState preHaltState_{TradingState::Continuous};  // what Halted resumes to
    size_t maxDepthPerSide_{0};  // 0 = unlimited
    double cbThreshold_{0.05};   // Circuit breaker threshold (default 5%)
    uint64_t volatilityDwellNs_;          // set in the ctor (config or 5 min)
    uint64_t volatilityClockStart_{0};    // caller's clock at the first due-check
    bool     volatilityClockStarted_{false};
    double priceBandPct_{0.0};   // LULD price-band half-width (0 = disabled)
    double marketProtectionPct_{0.05};  // market-order sweep collar, as the breaker (0 = disabled)
    ExpiryClock expiryClock_;                     // lazy expiry (THR-10); unset = wall clock
    ExpireFn onLazyExpire_;
    // The expiry clock as one operation read it, so its screens and its sweep
    // agree on what has expired. 0 = not read yet; addOrder and cancelReplace,
    // the only callers of match(), reset it.
    mutable uint64_t sweepNow_{0};

    // Per-participant tracking — open-addressing hash maps
    FlatHashMap<OTRKey, ParticipantRiskState, OTRKeyHash> participantRisk_;

    // Trade history — bounded ring buffer (streams out, never reallocates).
    // Sized in the ctor from `trade_history_capacity` (default 65,536 x 80 B =
    // 5 MiB, resident); rounded up to a power of two, which RingBuffer requires.
    RingBuffer<Trade> tradeHistory_;

    // ─── Phase 4 Compliance ──────────────────────────────────────────
    FlatHashMap<ParticipantId, STPMode> stpModes_{1024};
    FlatHashMap<ParticipantId, ParticipantRole> participantRoles_{1024};

    // Last, so no member the add path reads moves (a shifted layout measured
    // a few ns slower on HonestBenchmark Paths A and L).
    // No order's expiryTime is earlier: a lower bound, lowered as an order with
    // one arrives and raised only by a sweep that saw every order, so
    // recordFirst walks the book only when an order may be due.
    uint64_t earliestExpiry_{UINT64_MAX};
    // Between an operation's own record and its end: the clock is not read
    // and nothing expires (recordFirst).
    bool recordedApply_{false};
};

} // namespace OrderMatcher
