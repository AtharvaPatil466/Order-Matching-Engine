#pragma once

#include <cstdint>
#include <limits>

namespace OrderMatcher {

using OrderId = uint64_t;
using ParticipantId = uint64_t;
using Price = int64_t;
using Quantity = uint64_t;
using SymbolId = uint32_t;

enum class Side : uint8_t {
    Buy,
    Sell
};

enum class OrderType : uint8_t {
    Limit,
    Market,
    IOC,          // Immediate or Cancel
    FOK,          // Fill or Kill
    Stop,
    StopLimit,    // Stop with separate limit price
    Iceberg,
    PostOnly,     // Maker-only: reject if would cross spread
    Pegged,       // Pegged to reference price (mid, primary)
    TrailingStop,
    Hidden,       // Fully dark order
    MIT,          // Market-if-Touched: triggers a market order when the
                  // price touches the trigger (favorable-direction mirror
                  // of Stop). Trigger level is carried in stopPrice.
    MOC,          // Market-on-Close: fills only at the closing cross
    LOC           // Limit-on-Close: resting limit, cancelled after close cross if unfilled
};

enum class TimeInForce : uint8_t {
    GTC,  // Good Till Cancel (default)
    GTD,  // Good Till Date/Time
    DAY   // Expires at end of trading session
};

enum class OrderStatus : uint8_t {
    New,
    Accepted,
    PartiallyFilled,
    Filled,
    Cancelled,        // Client-initiated, or an engine sweep (kill switch, expiry)
    // C1: the order was removed by self-trade prevention, not by its owner and
    // not by a trade. Distinct from Cancelled because the client did not ask
    // for it, and emphatically distinct from Filled: the pre-fix code let an
    // STP-cancelled order report Filled at full quantity, which then won its
    // OCO group and cancelled innocent siblings.
    //
    // Placed here rather than appended when OrderStatus was never cast to an
    // integer, serialized, journalled, or put on the wire. The gateway's
    // execution reports now carry it, so new statuses are appended.
    CancelledBySTP,
    Rejected,
    // A stop, stop-limit, MIT or trailing stop was elected: its trigger
    // printed. Reported once, when the election is latched and before any fill
    // it makes; not a fill and not terminal. Appended, not inserted: the
    // execution reports now carry this enum on the gateway wire.
    Triggered
};

// Did this status represent an actual execution? The ONLY statuses that may
// count as a fill are Filled and PartiallyFilled. Centralised because C1 was
// caused by a status being mistaken for an execution: anything testing "did
// this order trade?" must call this rather than open-coding a comparison, or
// the next status added re-opens the same hole.
constexpr bool isExecution(OrderStatus s) {
    return s == OrderStatus::Filled || s == OrderStatus::PartiallyFilled;
}

// Terminal statuses: the order is gone from the book and will not update again.
constexpr bool isTerminalStatus(OrderStatus s) {
    return s == OrderStatus::Filled || s == OrderStatus::Cancelled ||
           s == OrderStatus::CancelledBySTP || s == OrderStatus::Rejected;
}

enum class PegType : uint8_t {
    None,
    MidPeg,      // Pegged to mid-price ((best_bid + best_ask) / 2)
    PrimaryPeg   // Pegged to same-side best (best bid for buy, best ask for sell)
};

// "Whoever owns it" — the requester in a cancel/modify path that is not acting
// for a participant at all. Internal sweeps (expiry, auction cleanup, the kill
// switch, OCO's sibling cancel) act for the venue, so they are not constrained
// by ownership; a request arriving from a client always carries a real id.
//
// Chosen as the max value rather than 0 because 0 is a legal ParticipantId and
// is also what a default-constructed request carries — a sentinel that a
// forgotten field can produce by accident is not a sentinel.
constexpr ParticipantId kAnyParticipant = std::numeric_limits<ParticipantId>::max();

// Per-participant risk state (position limits, OTR) lives in fixed arrays of
// this many entries, indexed by id. An id at or above it never indexed out of
// bounds — it skipped those controls, silently (ENGTEST-1). So the engine
// rejects such an id at submitOrder and the credentials loader refuses to
// provision one.
constexpr ParticipantId kMaxParticipants = 1024;

enum class RejectReason : uint8_t {
    None,
    VolatilityCircuitBreaker, // No longer emitted (the breaker tests prints); kept for the wire
                              // (a new order trips the breaker instead)
    PostOnlyWouldCross,
    FOKInsufficientLiquidity,
    RiskLimitBreached,
    InvalidPrice,
    InvalidQuantity,
    SymbolNotFound,
    OrderNotFound,
    OutOfPriceRange,
    CapacityExhausted,        // Object pool or book capacity full
    RateLimitExceeded,        // Per-client rate limit exceeded
    QueueBackpressure,
    EngineStopped,
    MarketHalted,             // Submitted while book is in Halted state
    OrderTypeNotAllowedInState, // e.g. Market/IOC/FOK during auction
    OutsidePriceBand,         // LULD-style price collar violation (no halt)
    MarketClosed,             // Submitted while book is in PostClose state
    DuplicateOrderId,         // AddOrder with an id already in the book
    UnsupportedFixVersion,    // Unused since FIX was deleted; kept so later values keep their wire numbers
    MissingRequiredField,     // Required field absent

    // ─── Hot-path risk controls (P2-8 … P2-11) ──────────────────────────────
    // NOTE: extending this enum requires a matching case in every exhaustive
    // switch over RejectReason (TcpGateway.cpp). The Release build is
    // -Wall -Wextra -Werror, so a missing
    // case is a hard compile error, not a warning.
    KillSwitchActive,          // P2-8: engine kill switch engaged; new orders blocked
    PositionLimitExceeded,     // P2-9: participant net-position limit would be breached
    FatFingerReject,           // P2-10: fat-finger guard (max qty / price band / max notional)
    OrderToTradeRatioExceeded, // P2-11: participant order-to-trade ratio throttle engaged

    // P3-8: order pool under sustained pressure. Distinct from CapacityExhausted
    // (a hard "no slots left" failure): this is the CONTROLLED-degradation shed
    // — new orders are rejected at ≥95% utilization so the book keeps serving
    // cancels/matches for resting orders instead of hitting true exhaustion.
    PoolCapacityExceeded,

    // Iceberg submitted with displayQty == 0. Appended rather than filed next
    // to InvalidQuantity on purpose: the raw uint8_t goes on the wire
    // (GatewayResponse.rejectReason), so inserting mid-enum would silently renumber every later reason for live clients and
    // for any recorded capture. New reasons go at the end, always.
    InvalidDisplayQty,

    // Cancel/Modify/CancelReplace naming an order the requester does not own.
    // Deliberately distinct from OrderNotFound: answering "not found" for a
    // live order tells the requester their guess missed, which is a probe for
    // which order ids exist. It also hides a real authorisation failure behind
    // what looks like a routine race.
    NotOrderOwner,

    // A field is present on the wire but carries a value the schema does not
    // define — a side byte of 7, an orderType of 99. Distinct from
    // MissingRequiredField, which is for a field that is not there at all:
    // telling a client "missing required field" about a field they did send
    // points them at the wrong half of their encoder.
    InvalidFieldValue,

    // The journal could not write, so the engine takes nothing more until a
    // restart replays what the disk accepted (roadmap 1.4-D4). Distinct from
    // EngineStopped: an order sent just before this may or may not be on
    // disk, so a client has to reconcile its orders after the restart.
    JournalHalted,

    // Per-symbol increments (MatchingEngine::setIncrements): a price that is not
    // a multiple of the symbol's tick, a quantity that is not whole lots.
    InvalidTickSize,
    InvalidLotSize
};

// What a client is told. NotOrderOwner is deliberately indistinguishable from
// OrderNotFound on the wire: answering "that order exists, it is just not
// yours" confirms the id is live, which turns a cancel into an order-id
// oracle — walk the id space, keep the ones that come back "not yours", and
// you have mapped a competitor's resting book. The distinction is kept
// internally, where the logs and metrics are the ones that need it.
constexpr RejectReason clientVisibleReason(RejectReason r) {
    return r == RejectReason::NotOrderOwner ? RejectReason::OrderNotFound : r;
}

// Trading state controls how new orders are admitted into the book and
// whether continuous matching runs. State transitions are monotonic with
// respect to the lifecycle of a single trading session and only the
// engine / regulator should drive them — not market participants.
enum class TradingState : uint8_t {
    Continuous,    // Normal trading: new orders match immediately
    Halted,        // Regulator/auto halt: reject new orders; cancels allowed
    AuctionOpen,   // Opening auction: orders accumulate; no continuous match
    AuctionClose,  // Closing auction: same admission rules as AuctionOpen
    PreOpen,       // Pre-session: same admission as AuctionOpen, prior to
                   // the opening uncross. Orders accumulate to seed the
                   // opening auction.
    PostClose,     // Post-session: reject all new orders (MarketClosed);
                   // cancels still allowed for participants cleaning up
                   // remaining day orders.
    VolatilityAuction  // A short auction (orders accumulate, indicative is
                       // published) that reopens via a cross, instead of a
                       // hard halt. Same admission as the auction states.
                       // Entered when an order's first fill would print
                       // outside the breaker threshold, or via
                       // setTradingState; reopens after the dwell
                       // (roadmap 1.8-H3).
};

enum class MatchAlgorithm : uint8_t {
    PriceTime,  // FIFO at each price level (default)
    ProRata     // Proportional allocation at each price level
};

// Participant role for market-maker privilege tracking.
// DMM/LMM orders receive guaranteed floor allocation in pro-rata matching
// and priority in rounding-remainder distribution in price-time matching.
enum class ParticipantRole : uint8_t {
    Regular = 0,
    LMM,    // Lead Market Maker
    DMM     // Designated Market Maker
};

// Fixed-point price constants (4 decimal places)
constexpr int64_t PRICE_PRECISION = 10000;

// Order notional in WHOLE currency units.
//
// price is fixed-point (PRICE_PRECISION ticks per currency unit) and qty is a
// whole count, so price*qty is scaled up by PRICE_PRECISION and must be scaled
// back down. Every risk cap in the engine is expressed in whole units; a check
// that skips the divide compares against a limit 10,000x too large and lets
// oversized orders through. Widened to __int128 first because price*qty
// overflows int64 at venue scale (1e11 x 1e8 = 1e19 > INT64_MAX), and signed
// overflow is UB that wraps negative — i.e. silently passes the cap.
constexpr __int128 orderNotional(Price price, Quantity qty) {
    return (static_cast<__int128>(price) * static_cast<__int128>(qty)) / PRICE_PRECISION;
}

inline double toDouble(Price p) {
    return static_cast<double>(p) / PRICE_PRECISION;
}

inline Price toPrice(double p) {
    return static_cast<Price>(p * PRICE_PRECISION + 0.5);
}

} // namespace OrderMatcher
