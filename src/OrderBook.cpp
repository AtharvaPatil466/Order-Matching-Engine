#include "OrderBook.h"
#include "Config.h"          // for the per-symbol sizing keys (see below)
#include "FaultInjector.h"
#include "LatencyTracker.h"  // for nowNs()
#include "Metrics.h"         // for the per-symbol pool-utilization gauge (P3-8)
#include "StructuredLog.h"
#include <algorithm>
#include <chrono>
#include <bit>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace OrderMatcher {

// ─── Per-symbol sizing (config-driven) ──────────────────────────────────────
//
// These sizes are RESIDENT, not reserved: the pool constructs every Order up
// front, and the hash map / price map memset their storage, so an empty book
// faults in its whole footprint at construction. They are therefore the number
// that decides how many symbols fit on a box — see OrderBook.h for the
// per-book arithmetic.
//
// Keys follow the convention every other engine setting uses (Config.h): a
// key=value line in the config file, overridden by OB_<UPPER_KEY> in the
// environment — the same shape as journal_path / OB_JOURNAL_PATH. They are
// documented in config/engine.conf.example.
//
//   order_pool_capacity     OB_ORDER_POOL_CAPACITY      default 10000 slots
//   trade_history_capacity  OB_TRADE_HISTORY_CAPACITY   default 65536 trades
//
// There is deliberately NO key for orderLookup_: it is derived from the pool
// object itself so it cannot be sized independently of it (see the ctor).
constexpr size_t DEFAULT_ORDER_POOL_CAPACITY = 10000;
constexpr size_t DEFAULT_TRADE_HISTORY_CAPACITY = 65536;

// The config a book sizes itself from. OrderBook is constructed by
// MatchingEngine, which takes no config object, so the values are read the way
// the rest of the engine's OB_* settings are: the file named by OB_CONFIG_PATH
// (the environment spelling of main.cpp's `--config`), plus the OB_<KEY>
// environment override Config applies on every get. Parsed once per process;
// env overrides are still re-read per book, so a test can set one and build a
// book.
static const Config& sizingConfig() {
    static Config cfg;
    static const bool loaded = [] {
        if (const char* path = std::getenv("OB_CONFIG_PATH")) cfg.loadFile(path);
        return true;
    }();
    (void)loaded;
    return cfg;
}

// A positive size from config, else the built-in default. Zero/negative/garbage
// means "not configured" rather than "size this book to nothing".
static size_t configuredSize(const char* key, size_t fallback) {
    const int64_t v = sizingConfig().getInt64(key, static_cast<int64_t>(fallback));
    return v > 0 ? static_cast<size_t>(v) : fallback;
}

// The smallest display an iceberg of `total` may show: ceil(total /
// kMaxIcebergSlices), written so a total near 2^64 cannot overflow.
static Quantity minIcebergDisplay(Quantity total) {
    return total / OrderBook::kMaxIcebergSlices + (total % OrderBook::kMaxIcebergSlices != 0);
}

// requested == 0 keeps the documented ctor semantics: "engine default".
static size_t resolveOrderPoolCapacity(size_t requested) {
    return requested ? requested
                     : configuredSize("order_pool_capacity", DEFAULT_ORDER_POOL_CAPACITY);
}

// RingBuffer asserts a power-of-two size (it masks instead of dividing), so an
// operator's round number is rounded UP rather than rejected at startup. Floor
// of 2 because a 1-slot ring can hold nothing.
static size_t resolveTradeHistoryCapacity() {
    const size_t want = configuredSize("trade_history_capacity",
                                       DEFAULT_TRADE_HISTORY_CAPACITY);
    return std::bit_ceil(want < 2 ? size_t(2) : want);
}

// The volatility-auction dwell: `volatility_auction_dwell_ms`, else 5 minutes
// (roadmap 1.8-H3).
static uint64_t resolveVolatilityDwellNs() {
    constexpr size_t kDefaultMs = 5 * 60 * 1000;
    return static_cast<uint64_t>(configuredSize("volatility_auction_dwell_ms", kDefaultMs)) *
           1'000'000ULL;
}

OrderBook::OrderBook(SymbolId symbolId, MatchAlgorithm algo, size_t orderPoolCapacity)
    : bids_(Side::Buy, 200001), asks_(Side::Sell, 200001),
      orderPool_(resolveOrderPoolCapacity(orderPoolCapacity)),
      orderLookup_(orderPool_.capacity()),
      symbolId_(symbolId), matchAlgorithm_(algo),
      volatilityDwellNs_(resolveVolatilityDwellNs()),
      participantRisk_(1024),
      tradeHistory_(resolveTradeHistoryCapacity()) {
    proRataScratch_.reserve(kProRataReserve);  // 16 KiB: a pro-rata level of 1024 allocates nothing
    // orderLookup_ is sized FROM THE POOL ITSELF — orderPool_ is declared
    // before it in OrderBook.h precisely so this read is well-defined — so it
    // holds every order the pool can hand out with room to spare (50% load
    // factor) and can never rehash during matching. It used to be pinned at a
    // fixed 200,000 while orderPoolCapacity was a caller-supplied parameter
    // with no upper bound: any caller asking for a bigger pool got a frozen map
    // it could overflow, which is a stop-the-world rehash — an allocation on
    // the matching thread, and reallocated storage under any concurrent reader.
    // The invariant was stated in a comment and enforced nowhere. Deriving one
    // from the other makes it true by construction, and keeps it true now that
    // the pool size is config-driven: there is no second knob to get wrong.
    // The freeze below then catches a future sizing regression instead of
    // silently paying for it on the hot path.
    orderLookup_.disallowRehash();

    // P3-8: per-symbol pool-utilization gauge. The label is embedded in the
    // metric name so each book gets its own series in the simple registry.
    poolGauge_ = &MetricsRegistry::instance().gauge(
        "order_pool_utilization_percent{symbol=\"" + std::to_string(symbolId) + "\"}",
        "Order pool utilization percent (in-use / capacity) for this symbol's book");
}

void OrderBook::updatePoolUtilization(size_t inUse, size_t cap) {
    if (cap == 0) return;
    if (poolGauge_) poolGauge_->set(static_cast<int64_t>((inUse * 100) / cap));

    int band = 0;
    if (inUse >= cap)                 band = 3;   // 100% — exhausted (kill-switch-like)
    else if (inUse * 100 >= cap * 95) band = 2;   // >= 95% — reject new orders
    else if (inUse * 100 >= cap * 80) band = 1;   // >= 80% — warn
    // Log/alert only when pressure escalates, so a full book does not spam.
    if (band > poolPressureBand_) {
        switch (band) {
        case 1:
            obSink().log(obEvent("order_pool_pressure_warn", LogSeverity::Warn)
                             .kv("symbol", (long long)symbolId_)
                             .kv("in_use", (unsigned long long)inUse)
                             .kv("capacity", (unsigned long long)cap));
            break;
        case 2:
            obSink().log(obEvent("order_pool_rejecting_new", LogSeverity::Warn)
                             .kv("symbol", (long long)symbolId_)
                             .kv("in_use", (unsigned long long)inUse)
                             .kv("capacity", (unsigned long long)cap));
            break;
        case 3:
            // 100%: behave like the kill switch — no new orders + a critical alert.
            obSink().log(obEvent("order_pool_exhausted", LogSeverity::Error)
                             .kv("symbol", (long long)symbolId_)
                             .kv("in_use", (unsigned long long)inUse)
                             .kv("capacity", (unsigned long long)cap));
            break;
        default:
            break;
        }
    }
    poolPressureBand_ = band;
}

// ─── Notifications ───────────────────────────────────────────────────────────

void OrderBook::notifyOrderUpdate(OrderId orderId, OrderStatus status, Quantity filledQty,
                                   Quantity remainingQty, Price lastFillPrice, RejectReason reason) {
#ifndef OB_LEAN_MODE
    if (muted_) return;
    // No real listener wired (the flag is set by setEventListener /
    // setEngineListener): no update, no clock read, no dispatch (PERF-9). The
    // sequence number is still drawn, so numbering does not depend on whether
    // anyone listens.
    if (!hasTradeListener_) { ++nextSequenceNumber_; return; }
    OrderUpdate u{};
    u.orderId = orderId;
    u.status = status;
    u.filledQty = filledQty;
    u.remainingQty = remainingQty;
    u.lastFillPrice = lastFillPrice;
    u.rejectReason = reason;
    u.timestamp = nowNs();
    u.sequenceNumber = nextSequenceNumber_++;
    listener_->onOrderUpdate(u);
    engineListener_->onOrderUpdate(u);
#else
    (void)orderId; (void)status; (void)filledQty; (void)remainingQty; (void)lastFillPrice; (void)reason;
#endif
}

void OrderBook::notifyMarketData(MarketDataUpdate::Action action, Side side, Price price) {
#ifndef OB_LEAN_MODE
    if (muted_) return;
    // As notifyOrderUpdate: the sequence number is drawn with or without a
    // listener (PERF-9). It used to be drawn only with one, so a book's trade
    // sequence numbers depended on whether a feed was attached.
    if (!hasTradeListener_) { ++nextSequenceNumber_; return; }

    MarketDataUpdate update{};
    update.action = action;
    update.side = side;
    update.timestamp = nowNs();
    update.sequenceNumber = nextSequenceNumber_++;
    update.level.price = price;
    // The level's totals are maintained by OrderList on every change, so this
    // is O(1). It used to walk every order at the price, which made each add,
    // fill and cancel O(level depth) whenever a listener was attached — and
    // the shipped binary always attaches one (PERF-1).
    const auto& book = (side == Side::Buy) ? bids_ : asks_;
    if (const OrderList* list = book.at(price)) {
        update.level.totalQuantity = list->visibleQty();
        update.level.orderCount = list->visibleCount();
    }
    listener_->onMarketData(update);
#else
    (void)action; (void)side; (void)price;
#endif
}

void OrderBook::notifyBookVisible(BookVisibleUpdate::Action action, OrderId orderId,
                                  Side side, Price price, Quantity quantity) {
#ifndef OB_LEAN_MODE
    if (muted_) return;
    // As notifyOrderUpdate: nothing built and no clock read without a
    // listener, but the sequence number is drawn either way (PERF-9).
    if (!hasTradeListener_) { ++nextSequenceNumber_; return; }

    BookVisibleUpdate update{};
    update.action = action;
    update.orderId = orderId;
    update.side = side;
    update.price = price;
    update.quantity = quantity;
    update.timestamp = nowNs();
    update.sequenceNumber = nextSequenceNumber_++;

    // Public market-data channel: same dispatch shape as notifyMarketData
    // (user listener only). engineListener_ is the internal contingent-order
    // observer and has no interest in the displayed-book projection.
    listener_->onBookVisible(update);
#else
    (void)action; (void)orderId; (void)side; (void)price; (void)quantity;
#endif
}

// ─── Book helpers ────────────────────────────────────────────────────────────

bool OrderBook::canAddToBook(const Order* order) const {
    if (maxDepthPerSide_ == 0) return true;
    const auto& book = (order->side == Side::Buy) ? bids_ : asks_;
    return book.contains(order->price) || book.size() < maxDepthPerSide_;
}

void OrderBook::setPriceRange(Price minPrice, Price maxPrice) {
    std::unique_lock<std::mutex> lock(bookLock_);
    if (!bids_.empty() || !asks_.empty())
        throw std::logic_error("OrderBook::setPriceRange: the book has resting orders");
    bids_.setRange(minPrice, maxPrice);
    asks_.setRange(minPrice, maxPrice);
    priceRangeConfigured_ = true;
}

void OrderBook::ensurePriceRange(Price price) {
    if (!bids_.rangeSet()) {
        // No configured band (setPriceRange): center one on the first price
        // seen. The range is FIXED after this — a rest priced outside
        // [minP, minP + capacity) fails with OutOfPriceRange. There is no
        // re-centering, so one participant's first order picks the band for
        // the session (STP-8); OrderEngine configures it from engine.conf.
        // Saturated: anchored near INT64_MAX, minP + capacity - 1 overflowed.
        Price halfRange = static_cast<Price>(bids_.capacity() / 2);
        const Price highestMin =
            std::numeric_limits<Price>::max() - static_cast<Price>(bids_.capacity()) + 1;
        Price minP = std::min(price - halfRange, highestMin);
        bids_.setRange(minP);
        asks_.setRange(minP);
    }
}

bool OrderBook::addToBook(Order* order) {
    // The iceberg slice is taken HERE and nowhere else on the way into the
    // book (1.5-E2). Every rest path funnels through this function, and each
    // one entering with a fresh slice of min(remainingQty, displayQty) is the
    // rule; leaving it to the callers is how two of them broke it. screenMinQty
    // rested an iceberg unsliced, at ZERO displayed quantity — the second route
    // to the MATCH-1 livelock (494e5ae) — and a repriced iceberg rested with
    // its pre-match slice, more than it held, and the next fill wrapped
    // remainingQty (MATCH-3). Admission rejects displayQty == 0 and a resting
    // order has remainingQty > 0, so the slice is never zero.
    if (order->type == OrderType::Iceberg) [[unlikely]]
        order->visibleQty = std::min(order->remainingQty, order->displayQty);

    // Only a type that rests may be linked into a level. A Market order with
    // minQty rested here as a bid at 0 and later printed at 0 (OTM-2).
    assert((order->type == OrderType::Limit   || order->type == OrderType::PostOnly ||
            order->type == OrderType::Iceberg || order->type == OrderType::Hidden   ||
            order->type == OrderType::LOC     || order->type == OrderType::Pegged) &&
           "addToBook(): a type that does not rest");

    if (!canAddToBook(order)) return false;
    ensurePriceRange(order->price);
    auto& book = (order->side == Side::Buy) ? bids_ : asks_;
    if (!book.insert(order->price, order)) {
        // Price outside FlatPriceMap range — reject explicitly (no silent data loss)
        notifyOrderUpdate(order->id, OrderStatus::Rejected, 0, order->remainingQty,
                          0, RejectReason::OutOfPriceRange);
        return false;
    }
    stpNoteAdded(order);  // now resting: bump this participant's STP occupancy
    // Public display event. Fired HERE rather than beside the callers'
    // Accepted notify because this is the single choke point all eleven add
    // paths funnel through, and it is the first moment the display quantity
    // is final (the iceberg slice is sized by the caller, or by the guard at
    // the top of this function for a caller that did not).
    if (!order->isHidden)
        notifyBookVisible(BookVisibleUpdate::Action::Rest, order->id, order->side,
                          order->price, displayQuantity(*order));
    return true;
}

void OrderBook::removeFromBook(Order* order) {
    // A parked order — Stop / StopLimit / MIT / TrailingStop / Pegged / MOC /
    // LOC, or an auction market order before the uncross — carries a price but
    // was never linked into bids_/asks_, so its next and prev are both null.
    // IntrusiveList::remove reads those pointers to splice: with both null it
    // sets head = null AND tail = null, wiping every genuine order resting at
    // that price. Those orders stay allocated and in orderLookup_ but become
    // unreachable from the book — they can never fill or be cancelled, and
    // their owners are never told. The level is then deactivated as "empty".
    //
    // Cancelling a parked stop whose limit price happens to collide with an
    // active level is enough to trigger it, which is ordinary flow rather than
    // an edge case. stpNoteRemoved already guards on this flag; the book
    // removal has to as well.
    if (!order->inBook) return;
    stpNoteRemoved(order);  // leaving the book: drop STP occupancy
    auto& book = (order->side == Side::Buy) ? bids_ : asks_;
    book.remove(order->price, order);
}

// A resting order's displayed size changed in place: carry it into its level's
// maintained totals (OrderList::restate). A parked order is on no level.
void OrderBook::restateLevel(const Order& order, Quantity displayBefore) {
    if (!order.inBook) return;
    auto& book = (order.side == Side::Buy) ? bids_ : asks_;
    if (OrderList* level = book.at(order.price)) level->restate(order, displayBefore);
}

// ─── Risk & Validation ──────────────────────────────────────────────────────

// Side-aware (STP-9): the projected position is the filled one moved by this
// order, up for a buy and down for a sell. It used to add qty whichever the
// side, so a sell that took a long position back towards flat was refused as
// if it made it longer.
bool OrderBook::checkRiskLimits(ParticipantId participantId, Side side, Price price,
                                Quantity qty) {
    const auto* state = participantRisk_.find(OTRKey(participantId, symbolId_));
    return !state || state->checkOrder(price, qty, side);
}

void OrderBook::setRiskLimits(ParticipantId participantId, const RiskLimits& limits) {
    auto& state = participantRisk_[OTRKey(participantId, symbolId_)];
    state.maxOrderSize = limits.maxOrderSize;
    state.maxOrderNotional = limits.maxOrderNotional;
    state.maxPositionSize = limits.maxPositionSize;
}

// Whether prints from `low` to `high` elect a Stop, StopLimit or MIT. A sell stop
// and a buy MIT trigger at or below their level, so on the lowest print; a buy stop
// and a sell MIT at or above it, so on the highest.
static bool reachesTrigger(OrderType type, Side side, Price stopPrice, Price low, Price high) {
    const bool triggersBelow = (type == OrderType::MIT) == (side == Side::Buy);
    return triggersBelow ? low <= stopPrice : high >= stopPrice;
}

// A buy is valued at the collar, the top of what it can reach; a sell at the
// touch, since the collar only takes it lower. A stop or MIT elects a Market
// order about where the print meets its trigger, so its trigger stands in for the
// touch, unless the last print already reached it: the next order elects it, at
// whatever the market is, so it is worth what a Market order is if that is more. A
// StopLimit keeps its limit wherever it elects. A trailing stop elects a limit
// at its trigger, which starts here, a trail away from the last print, and
// ratchets: a sell's can rise later, and this does not see that (ponytail:
// valued as parked; re-check at election if a venue needs it bounded).
// Called before validation on the engine's path, so garbage fields value at 0.
Price OrderBook::notionalPriceLocked(ParticipantId participantId, Side side, OrderType type,
                                     Price price, Quantity qty, Price stopPrice,
                                     Price stopLimitPrice, Price trailAmount) const {
    const bool isBuy = side == Side::Buy;
    const bool collarOn = marketProtectionPct_ > 0.0;
    switch (type) {
    case OrderType::StopLimit:
        return std::max<Price>(stopLimitPrice, 0);
    case OrderType::Stop:
    case OrderType::MIT: {
        if (stopPrice <= 0) return 0;
        const Price fromTrigger = isBuy && collarOn ? collarAbove(stopPrice) : stopPrice;
        // Not in replay, and never lowered, for the reason given below.
        if (replayMode_ || lastTradePrice_ <= 0 ||
            !reachesTrigger(type, side, stopPrice, lastTradePrice_, lastTradePrice_))
            return fromTrigger;
        return std::max(fromTrigger, notionalPriceLocked(participantId, side, OrderType::Market, 0,
                                                         qty, 0, 0, 0));
    }
    case OrderType::TrailingStop: {
        const Price reference = lastTradePrice_ > 0 ? lastTradePrice_ : price;  // as parked
        if (trailAmount <= 0 || trailAmount >= reference) return 0;
        if (!isBuy) return reference - trailAmount;
        return trailAmount > std::numeric_limits<Price>::max() - reference
                   ? std::numeric_limits<Price>::max() : reference + trailAmount;
    }
    case OrderType::Market:
    case OrderType::MOC: {
        const FlatPriceMap& opposite = isBuy ? asks_ : bids_;
        if (!collarOn || opposite.empty()) {
            // No print yet, so no reference (MR-1): the nearest quote stands in.
            const FlatPriceMap& same = isBuy ? bids_ : asks_;
            const Price reference = referencePrice_ > 0 ? referencePrice_
                                  : !opposite.empty()   ? opposite.bestPrice()
                                  : same.empty()        ? 0 : same.bestPrice();
            // Nothing bounds an uncollared buy but the asks themselves; a sell
            // trades no higher than the best bid. Not in replay, which runs a
            // participant's cap on journaled orders again: one admitted before
            // the book was counted must still be admitted. This only raises the
            // value, so one admitted since is as well.
            if (replayMode_) return reference;
            if (!isBuy) return opposite.empty() ? reference
                                                : std::max(reference, opposite.bestPrice());
            return std::max(reference, buySweepPrice(participantId, type, qty));
        }
        return isBuy ? marketCollar(opposite, true) : opposite.bestPrice();
    }
    default:
        return price;
    }
}

// What the resting asks, hidden size and iceberg reserve included, charge a buy
// of `qty`, per unit and rounded up; what they cannot fill costs nothing. An
// order for a cross pays one price for all of it, so the deepest it needs. The
// buyer's own asks and the expired ones do not fill it, so those behind count.
// The breaker is not a bound: what it stops trades on at the reopening cross.
// ponytail: walks the orders the sweep would, for market buys with no collar.
Price OrderBook::buySweepPrice(ParticipantId participantId, OrderType type, Quantity qty) const {
    if (qty == 0) return 0;
    Quantity need = qty;
    __int128 cost = 0;   // under 2^63 * 2^64
    Price deepest = 0;
    asks_.forEachLevelWhile([&](Price levelPrice, const OrderList& level) {
        for (const Order* o = level.front(); o && need > 0; o = o->next) {
            if (o->participantId == participantId || makerExpired(*o)) continue;
            const Quantity take = std::min(need, o->remainingQty);
            cost += static_cast<__int128>(levelPrice) * take;
            need -= take;
            deepest = levelPrice;
        }
        return need > 0;
    });
    if (type == OrderType::MOC || inAuctionState()) return deepest;
    return static_cast<Price>((cost + qty - 1) / qty);
}

// |px - reference| <= reference * cbThreshold_, in integers: the deviation is
// a whole number of ticks, so it fits under the floor of the product.
OrderBook::PrintBand OrderBook::printBand([[maybe_unused]] Price reference) const {
    constexpr PrintBand kOpen{std::numeric_limits<Price>::min(), std::numeric_limits<Price>::max()};
#ifdef OB_LEAN_MODE
    return kOpen;
#else
    const double half = static_cast<double>(reference) * cbThreshold_;
    if (reference <= 0 || !(half < 1e18)) return kOpen;  // 1e18: a breaker set out of reach
    const Price h = static_cast<Price>(half);
    // The upper edge saturates as collarAbove does: reference + h can pass the
    // largest Price, and wrapping would put the edge below every price.
    const Price top = std::numeric_limits<Price>::max();
    return {reference - h, h > top - reference ? top : reference + h};
#endif
}

// Only from Continuous: the sweeps that ask run only there, and an auction
// state never trips. Evaluated in replay as live: the reference comes only
// from prints, crosses, setReferencePrice and a checkpoint, so replay with
// the same threshold stops the same sweep at the same fill. Logs
// `breaker_trip` (symbol/price/ref/threshold_pct), the compliance and
// monitoring contract, alongside the structured `risk.circuit_breaker`.
void OrderBook::tripBreaker(Price px) {
    if (tradingState_ != TradingState::Continuous) return;
    if (!replayMode_) {
        obSink().log(obEvent("breaker_trip", LogSeverity::Warn)
            .kv("symbol", (long long)symbolId_)
            .kv("price", (long long)px)
            .kv("ref", (long long)referencePrice_)
            .kv("threshold_pct", cbThreshold_));
        obSink().log(logCircuitBreaker(symbolId_, cbThreshold_, referencePrice_, px));
    }
    setTradingStateLocked(TradingState::VolatilityAuction);
}

// qty and riskChecksBypassed are [[maybe_unused]] because OB_LEAN_MODE compiles
// out the risk-limit block that is their only consumer. Without the attribute a
// lean build dies on -Werror,-Wunused-parameter — which it silently did, because
// no CI job ever built USE_LEAN_MODE=ON while README and CapacityPlanning.md
// both quote lean-mode figures.
RejectReason OrderBook::checkAdmission(ParticipantId participantId, Side side,
                                       Price price, [[maybe_unused]] Quantity qty,
                                       OrderType type,
                                       [[maybe_unused]] bool riskChecksBypassed) {
    // Trading state. A replace is a new admission decision, so the same states
    // that refuse new orders refuse a replace.
    if (tradingState_ == TradingState::Halted)    return RejectReason::MarketHalted;
    if (tradingState_ == TradingState::PostClose) return RejectReason::MarketClosed;

    if (const RejectReason r = checkItchFieldWidths(price, qty, /*stopLimitPrice=*/0);
        r != RejectReason::None) [[unlikely]]
        return r;

#ifndef OB_LEAN_MODE
    // Risk limits (maxOrderSize / maxOrderNotional / maxPositionSize). A
    // replace passes its new total, so growing an order and repricing it both
    // face the same caps as a new order of that size.
    if (!riskChecksBypassed && !checkRiskLimits(participantId, side, price, qty))
        return RejectReason::RiskLimitBreached;
#else
    (void)participantId; (void)riskChecksBypassed;
#endif

    const bool priced = (type == OrderType::Limit    || type == OrderType::IOC  ||
                         type == OrderType::FOK      || type == OrderType::PostOnly ||
                         type == OrderType::Iceberg  || type == OrderType::Hidden);

    // Price band (LULD). Same integer-exact form as addOrder's copy.
    if (priced && priceBandPct_ > 0.0 && referencePrice_ > 0) {
        Price half = static_cast<Price>(
            static_cast<double>(referencePrice_) * priceBandPct_);
        if (price < referencePrice_ - half || price > referencePrice_ + half)
            return RejectReason::OutsidePriceBand;
    }

    // Outside the configured band the replace could never rest: it came off
    // the book and was cancelled (STP-8). A LOC released by the closing auction
    // rests like a limit.
    if ((priced || type == OrderType::LOC) && priceRangeConfigured_ && !bids_.inRange(price))
        return RejectReason::OutOfPriceRange;

    // No breaker test on the limit: the breaker tests prints, in the sweep
    // (printBand). A replace's limit used to be refused here while its print
    // was never tested, so a replace to an in-band limit printed 50% away at
    // the resting price (FORMAL-1), and a far passive replace that could not
    // print was refused.

    // PostOnly must never cross. Without this a repriced PostOnly matched as
    // an aggressor, which is the exact inversion of what PostOnly means.
    if (type == OrderType::PostOnly) {
        const bool wouldCross = (side == Side::Buy)
            ? (!asks_.empty() && price >= asks_.bestPrice())
            : (!bids_.empty() && price <= bids_.bestPrice());
        if (wouldCross) return RejectReason::PostOnlyWouldCross;
    }

    return RejectReason::None;
}

bool OrderBook::checkSMP(const Order& incoming, const Order& resting) const {
    // Detect same-participant self-trade. STP mode controls the ACTION
    // (cancel incoming/resting/both) but detection is always on.
    return incoming.participantId == resting.participantId;
}

// What the sweep match() / matchProRata() would FILL for `in` against the book
// as it stands: the quantity the FOK and minQty screens judge (GTDIFF-2). They
// used to add up every crossing order, the participant's own included, but the
// sweep never fills those; it stops at them, so a FOK filled part of its size
// and an IOC filled below its minimum. At each own resting order this makes
// the sweep's decision, from the same checkSMP and SelfTradeProtection::check:
// the default, CancelIncoming and CancelBoth end the sweep there;
// CancelResting removes the order and sweeps on; DecreaseAndCancel shrinks the
// incoming by it, no fill. Price-time takes an iceberg's slice in queue order
// and its reserve after the rest of the level, behind any own order there;
// pro-rata's STP pre-pass settles a level's own orders before it allocates,
// so one that ends the sweep ends it before that level fills anything.
// A Market order (Market+minQty) stops at market protection's collar, as in
// match() and matchProRata(), and every order at the breaker's band, which a
// first print seeds when there is no reference yet.
Quantity OrderBook::sweepFillQty(const Order& in) const {
    const bool isBuy = (in.side == Side::Buy);
    const bool proRata = (matchAlgorithm_ == MatchAlgorithm::ProRata);
    const FlatPriceMap& opposite = isBuy ? asks_ : bids_;
    const bool collared = in.type == OrderType::Market &&
                          marketProtectionPct_ > 0.0 && !opposite.empty();
    const Price collar = collared ? marketCollar(opposite, isBuy) : 0;
    const STPMode stpMode = getSTPMode(in.participantId);
    Quantity need = in.remainingQty, fills = 0;
    PrintBand band = printBand(referencePrice_);
    bool seeded = referencePrice_ != 0;

    // False: the sweep ends at this own order.
    auto passOwn = [&](const Order& own) -> bool {
        switch (SelfTradeProtection::check(in.participantId, own.participantId, stpMode, 0).action) {
        case STPResult::Action::NoSelfTrade:
        case STPResult::Action::CancelIncoming:
        case STPResult::Action::CancelBoth:
            return false;
        case STPResult::Action::CancelResting:
            return true;
        case STPResult::Action::DecreaseResting:
            need -= std::min(need, own.remainingQty);
            return true;
        }
        return false;
    };

    opposite.forEachLevelWhile([&](Price levelPrice, const OrderList& level) -> bool {
        if (in.type != OrderType::Market && (isBuy ? levelPrice > in.price : levelPrice < in.price))
            return false;
        if (collared && (isBuy ? levelPrice > collar : levelPrice < collar)) return false;
        if (!band.admits(levelPrice)) return false;
        Quantity reserve = 0;  // what the level fills after this pass
        if (proRata) {
            for (const Order* o = level.front(); o; o = o->next)
                if (!makerExpired(*o) && checkSMP(in, *o) && !passOwn(*o)) return false;
            for (const Order* o = level.front(); o; o = o->next)
                if (!makerExpired(*o) && !checkSMP(in, *o)) reserve += o->remainingQty;
        } else {
            for (const Order* o = level.front(); o && need > 0; o = o->next) {
                if (makerExpired(*o)) continue;   // the sweep cancels it (THR-10)
                if (checkSMP(in, *o)) {
                    if (!passOwn(*o)) return false;
                    continue;
                }
                const Quantity slice = (o->type == OrderType::Iceberg) ? o->visibleQty : o->remainingQty;
                const Quantity take = std::min(need, slice);
                fills += take;
                need -= take;
                reserve += o->remainingQty - slice;
            }
        }
        const Quantity take = std::min(need, reserve);
        fills += take;
        need -= take;
        if (!seeded && fills > 0) {
            band = printBand(levelPrice);
            seeded = true;
        }
        return need > 0;
    });
    return fills;
}

// ─── addOrder ────────────────────────────────────────────────────────────────

static constexpr size_t kMaxExpiryBatch = 4096;   // orders one sweep pass expires

// ─── addOrder: admission / allocation / park / finalize steps ────────────────
//
// addOrder takes bookLock_ ONCE at the top and then runs a sequence of guards
// before matching. Every helper in this section is one step of that sequence,
// so they all share a single precondition: bookLock_ is ALREADY HELD by the
// caller. bookLock_ is a plain std::mutex and is NOT recursive — a helper that
// re-takes it deadlocks on the spot. They are defined here, in the same TU and
// immediately above their only call site, so the compiler folds them straight
// back into the hot path they were split out of.
//
// Two signalling conventions, chosen to preserve addOrder's early-return shape
// exactly rather than to flatten it into nested conditionals or flags:
//   * admit* / validate* / screen* -> std::optional<...>: nullopt means
//     "passed, keep going"; a value means "addOrder returns this, now".
//   * park*                        -> std::optional<AddOrderResult>: nullopt
//     means "this order type is not handled here, keep going"; a value is the
//     finished result (an OrderId for a parked order, or a reject reason).

// The reject tail shared by every admission failure that counts against the
// participant: bump the reject counter (full mode only), publish the Rejected
// update, hand the reason back so the caller can `return` it.
// Precondition: bookLock_ held.
RejectReason OrderBook::rejectOrder(OrderId orderId,
                                    [[maybe_unused]] ParticipantId participantId,
                                    Quantity qty, RejectReason reason) {
#ifndef OB_LEAN_MODE
    participantRisk_[OTRKey(participantId, symbolId_)].rejectedOrders++;
#endif
    notifyOrderUpdate(orderId, OrderStatus::Rejected, 0, qty, 0, reason);
    return reason;
}

// --- Trading-state admission ---  Precondition: bookLock_ held.
std::optional<RejectReason> OrderBook::admitForTradingState(OrderId orderId,
                                                            ParticipantId participantId,
                                                            Quantity qty, OrderType type) {
    // Halted: regulator/auto halt; reject new orders, cancels still flow
    // through cancelOrder() which has no state gate.
    if (tradingState_ == TradingState::Halted) [[unlikely]]
        return rejectOrder(orderId, participantId, qty, RejectReason::MarketHalted);

    // PostClose: scheduled session end. Same effect as Halted but a
    // different reject reason for client clarity.
    if (tradingState_ == TradingState::PostClose) [[unlikely]]
        return rejectOrder(orderId, participantId, qty, RejectReason::MarketClosed);

    // PreOpen / AuctionOpen / AuctionClose: orders accumulate without
    // continuous matching. IOC/FOK are still rejected — they require
    // immediate fills, which are unavailable until the uncross runs.
    // Market orders ARE accepted here: they get parked in
    // auctionMarketOrders_ and participate in the uncross at the
    // discovered price (see parkNonMatchingOrder + uncross()).
    if (tradingState_ == TradingState::PreOpen           ||
        tradingState_ == TradingState::AuctionOpen       ||
        tradingState_ == TradingState::AuctionClose      ||
        tradingState_ == TradingState::VolatilityAuction) [[unlikely]] {
        if (type == OrderType::IOC || type == OrderType::FOK)
            return rejectOrder(orderId, participantId, qty,
                               RejectReason::OrderTypeNotAllowedInState);
    }
    return std::nullopt;
}

// MD-8: the widths ITCH's price and shares fields can carry (see
// setItchFieldLimits). A negative price wraps as unsigned, so one compare
// covers both ends.
RejectReason OrderBook::checkItchFieldWidths(Price price, Quantity qty,
                                             Price stopLimitPrice) const {
    if (!itchFieldLimits_ || replayMode_) return RejectReason::None;
    constexpr uint64_t kMax = std::numeric_limits<uint32_t>::max();
    if (qty > kMax) return RejectReason::InvalidQuantity;
    if (static_cast<uint64_t>(price) > kMax || static_cast<uint64_t>(stopLimitPrice) > kMax)
        return RejectReason::InvalidPrice;
    return RejectReason::None;
}

// The types whose price (a StopLimit's stopLimitPrice) is the limit they trade
// and rest at.
static bool limitPriced(OrderType t) {
    return t == OrderType::Limit   || t == OrderType::IOC      || t == OrderType::FOK    ||
           t == OrderType::PostOnly || t == OrderType::Iceberg || t == OrderType::Hidden ||
           t == OrderType::LOC     || t == OrderType::StopLimit;
}

// --- Input validation + duplicate orderId ---  Precondition: bookLock_ held.
// `displayQty` is in/out: an Iceberg's display size is clamped here, at exactly
// the point the original inline block clamped it, and the clamped value is what
// the caller goes on to store on the Order.
std::optional<RejectReason> OrderBook::validateOrderRequest(OrderId orderId,
                                                            ParticipantId participantId,
                                                            Price price, Quantity qty,
                                                            OrderType type,
                                                            Quantity& displayQty,
                                                            Price stopLimitPrice,
                                                            Price stopPrice,
                                                            Price trailAmount) {
    if (qty == 0) [[unlikely]]
        return rejectOrder(orderId, participantId, qty, RejectReason::InvalidQuantity);

    if (const RejectReason r = checkItchFieldWidths(price, qty, stopLimitPrice);
        r != RejectReason::None) [[unlikely]]
        return rejectOrder(orderId, participantId, qty, r);

    // An Iceberg with displayQty == 0 rests with visibleQty == 0. match() then
    // computes available == 0 -> fillQty == 0, emits a zero-quantity trade, and
    // the refresh branch re-slices min(remainingQty, 0) == 0 — so
    // `while (incoming->remainingQty > 0)` never terminates and the matching
    // thread livelocks on a single malformed order. A display of 1 on a huge
    // total is the bounded version of the same thing: one aggressor, a trade
    // and a refresh per share under the lock (MATCH-19). Both are refused by
    // the floor of ceil(qty / kMaxIcebergSlices), which is at least 1.
    // displayQty > qty is merely nonsensical rather than fatal (every use site
    // already takes min(remainingQty, displayQty)); clamp it so the stored
    // field satisfies displayQty <= initialQty like every other path assumes.
    if (type == OrderType::Iceberg) [[unlikely]] {
        if (displayQty < minIcebergDisplay(qty))
            return rejectOrder(orderId, participantId, qty, RejectReason::InvalidDisplayQty);
        if (displayQty > qty) displayQty = qty;
    }

    // Stop and MIT elect a Market order and StopLimit a Limit at stopLimitPrice,
    // so `price` is no limit for any trigger type (OTM-4: an elected Stop was a
    // Limit at `price`, so a stop-market at 0 rested at 0). Their trigger
    // fields are checked instead: a trigger <= 0 never fires or fires on any
    // print, and a trail outside (0, reference) puts a trailing stop's trigger,
    // which is also its elected limit, at or below 0.
    if (type != OrderType::Market && type != OrderType::MOC && price <= 0
                 && type != OrderType::Stop && type != OrderType::StopLimit
                 && type != OrderType::TrailingStop && type != OrderType::MIT) [[unlikely]]
        return rejectOrder(orderId, participantId, qty, RejectReason::InvalidPrice);
    if ((type == OrderType::Stop || type == OrderType::StopLimit || type == OrderType::MIT)
        && stopPrice <= 0) [[unlikely]]
        return rejectOrder(orderId, participantId, qty, RejectReason::InvalidPrice);
    if (type == OrderType::StopLimit && stopLimitPrice <= 0) [[unlikely]]
        return rejectOrder(orderId, participantId, qty, RejectReason::InvalidPrice);
    if (type == OrderType::TrailingStop) [[unlikely]] {
        const Price reference = lastTradePrice_ > 0 ? lastTradePrice_ : price;  // as parked
        if (trailAmount <= 0 || trailAmount >= reference)
            return rejectOrder(orderId, participantId, qty, RejectReason::InvalidPrice);
    }

    // A limit outside the configured band is refused here, before the ack.
    // Left to addToBook it was Accepted, matched, then Rejected and Cancelled
    // (STP-8). A trailing stop's limit moves with its trigger, so addToBook
    // stays the backstop for it, and for an anchored (unconfigured) band.
    if (priceRangeConfigured_ && limitPriced(type)) [[unlikely]] {
        const Price limit = type == OrderType::StopLimit ? stopLimitPrice : price;
        if (!bids_.inRange(limit))
            return rejectOrder(orderId, participantId, qty, RejectReason::OutOfPriceRange);
    }

    // --- Duplicate orderId check ---
    // FlatHashMap::insert silently overwrites on duplicate key, which
    // would orphan the prior order in its price-level list and pool.
    // Reject explicitly so the duplicate is observable to the client
    // and no resources leak.
    if (orderLookup_.find(orderId) != nullptr) [[unlikely]]
        return rejectOrder(orderId, participantId, qty, RejectReason::DuplicateOrderId);

    return std::nullopt;
}

// --- P3-8: order-pool pressure, controlled degradation ---
// Measure utilization and shed NEW orders before the pool is fully
// exhausted, so the book keeps serving cancels/matches for resting orders.
// 80% warns, >= 95% rejects with PoolCapacityExceeded, 100% additionally
// raises a critical (kill-switch-like) alert. Never crashes, never drops
// silently — the client always gets an explicit reject.
// Precondition: bookLock_ held.
std::optional<RejectReason> OrderBook::admitPoolPressure(OrderId orderId,
                                                         ParticipantId participantId,
                                                         Quantity qty) {
    const size_t poolCap = orderPool_.capacity();
    const size_t poolInUseNow = poolCap - orderPool_.available();
    updatePoolUtilization(poolInUseNow, poolCap);
    if (poolCap > 0 && poolInUseNow * 100 >= poolCap * 95) [[unlikely]] {
        ++poolRejects_;
        return rejectOrder(orderId, participantId, qty, RejectReason::PoolCapacityExceeded);
    }
    return std::nullopt;
}

// --- Price band (LULD) admission filter ---
// Rejects orders priced outside [ref*(1-pct), ref*(1+pct)] when a band
// is configured and a reference price has been established. It rejects the
// individual order and lets subsequent in-band orders continue trading.
// Skipped on order types without a meaningful limit
// price (Market / Stop families / Pegged).
// Precondition: bookLock_ held.
std::optional<RejectReason> OrderBook::admitPriceBand(OrderId orderId,
                                                      ParticipantId participantId,
                                                      Price price, Quantity qty,
                                                      OrderType type) {
    // No reference until the first print, cross or setReferencePrice: an
    // order is not a price. Seeded from the first priced order, a rejected
    // 1-lot FOK at 0.0001 set it and the first honest trade tripped (MR-1).
    if (priceBandPct_ > 0.0 && referencePrice_ > 0 &&
        (type == OrderType::Limit  || type == OrderType::IOC ||
         type == OrderType::FOK    || type == OrderType::PostOnly ||
         type == OrderType::Iceberg || type == OrderType::Hidden)) {
        // Use integer math against an absolute deviation rather than
        // floating-point ratio to keep the check exact at the tick grid
        // and stable under hot-loop reordering.
        Price half = static_cast<Price>(
            static_cast<double>(referencePrice_) * priceBandPct_);
        Price lo = referencePrice_ - half;
        Price hi = referencePrice_ + half;
        if (price < lo || price > hi)
            return rejectOrder(orderId, participantId, qty, RejectReason::OutsidePriceBand);
    }
    return std::nullopt;
}

// --- Post-Only: reject if would cross the spread ---  Precondition: bookLock_ held.
std::optional<RejectReason> OrderBook::admitPostOnly(OrderId orderId, ParticipantId participantId,
                                                     Side side, Price price, Quantity qty,
                                                     OrderType type) {
    if (type == OrderType::PostOnly) [[unlikely]] {
        bool wouldCross = false;
        if (side == Side::Buy)
            wouldCross = !asks_.empty() && price >= asks_.bestPrice();
        else
            wouldCross = !bids_.empty() && price <= bids_.bestPrice();

        if (wouldCross)
            return rejectOrder(orderId, participantId, qty, RejectReason::PostOnlyWouldCross);
    }
    return std::nullopt;
}

// --- Parked-list capacity ---  Precondition: bookLock_ held.
// H6 (AUCT-6): every parked list is a fixed 16384-slot FixedVector, and no
// call site looked at push_back's "full" result. Order 16385 was allocated,
// ACKED and put in orderLookup_, then belonged to no list: it never traded,
// was never cancelled and was never reported again. Refuse it here, before
// allocateAndRegisterOrder acks it. The park sites below then cannot fail.
std::optional<RejectReason> OrderBook::admitParkCapacity(OrderId orderId,
                                                         ParticipantId participantId,
                                                         Quantity qty, OrderType type) {
    const bool closing = tradingState_ == TradingState::AuctionClose;
    bool full = false;
    switch (type) {
        case OrderType::MOC:
            full = closing ? auctionMarketOrders_.full() : onCloseOrders_.full();
            break;
        case OrderType::LOC:
            full = closing ? locActiveIds_.full() : onCloseOrders_.full();
            break;
        case OrderType::Market:
            full = inAuctionState() && auctionMarketOrders_.full();
            break;
        case OrderType::Stop:
        case OrderType::StopLimit:
        case OrderType::MIT:
            full = stopOrders_.full();
            break;
        case OrderType::TrailingStop:
            full = trailingStopOrders_.full();
            break;
        case OrderType::Pegged:
            full = peggedOrders_.full();
            break;
        default:
            break;
    }
    if (full) [[unlikely]]
        return rejectOrder(orderId, participantId, qty, RejectReason::CapacityExhausted);
    return std::nullopt;
}

// --- Allocate order from pool + register for O(1) lookup ---
// Shared by the MOC/LOC park path and the main path: both allocated through the
// same fault-injection point, filled the SAME fields in the SAME order, inserted
// into orderLookup_, published Accepted and audit-logged it. Returns nullptr
// when the pool is exhausted; both callers then reject with CapacityExhausted.
//
// Fault injection: simulate pool exhaustion. The natural path (allocate 200k
// orders) is too slow for a unit test; this point exercises the
// CapacityExhausted reject path deterministically.
//
// The parameter list mirrors addOrder's own, in the same order, so the main
// call site reads as a straight forward and the MOC/LOC one as the same list
// with the fields that only mean something to a live book order zeroed.
// Precondition: bookLock_ held.
Order* OrderBook::allocateAndRegisterOrder(OrderId orderId, ParticipantId participantId,
                                           Side side, Price price, Quantity qty, OrderType type,
                                           Price stopPrice, Quantity displayQty,
                                           TimeInForce tif, uint64_t expiryTime,
                                           Price stopLimitPrice, PegType pegType,
                                           Price pegOffset, Price trailAmount,
                                           Quantity minQty, bool hidden) {
    Order* order = FaultInjector::instance().shouldFail("pool.allocate.fail")
                       ? nullptr : orderPool_.allocate();
    if (!order) [[unlikely]] return nullptr;

    order->id = orderId;
    order->inBook = false;  // pool reuse hands back raw memory — start clean
    order->participantId = participantId;
    order->side = side;
    order->price = price;
    order->initialQty = qty;
    order->remainingQty = qty;
    order->cumQty = 0;
    order->type = type;
    order->status = OrderStatus::Accepted;
    order->timeInForce = tif;
    order->expiryTime = expiryTime;
    order->stopPrice = stopPrice;
    order->stopLimitPrice = stopLimitPrice;
    order->displayQty = displayQty;
    order->visibleQty = 0;
    order->pegType = pegType;
    order->pegOffset = pegOffset;
    order->trailAmount = trailAmount;
    order->trailRefPrice = 0;
    order->minQty = minQty;
    order->isHidden = hidden || (type == OrderType::Hidden);
    order->isStopTriggered = false;
    order->symbolId = symbolId_;
    order->arrivalSeq = nextArrival_++;
    order->next = nullptr;
    order->prev = nullptr;
    if (expiryTime != 0 && expiryTime < earliestExpiry_ &&
        (tif == TimeInForce::GTD || tif == TimeInForce::DAY)) [[unlikely]]
        earliestExpiry_ = expiryTime;

    orderLookup_.insert(orderId, order);
    return order;
}

// Precondition: bookLock_ held. Told once the order's record stands, not when
// it is allocated: the expiries recorded ahead of that record (recordFirst)
// are told first, live as in replay, so an owner's reports keep one order.
void OrderBook::announceAccepted(const Order& order) {
    notifyOrderUpdate(order.id, OrderStatus::Accepted, 0, order.initialQty);
    if (obSinkActive())
        obSink().log(logOrderAccepted(order.id, symbolId_, order.participantId, order.price,
                                      order.initialQty));
}

// --- MOC/LOC: park or release immediately ---
// MOC (Market-on-Close) and LOC (Limit-on-Close) only execute during the
// AuctionClose uncross. In every other state they are parked in
// onCloseOrders_. When the book transitions to AuctionClose,
// releaseOnCloseOrders() moves them to the appropriate structures.
// Any LOC remaining unfilled after uncross() is cancelled by cancelLocOrders().
//
// nullopt => not an on-close order, addOrder carries on to the main path.
// Precondition: bookLock_ held.
std::optional<AddOrderResult> OrderBook::parkOnCloseOrder(OrderId orderId,
                                                          ParticipantId participantId, Side side,
                                                          Price price, Quantity qty, OrderType type,
                                                          TimeInForce tif, uint64_t expiryTime,
                                                          RecordFn record) {
    if (type != OrderType::MOC && type != OrderType::LOC) return std::nullopt;

    // price is only meaningful for LOC; everything a resting/triggering order
    // would need is zeroed.
    Order* order = allocateAndRegisterOrder(orderId, participantId, side, price, qty, type,
                                            /*stopPrice*/ 0, /*displayQty*/ 0, tif, expiryTime,
                                            /*stopLimitPrice*/ 0, PegType::None, /*pegOffset*/ 0,
                                            /*trailAmount*/ 0, /*minQty*/ 0, /*hidden*/ false);
    if (!order) [[unlikely]]
        return AddOrderResult{rejectOrder(orderId, participantId, qty,
                                          RejectReason::CapacityExhausted)};
    if (!recordAdmitted(order, qty, record)) [[unlikely]]
        return AddOrderResult{RejectReason::JournalHalted};
    announceAccepted(*order);

    // Each push has a slot: admitParkCapacity checked before the ack.
    if (tradingState_ == TradingState::AuctionClose) {
        if (type == OrderType::MOC) {
            (void)auctionMarketOrders_.push_back(order);
        } else {
            if (!addToBook(order)) {
                orderLookup_.erase(orderId);
                orderPool_.deallocate(order);
                return AddOrderResult{RejectReason::CapacityExhausted};
            }
            (void)locActiveIds_.push_back(orderId);
        }
    } else {
        (void)onCloseOrders_.push_back(order);
    }
    return AddOrderResult{orderId};
}

// ─── Pegged orders (1.6-F4, STP-13) ── Precondition: bookLock_ held. ─────────
// A peg rests at a computed price and never trades on placement or reprice.
// Unchecked, that rested a PrimaryPeg buy +30000 above the ask; a PrimaryPeg
// that saw itself as the best bid climbed one offset per later order; a MidPeg
// that counted itself in the mid drifted. All three were crossed books.

// The best price on `side` among orders that are not pegged, 0 if none: a
// peg's reference, which no peg, itself included, can move.
// ponytail: walks past the pegs resting at the touch, O(those pegs); a
// best-non-peg tracker per side if pegs ever crowd the touch.
Price OrderBook::bestNonPegPrice(Side side) const {
    Price best = 0;
    (side == Side::Buy ? bids_ : asks_).forEachLevelWhile([&](Price p, const OrderList& level) {
        for (const Order* o = level.front(); o; o = o->next)
            if (o->type != OrderType::Pegged) { best = p; return false; }
        return true;
    });
    return best;
}

// Where the peg's instruction puts it: reference + offset, or `fallback` while
// there is no reference. The mid rounds toward the peg's own side, so a sell
// MidPeg on a one-unit spread lands on the ask, not on the bid.
Price OrderBook::pegPrice(Side side, Price fallback, PegType pegType, Price pegOffset) const {
    const Price bid = bestNonPegPrice(Side::Buy), ask = bestNonPegPrice(Side::Sell);
    if (pegType == PegType::MidPeg) {
        if (bid > 0 && ask > 0) return bid + (ask - bid + (side == Side::Sell ? 1 : 0)) / 2 + pegOffset;
    } else if (pegType == PegType::PrimaryPeg) {
        const Price ref = (side == Side::Buy) ? bid : ask;
        if (ref > 0) return ref + pegOffset;
    }
    return fallback;
}

// `price`, or one unit behind the opposite touch if it reaches it. The
// opposite side never holds this peg, so it is the touch the peg must not
// cross.
Price OrderBook::behindOppositeTouch(Side side, Price price) const {
    if (side == Side::Buy)
        return (!asks_.empty() && price >= asks_.bestPrice()) ? asks_.bestPrice() - 1 : price;
    return (!bids_.empty() && price <= bids_.bestPrice()) ? bids_.bestPrice() + 1 : price;
}

// Admission: a peg that would enter at or through the opposite touch is
// refused, not clamped — the client named a price the book will not give it.
// The offset bound keeps reference + offset far from overflow.
std::optional<RejectReason> OrderBook::admitPeg(OrderId orderId, ParticipantId participantId,
                                                Side side, Price price, Quantity qty,
                                                PegType pegType, Price pegOffset) {
    constexpr Price kMaxPegOffset = std::numeric_limits<uint32_t>::max();
    const Price at = (pegOffset > kMaxPegOffset || pegOffset < -kMaxPegOffset)
                     ? 0 : pegPrice(side, price, pegType, pegOffset);
    if (at <= 0 || behindOppositeTouch(side, at) != at)
        return rejectOrder(orderId, participantId, qty, RejectReason::InvalidPrice);
    return std::nullopt;
}

// --- Pegged: compute price from reference and rest ---
// Both exits in the original returned orderId, so this returns void and the
// caller does. A rest that cannot be placed (out of price range / depth) is torn
// down here rather than left marked Accepted but dangling in orderLookup_ and
// peggedOrders_ without resting.
void OrderBook::restPeggedOrder(Order* order, OrderId orderId, Side side, Price price,
                                Quantity qty, PegType pegType, Price pegOffset) {
    order->price = behindOppositeTouch(side, pegPrice(side, price, pegType, pegOffset));
    (void)peggedOrders_.push_back(order);  // slot checked by admitParkCapacity
    if (!addToBook(order)) {
        notifyOrderUpdate(orderId, OrderStatus::Cancelled, 0, qty);
        untrackOrder(order);
        orderLookup_.erase(orderId);
        orderPool_.deallocate(order);
        return;
    }
    if (!order->isHidden)
        notifyMarketData(MarketDataUpdate::Action::Add, side, order->price);
}

// --- Order types that never match on arrival: park them and we are done ---
// Auction Market park, Stop/StopLimit/MIT park, TrailingStop park, Pegged rest.
// nullopt => this order goes on to match; a value => addOrder returns it.
// Precondition: bookLock_ held.
std::optional<OrderId> OrderBook::parkNonMatchingOrder(Order* order, OrderId orderId, Side side,
                                                       Price price, Quantity qty, OrderType type,
                                                       PegType pegType, Price pegOffset,
                                                       Price trailAmount) {
    // A Market order in an auction state has no limit price; it cannot
    // rest in the FlatPriceMap and must not match continuously (we are
    // accumulating, not matching). Hold it in auctionMarketOrders_;
    // uncross() folds these into volume discovery and inserts them at
    // the discovered price for execution. Any unfilled remainder is
    // cancelled at the end of uncross.
    if (type == OrderType::Market &&
        (tradingState_ == TradingState::PreOpen           ||
         tradingState_ == TradingState::AuctionOpen       ||
         tradingState_ == TradingState::AuctionClose      ||
         tradingState_ == TradingState::VolatilityAuction)) [[unlikely]] {
        (void)auctionMarketOrders_.push_back(order);  // slot checked by admitParkCapacity
        return orderId;
    }

    // --- Stop / StopLimit: park until triggered ---
    if (type == OrderType::Stop || type == OrderType::StopLimit
        || type == OrderType::MIT) [[unlikely]] {
        (void)stopOrders_.push_back(order);  // slot checked by admitParkCapacity
        return orderId;
    }

    // --- Trailing Stop: park and initialize reference ---
    if (type == OrderType::TrailingStop) [[unlikely]] {
        if (side == Side::Buy) {
            order->trailRefPrice = lastTradePrice_ > 0 ? lastTradePrice_ : price;
            order->stopPrice = order->trailRefPrice + trailAmount;
        } else {
            order->trailRefPrice = lastTradePrice_ > 0 ? lastTradePrice_ : price;
            // Floor at 0: a trail wider than the reference would otherwise make
            // the stop price negative (nonsensical; UB for pathological inputs).
            order->stopPrice = (trailAmount <= order->trailRefPrice)
                               ? order->trailRefPrice - trailAmount : 0;
        }
        (void)trailingStopOrders_.push_back(order);  // slot checked by admitParkCapacity
        return orderId;
    }

    if (type == OrderType::Pegged) [[unlikely]] {
        restPeggedOrder(order, orderId, side, price, qty, pegType, pegOffset);
        return orderId;
    }

    return std::nullopt;
}

// --- FOK: require full liquidity ---  Precondition: bookLock_ held.
std::optional<RejectReason> OrderBook::screenFOK(Order* order, OrderId orderId,
                                                 Quantity qty, OrderType type) {
    if (type == OrderType::FOK) [[unlikely]] {
        if (sweepFillQty(*order) < qty) {
            announceAccepted(*order);   // as it always was, then refused
            orderLookup_.erase(orderId);
            orderPool_.deallocate(order);
            notifyOrderUpdate(orderId, OrderStatus::Rejected, 0, qty, 0, RejectReason::FOKInsufficientLiquidity);
            return RejectReason::FOKInsufficientLiquidity;
        }
    }
    return std::nullopt;
}

// --- Min quantity check ---  Precondition: bookLock_ held.
// nullopt => the order goes on to match. A value => the order was finalized
// here (cancelled, or rested without matching) and addOrder returns it.
std::optional<OrderId> OrderBook::screenMinQty(Order* order, OrderId orderId, Quantity qty,
                                               OrderType type, Quantity minQty) {
    // Not in an auction state: nothing executes until the uncross, where a
    // crossing order is how the auction accumulates, so a crossing minQty
    // order joins it rather than being cancelled for "locking" a book that is
    // allowed to cross (OTM-11). The uncross applies it (minQtyShortInCross).
    // Market + minQty is IOC + minQty (OTM-2): sweepFillQty lets it reach
    // every level, and it never rests.
    if (minQty > 0 && type != OrderType::FOK && !inAuctionState()) [[unlikely]] {
        if (sweepFillQty(*order) < minQty) {
            // Rule 9.5: the minimum is on the order's first execution, so an
            // order whose arrival cannot meet it does not trade and does not
            // rest, whatever its type. A non-crossing limit used to rest and
            // wait; matching never reads minQty, so its first execution, as a
            // maker, was whatever the next aggressor brought: 1 lot of a
            // minimum of 50 (MR-5). A crossing one could not wait either: it
            // would have locked the book (H3).
            untrackOrder(order);
            orderLookup_.erase(orderId);
            orderPool_.deallocate(order);
            notifyOrderUpdate(orderId, OrderStatus::Cancelled, 0, qty);
            return orderId;
        }
    }
    return std::nullopt;
}

// --- Post-match: handle remaining quantity ---  Precondition: bookLock_ held.
// The caller MUST have run finalizeIfStpCancelled() first: an order STP
// stopped must report CancelledBySTP, not rest or report a fill.
void OrderBook::finalizeRemainingQty(Order* order, OrderId orderId, Side side, Price price,
                                     OrderType type, Quantity cumBefore) {
    if (order->remainingQty > 0) [[likely]] {
        // The breaker stopped a market order's sweep: what is left waits for
        // the reopening cross, as a market order arriving in the auction does.
        // A limit rests below as an arrival would; an IOC or FOK is cancelled.
        if (type == OrderType::Market && tradingState_ == TradingState::VolatilityAuction &&
            auctionMarketOrders_.push_back(order)) [[unlikely]] {
            order->status = order->cumQty > 0 ? OrderStatus::PartiallyFilled : OrderStatus::Accepted;
            if (order->cumQty > cumBefore)
                notifyOrderUpdate(orderId, OrderStatus::PartiallyFilled, order->cumQty,
                                  order->remainingQty, lastTradePrice_);
            return;
        }
        if (type == OrderType::IOC || type == OrderType::FOK || type == OrderType::Market) [[unlikely]] {
            // Cancelled even after fills: the remainder is gone, so the status
            // is terminal and filledQty carries what executed. PartiallyFilled
            // with nothing left said "still working" and closed nothing
            // downstream (GTDIFF-4).
            notifyOrderUpdate(orderId, OrderStatus::Cancelled, order->cumQty, 0);
            untrackOrder(order);
            orderLookup_.erase(orderId);
            orderPool_.deallocate(order);
        } else {
            // Rest in book (Limit, PostOnly, Hidden, Iceberg; addToBook slices)
            if (!addToBook(order)) {
                // Depth limit or price range exceeded — cancel the order
                notifyOrderUpdate(orderId, OrderStatus::Cancelled, order->cumQty, 0);
                untrackOrder(order);
                orderLookup_.erase(orderId);
                orderPool_.deallocate(order);
            } else {
                order->status = (order->cumQty > 0)
                                ? OrderStatus::PartiallyFilled : OrderStatus::Accepted;
                // It traded on the way in and rests: tell its owner, as a
                // maker's fill would. Silent, an OCO leg that traded on a
                // replace or a stop election never won its group (GTS-4).
                if (order->cumQty > cumBefore)
                    notifyOrderUpdate(orderId, OrderStatus::PartiallyFilled, order->cumQty,
                                      order->remainingQty, lastTradePrice_);
                if (!order->isHidden)
                    notifyMarketData(MarketDataUpdate::Action::Add, side, price);
            }
        }
    } else {
        order->status = OrderStatus::Filled;
        notifyOrderUpdate(orderId, OrderStatus::Filled, order->cumQty, 0, lastTradePrice_);
        orderLookup_.erase(orderId);
        orderPool_.deallocate(order);
    }
}

// Precondition: bookLock_ held; `order` passed every refusal and is in the
// lookup. As screenFOK's refusal: out of the lookup, back to the pool, told.
bool OrderBook::recordAdmitted(Order* order, Quantity qty, RecordFn record) {
    if (recordFirst(record, order->id)) return true;
    const OrderId id = order->id;
    orderLookup_.erase(id);
    orderPool_.deallocate(order);
    notifyOrderUpdate(id, OrderStatus::Rejected, 0, qty, 0, RejectReason::JournalHalted);
    return false;
}

// Precondition: bookLock_ held. False: the journal refused a cancel.
bool OrderBook::expireBeforeRecord(OrderId self) {
    if (earliestExpiry_ == UINT64_MAX) [[likely]] return true;
    if (sweepNow_ == 0) sweepNow_ = expiryClockNow();
    if (sweepNow_ < earliestExpiry_) return true;
    bool refused = false;
    while (expireDueLocked(sweepNow_, onLazyExpire_, refused, self) == kMaxExpiryBatch &&
           !refused) {}
    return !refused;
}

// Precondition: bookLock_ held. See the declaration.
bool OrderBook::recordFirst(RecordFn record, OrderId self) {
    if (!record) return true;
    if (!expireBeforeRecord(self)) return false;
    if (!record()) return false;
    recordedApply_ = true;
    return true;
}

// Admission -> allocation -> park -> match -> finalize. bookLock_ is taken once,
// on the first line, and held to the end; none of the helpers above re-take it.
AddOrderResult OrderBook::addOrder(OrderId orderId, ParticipantId participantId, Side side, Price price,
                          Quantity qty, OrderType type, Price stopPrice, Quantity displayQty,
                          TimeInForce tif, uint64_t expiryTime, Price stopLimitPrice,
                          PegType pegType, Price pegOffset, Price trailAmount,
                          Quantity minQty, bool hidden, bool riskChecksBypassed,
                          RecordFn record) {
    std::unique_lock<std::mutex> lock(bookLock_);
    const uint64_t arrivalBefore = nextArrival_;
    const Price referenceBefore = referencePrice_;
    AddOrderResult result = addOrderLocked(orderId, participantId, side, price, qty, type,
                                           stopPrice, displayQty, tif, expiryTime,
                                           stopLimitPrice, pegType, pegOffset, trailAmount,
                                           minQty, hidden, riskChecksBypassed, record);
    endRecordedApply();
    // A refused order is not journaled, so it must leave nothing a later
    // decision reads: replay never sees it. Not an age (a FOK screen refuses
    // after allocating), or every later order is numbered differently; not
    // the reference price it seeded before a later screen refused it (a
    // crossing post-only), which the breaker and the uncross's tie-break read.
    // A refusal trades nothing and moves no peg, so both are its own doing.
    if (!std::holds_alternative<OrderId>(result)) [[unlikely]] {
        nextArrival_ = arrivalBefore;
        referencePrice_ = referenceBefore;
    }
    return result;
}

AddOrderResult OrderBook::addOrderLocked(OrderId orderId, ParticipantId participantId, Side side,
                          Price price, Quantity qty, OrderType type, Price stopPrice,
                          Quantity displayQty, TimeInForce tif, uint64_t expiryTime,
                          Price stopLimitPrice, PegType pegType, Price pegOffset,
                          Price trailAmount, Quantity minQty, bool hidden,
                          [[maybe_unused]] bool riskChecksBypassed, RecordFn record) {
    sweepNow_ = 0;

    if (auto r = admitForTradingState(orderId, participantId, qty, type)) return *r;
    if (auto r = validateOrderRequest(orderId, participantId, price, qty, type, displayQty,
                                      stopLimitPrice, stopPrice, trailAmount)) return *r;
    // Pool pressure runs before EITHER allocation site (the MOC/LOC park and the
    // main path) so both are covered.
    if (auto r = admitPoolPressure(orderId, participantId, qty)) return *r;

    // --- Pre-trade risk checks ---
#ifndef OB_LEAN_MODE
    // Valued off the book, which may hold orders past their expiry: those leave
    // first, as they will in replay, whose cap has to pass the order as well.
    if (record && valuedOffTheBook(type) && !expireBeforeRecord(orderId)) [[unlikely]]
        return rejectOrder(orderId, participantId, qty, RejectReason::JournalHalted);
    const Price riskPrice = valuedOffTheBook(type) ? notionalPriceLocked(
                                                         participantId, side, type, price, qty,
                                                         stopPrice, stopLimitPrice, trailAmount)
                                                   : price;
    if (!riskChecksBypassed && !checkRiskLimits(participantId, side, riskPrice, qty)) [[unlikely]] {
        const RejectReason reason =
            rejectOrder(orderId, participantId, qty, RejectReason::RiskLimitBreached);
        obSink().log(logOrderRejected(orderId, participantId, "risk_limit_breached"));
        return reason;
    }

    participantRisk_[OTRKey(participantId, symbolId_)].recordOrderSubmit();
#endif

    if (auto r = admitPriceBand(orderId, participantId, price, qty, type)) return *r;
    if (auto r = admitPostOnly(orderId, participantId, side, price, qty, type)) return *r;
    // A peg is priced off the best orders, which may be past their expiry: those
    // leave first, as they will in replay, whose book has to admit it as well.
    // The other refusals here only grow fewer as orders leave.
    if (type == OrderType::Pegged) [[unlikely]] {
        if (record && !expireBeforeRecord(orderId))
            return rejectOrder(orderId, participantId, qty, RejectReason::JournalHalted);
        if (auto r = admitPeg(orderId, participantId, side, price, qty, pegType, pegOffset))
            return *r;
    }

    if (auto r = admitParkCapacity(orderId, participantId, qty, type)) return *r;

    if (auto res = parkOnCloseOrder(orderId, participantId, side, price, qty, type, tif, expiryTime,
                                    record))
        return *res;

    Order* order = allocateAndRegisterOrder(orderId, participantId, side, price, qty, type,
                                           stopPrice, displayQty, tif, expiryTime, stopLimitPrice,
                                           pegType, pegOffset, trailAmount, minQty, hidden);
    if (!order) [[unlikely]]
        return rejectOrder(orderId, participantId, qty, RejectReason::CapacityExhausted);

    // The last refusal (FOK is none of the types parked below), then the
    // order's record: from here on it is applied as replay will apply it.
    if (auto r = screenFOK(order, orderId, qty, type)) return *r;
    if (record && !recordAdmitted(order, qty, record)) [[unlikely]]
        return RejectReason::JournalHalted;
    announceAccepted(*order);

    if (auto id = parkNonMatchingOrder(order, orderId, side, price, qty, type,
                                       pegType, pegOffset, trailAmount)) return *id;

    if (auto id = screenMinQty(order, orderId, qty, type, minQty)) return *id;

    // --- Match (skipped during auction / pre-open) ---
    // PreOpen / AuctionOpen / AuctionClose all accumulate without
    // continuous matching; uncross() at the appropriate session boundary
    // produces all trades at the single discovered uncross price.
    const bool inAuction = inAuctionState();
    Price firstPrint = 0;
    if (!inAuction) {
        firstPrint = sweep(order);
    }

    // C1: an order STP stopped must report CancelledBySTP (or the fills it
    // really made), never rest and never report Filled — the phantom fill that
    // won OCO groups and cancelled innocent siblings for an order that traded
    // nothing. So this test comes first.
    if (!finalizeIfStpCancelled(order))
        finalizeRemainingQty(order, orderId, side, price, type);

    // Not in an auction state (H4, MATCH-6): an elected stop matches on the
    // spot, so the sweep printed continuous trades during the call period,
    // elected by a stale last print. Elections resume with continuous trading.
    if (!inAuction) runTriggerSweeps(firstPrint);
    return orderId;
}

// --- Trigger stops / update pegs ---  Precondition: bookLock_ held.
// Only once the incoming order is final — rested, filled or cancelled; `order`
// may be freed by then and is not read. Run before, a stop elected by the
// incoming's own print matched a book without the incoming's remainder,
// missed it, and rested; the remainder then rested through it, and nothing
// matches two resting orders: a crossed book (MATCH-5).
//
// `firstPrint` is the sweep's first print, 0 if it printed nothing;
// lastTradePrice_ is its last. A sweep prints monotonically, so the two bound
// every price it traded, and an MIT or trailing stop touched mid-sweep is
// elected though the last print left it behind (MATCH-17).
void OrderBook::runTriggerSweeps(Price firstPrint) {
    if (lastTradePrice_ > 0) {
        const Price last = lastTradePrice_;
        const Price first = firstPrint > 0 ? firstPrint : last;
        checkStopOrders(std::min(first, last), std::max(first, last));
        // lastTradePrice_ again: elected stops may have printed since, as before.
        updateTrailingStops(first, lastTradePrice_);
    }
    if (!peggedOrders_.empty())
        updatePeggedOrders();
}

// ─── Match (Price-Time FIFO) ─────────────────────────────────────────────────

// C1: STP removal of a resting order, shared by all three matching paths —
// price-time match(), matchProRata()'s pre-pass, and the auction uncross. Three
// STP actions (CancelResting, CancelBoth, DecreaseResting-to-zero) perform the
// identical teardown; sharing it means the status they report cannot drift
// apart, which is the class of bug C1 was. CancelledBySTP, never Cancelled: the
// owner did not ask for this. `lvl` must be `book`'s current best level.
void OrderBook::stpCancelRestingOrder(Order* victim, OrderList* lvl, FlatPriceMap& book) {
    victim->status = OrderStatus::CancelledBySTP;
    notifyOrderUpdate(victim->id, OrderStatus::CancelledBySTP, victim->cumQty, 0);

    // Capture before the teardown frees the node.
    const bool     wasDisplayed = victim->inBook && !victim->isHidden;
    const OrderId  victimId     = victim->id;
    const Side     victimSide   = victim->side;
    const Price    victimPrice  = victim->price;

    stpNoteRemoved(victim);
    untrackOrder(victim);
    lvl->remove(victim);
    orderLookup_.erase(victim->id);
    orderPool_.deallocate(victim);
    if (lvl->empty()) book.eraseBest();

    // Publish the removal. Without this an STP-cancelled resting order left
    // the book silently as far as market data was concerned: the public feed
    // kept advertising displayed size that no longer existed and could never
    // trade, indefinitely — phantom liquidity created by the venue's own STP
    // action. Every other path that takes a displayed order off the book
    // publishes this pair; this one did not.
    if (wasDisplayed) {
        notifyMarketData(MarketDataUpdate::Action::Delete, victimSide, victimPrice);
        notifyBookVisible(BookVisibleUpdate::Action::Remove, victimId,
                          victimSide, victimPrice, 0);
    }
}

// C1: terminal handling for an order that STP removed mid-match. Returns true
// if the order was finalized and deallocated, in which case the caller must NOT
// rest it or touch it again.
//
// This exists because match() has FOUR call sites — addOrder, cancelReplace,
// the triggered-stop sweep and the trailing-stop sweep — each with its own
// copy of the post-match "rest it or report it filled" logic. Fixing only
// addOrder's copy (the one the C1 report names) left the other three resting
// an order that STP had just killed. Sharing the check is what makes the
// guarantee hold on every path rather than on the one that was reported.
// DecreaseAndCancel's decrement, shared by match() and matchProRata(): both
// orders shrink by the smaller remaining quantity. A decrease is not a fill —
// each total shrinks with its leaves, so cumQty stays what really executed.
// Returns true when the resting order reached zero and must be cancelled.
bool OrderBook::stpDecreaseBoth(Order* incoming, Order* resting) {
    const Quantity dec = std::min(incoming->remainingQty, resting->remainingQty);
    releaseWorking(*incoming, dec);
    incoming->remainingQty -= dec;
    incoming->initialQty   -= dec;
    // Its owner hears of it, as the resting order's does below: no fill or
    // cancel may ever say so, and it rests at the new size.
    if (incoming->remainingQty > 0)
        notifyOrderUpdate(incoming->id,
                          incoming->cumQty > 0 ? OrderStatus::PartiallyFilled : incoming->status,
                          incoming->cumQty, incoming->remainingQty);
    if (dec == resting->remainingQty) return true;  // its cancel releases the rest
    releaseWorking(*resting, dec);
    const Quantity displayBefore = displayQuantity(*resting);
    resting->remainingQty -= dec;
    resting->initialQty   -= dec;
    // Keep visibleQty <= remainingQty or a later fill underflows
    // remainingQty to UINT64_MAX (no-op for a non-iceberg).
    resting->visibleQty = std::min(resting->visibleQty, resting->remainingQty);
    restateLevel(*resting, displayBefore);
    // Its owner hears of it, in its own status with the new leaves, as a
    // restatement; the order-level feed hears of the displayed shrink. The
    // owner used to keep seeing 100 while the engine held 70 (MR-7). The L2
    // level is republished by the sweep that touched it.
    notifyOrderUpdate(resting->id, resting->status, resting->cumQty, resting->remainingQty);
    const Quantity displayAfter = displayQuantity(*resting);
    if (!resting->isHidden && displayAfter < displayBefore)
        notifyBookVisible(BookVisibleUpdate::Action::Reduce, resting->id, resting->side,
                          resting->price, displayBefore - displayAfter);
    return false;
}

bool OrderBook::finalizeIfStpCancelled(Order* order) {
    if (order->status != OrderStatus::CancelledBySTP) [[likely]] return false;

    // Terminal, with or without fills (GTDIFF-4). Fills against OTHER
    // participants before the self-cross are real: filledQty reports them, and
    // the OCO gate counts any update with filledQty > 0, so a leg that
    // genuinely traded still wins its group. This used to report
    // PartiallyFilled with nothing left, a status that never closes.
    notifyOrderUpdate(order->id, OrderStatus::CancelledBySTP, order->cumQty, 0);
    untrackOrder(order);
    orderLookup_.erase(order->id);
    orderPool_.deallocate(order);
    return true;
}

Price OrderBook::match(Order* incoming) {
    // P1-1 HOIST: incoming->side never changes across the whole match, so the
    // buy/sell flag and the opposite-side (resting) book are loop invariants.
    // Resolve them ONCE here instead of re-selecting them every iteration.
    // Branchless opposite-book select: incoming side is ~50/50 and so
    // unpredictable by any HW branch predictor. Index a pointer array instead
    // of branching. books[isBuy] is the same-side book (isBuy=true -> bids_);
    // the resting/opposite book is books[!isBuy].
    const bool isBuy = (incoming->side == Side::Buy);
    FlatPriceMap* books[2] = {&asks_, &bids_};
    FlatPriceMap& opposite = *books[static_cast<int>(!isBuy)];

    // Market-order sweep protection: cap how far a market order may walk from
    // the arrival touch price so one order can't clear the book at runaway
    // prices. Disabled when marketProtectionPct_ == 0; any unfilled remainder
    // is cancelled by addOrder's post-match handler (Market orders don't rest).
    const bool useMktProt =
        (incoming->type == OrderType::Market && marketProtectionPct_ > 0.0);
    const Price mktProtBound =
        useMktProt && !opposite.empty() ? marketCollar(opposite, isBuy) : 0;

    // P1-2 checkSMP OFF THE HOT PATH: a self-trade is purely a same-participant
    // test, so the incoming order can only ever self-trade against its OWN
    // resting orders. The per-participant occupancy counter (stpResting_) answers
    // "does this participant have ANY resting order in this book?" in O(1) — no
    // scan. If none, stpClear is true and the per-fill checkSMP()/STP handling is
    // skipped entirely on the common path. If some rest (or the id is outside the
    // counter's range), stpClear is false and the loop runs the exact original STP
    // path, so semantics are preserved. The counter is maintained by
    // stpNoteAdded/stpNoteRemoved at every book entry/exit; it can only overcount
    // (=> stpClear=false, a harmless extra STP pass), never undercount, so a
    // self-trade can never slip past this check. Note it counts BOTH sides, which
    // is at worst slightly conservative vs the old crossable-levels-only scan
    // (the per-fill checkSMP still gates the actual STP action, so no behaviour
    // change) — and O(1) instead of O(depth).
    // The mode is loop-invariant — incoming->participantId never changes across
    // the sweep — so resolve it once here instead of re-hashing it on every
    // self-match.
    //
    // NOTE: the mode is deliberately NOT folded into stpClear. Every mode,
    // including DefaultCancelIncoming, prevents the self-cross; there is no
    // "prevention off" setting to short-circuit on. Self-matching is prohibited
    // at essentially every regulated venue, so the unconfigured default
    // prevents too.
    const STPMode stpMode = getSTPMode(incoming->participantId);
    const bool stpClear = stpNoneResting(incoming->participantId);

    // The breaker's band, asked before every fill below.
    PrintBand band = printBand(referencePrice_);

    // P1-3/P1-4/P1-5: buffer per-fill side effects on the stack and flush them
    // AFTER the loop rather than firing virtual onTrade dispatches, audit logs
    // and O(1)-lookup erases interleaved with book mutation on every fill.
    //   pendingFills — batched trade events for onTrade + logTradeFill.
    //   toErase      — ids of fully-filled resting orders (their nodes are already
    //                  unlinked from their level and returned to the pool below;
    //                  matching never consults orderLookup_, so the id is dropped
    //                  in one batch instead of a hash erase per fill).
    auto stpCancelResting = [&](Order* victim, OrderList* lvl) {
        stpCancelRestingOrder(victim, lvl, opposite);
    };

    std::array<FillEvent, kMaxFillsPerOrder> pendingFills;
    int fillCount = 0;
    Price firstPrint = 0;  // the sweep's first print; lastTradePrice_ ends as its last
    std::array<OrderId, kMaxFillsPerOrder> toErase;
    int eraseCount = 0;

    // Price levels this sweep consumed from. The L2 incremental feed has to
    // republish them: fills change displayed depth, and nothing in the match
    // path used to say so, leaving every incremental subscriber holding
    // pre-trade quantities forever. Published once per level after the sweep
    // rather than once per fill, so a subscriber sees each level once, at its
    // final state (the totals themselves are maintained, so each is O(1)).
    // Bounded by kMaxFillsPerOrder: a level needs at least one fill to appear.
    std::array<Price, kMaxFillsPerOrder> touchedPrices;
    int touchedCount = 0;
    const Side oppositeSide = isBuy ? Side::Sell : Side::Buy;
    auto publishTouchedLevels = [&]() {
        for (int i = 0; i < touchedCount; ++i)
            notifyMarketData(MarketDataUpdate::Action::Modify, oppositeSide,
                             touchedPrices[i]);
        touchedCount = 0;
    };

    // Flush the batched work: dispatch onTrade, emit trade-fill audit logs, then
    // apply the deferred lookup erases. Order among fills is preserved exactly
    // (== original per-fill order: logTradeFill then onTrade). Called when the
    // buffer fills mid-sweep (flush-and-continue — never truncates a fill),
    // before a maker's Filled or a refreshed slice goes out, and once after
    // the loop.
    auto flushFills = [&]() {
        const bool dispatchTrades = (!muted_ && hasTradeListener_);
        const bool auditLog = obSinkActive();
        // dispatchOne carries the exact per-fill side effects (audit log then
        // onTrade, in the original order), shared by the fast and slow paths so
        // the two cannot drift.
        auto dispatchOne = [&](const Trade& t) {
            if (auditLog) [[unlikely]]
                obSink().log(logTradeFill(t.buyOrderId, t.sellOrderId,
                                          t.symbolId, t.price, t.quantity));
            if (dispatchTrades) { listener_->onTrade(t); engineListener_->onTrade(t); }
        };
        // Fast path: a marketable order almost always produces exactly one fill —
        // dispatch it (and its single deferred erase) directly, skipping the loop
        // setup. Falls back to the batched loop for multi-fill sweeps.
        if (fillCount == 1) [[likely]] {
            dispatchOne(pendingFills[0].trade());
        } else {
            for (int i = 0; i < fillCount; ++i) dispatchOne(pendingFills[i].trade());
        }
        if (eraseCount == 1) {
            orderLookup_.erase(toErase[0]);
        } else {
            for (int i = 0; i < eraseCount; ++i) orderLookup_.erase(toErase[i]);
        }
        fillCount = 0;
        eraseCount = 0;
    };

    while (incoming->remainingQty > 0) {
        // Overflow guard (flush-and-continue): keep at least one free slot for
        // this iteration's fill. A fill fully-filling a resting order also
        // consumes one toErase slot, but eraseCount <= fillCount always, so
        // guarding fillCount covers both buffers.
        //
        // touchedCount needs its OWN guard: a level is recorded before the STP
        // block, and CancelResting / DecreaseResting `continue` without ever
        // producing a fill. A participant resting >=256 orders across distinct
        // price levels and then crossing itself under STP=CancelResting drives
        // touchedCount past 256 while fillCount stays 0 — a stack write past
        // the end of touchedPrices on the matching thread, from public order
        // semantics alone. Only one append happens per iteration, so checking
        // == here keeps every write in [0, 255].
        if (fillCount == kMaxFillsPerOrder ||
            touchedCount == kMaxFillsPerOrder) [[unlikely]] {
            flushFills();
            publishTouchedLevels();
        }

        if (opposite.empty()) [[unlikely]] break;

        Price bestPrice = opposite.bestPrice();

        if (useMktProt) [[unlikely]] {
            if (isBuy  && bestPrice > mktProtBound) break;
            if (!isBuy && bestPrice < mktProtBound) break;
        }

        if (isBuy) {
            if (incoming->type != OrderType::Market && incoming->price < bestPrice) [[likely]]
                break;
        } else {
            if (incoming->type != OrderType::Market && incoming->price > bestPrice) [[likely]]
                break;
        }

        OrderList* level = opposite.bestLevel();
        Order* bookOrder = level->front();

        // THR-10: an expired GTD/DAY maker never trades, swept yet or not. The
        // fills before it go out first; its cancel is an event of its own.
        if (makerExpired(*bookOrder)) [[unlikely]] {
            flushFills();
            expireMaker(bookOrder);
            continue;
        }

        // Past every break: this level is about to change, by a fill or an STP
        // removal. Recorded after the cross-check so a non-crossing order —
        // the common case — publishes nothing. The sweep walks levels in price
        // order, so comparing against the last entry is enough to dedupe.
        if (touchedCount == 0 || touchedPrices[touchedCount - 1] != bestPrice)
            touchedPrices[touchedCount++] = bestPrice;

        if (!stpClear && checkSMP(*incoming, *bookOrder)) [[unlikely]] {
            // Phase 4: mode-aware STP — action depends on participant config
            STPResult stp = SelfTradeProtection::check(
                incoming->participantId, bookOrder->participantId,
                stpMode, std::min(incoming->remainingQty,
                    (bookOrder->type == OrderType::Iceberg)
                    ? bookOrder->visibleQty : bookOrder->remainingQty));

            // NO `default:` — deliberately. The missing NoSelfTrade case fell
            // through to a default that silently zeroed the incoming order, and
            // that silence IS C1. With every action named, adding an
            // STPResult::Action is a -Wswitch -Werror compile error instead of
            // a new silent phantom fill.
            switch (stp.action) {
            case STPResult::Action::NoSelfTrade:
                // Same participant with no explicit mode configured. checkSMP
                // has already established same-participant, so this IS a real
                // self-cross — the incoming order is cancelled, the safe
                // default. What C1 changed is that it is now LABELLED as an STP
                // cancellation instead of reported as a full fill.
                // remainingQty is deliberately left alone; see CancelIncoming.
                incoming->status = OrderStatus::CancelledBySTP;
                break;
            case STPResult::Action::CancelIncoming:
                // NOTE: remainingQty is deliberately left ALONE. The pre-fix
                // code zeroed it to mean "stop matching", but remainingQty == 0
                // already means "fully filled", and post-match then reported
                // the ENTIRE order quantity as executed — that is where C1's
                // `filledQty == initialQty` came from.
                // The `break` after this switch exits the match loop on its
                // own, so the status alone is sufficient to stop and to tell
                // post-match not to rest the order.
                incoming->status = OrderStatus::CancelledBySTP;
                break;
            case STPResult::Action::CancelResting:
                stpCancelResting(bookOrder, level);
                continue;  // try next resting order
            case STPResult::Action::CancelBoth:
                incoming->status = OrderStatus::CancelledBySTP;  // qty untouched, see above
                stpCancelResting(bookOrder, level);
                break;
            case STPResult::Action::DecreaseResting:
                // DecreaseAndCancel: BOTH orders shrink by the smaller of the
                // two, and whichever reaches zero is cancelled (MATCH-10). Only
                // the resting one used to shrink, so the sweep met it again
                // and again until it was gone — O(resting qty) per message —
                // and the incoming order traded on at full size.
                if (stpDecreaseBoth(incoming, bookOrder))
                    stpCancelResting(bookOrder, level);
                if (incoming->remainingQty == 0) {
                    incoming->status = OrderStatus::CancelledBySTP;
                    break;
                }
                continue;  // try next resting order
            }
            break;  // STP acted: stop matching this order
        }

        // Past STP, so this fill will print: test its price. Outside the band
        // nothing prints; the caller handles what is left as an auction arrival.
        if (!band.admits(bestPrice)) [[unlikely]] {
            tripBreaker(bestPrice);
            break;
        }

        Quantity available = (bookOrder->type == OrderType::Iceberg)
                             ? bookOrder->visibleQty : bookOrder->remainingQty;
        Quantity fillQty = std::min(incoming->remainingQty, available);
        // A resting order with nothing available (an empty iceberg slice, a
        // zero-quantity order) printed a TRADE OF ZERO to the tape and both
        // owners (MATCH-2). Its known routes are closed; this is the backstop.
        // Pro-rata needs none: it skips a zero allocation before the trade.
        assert(fillQty > 0 && "match(): a zero-quantity trade");

        incoming->remainingQty -= fillQty;
        incoming->cumQty += fillQty;
        bookOrder->remainingQty -= fillQty;
        bookOrder->cumQty += fillQty;
        if (bookOrder->type == OrderType::Iceberg) [[unlikely]] bookOrder->visibleQty -= fillQty;
        level->restate(*bookOrder, available);  // the level's displayed total drops by the fill

        if (firstPrint == 0) [[unlikely]] {
            firstPrint = bestPrice;
            if (referencePrice_ == 0) band = printBand(referencePrice_ = bestPrice);
        }
        lastTradePrice_ = bestPrice;
        lastTradeQty_ = fillQty;
        updateAnalytics(bestPrice, fillQty, bookOrder->participantId, incoming->participantId);

        OrderId buyId = isBuy ? incoming->id : bookOrder->id;
        OrderId sellId = isBuy ? bookOrder->id : incoming->id;
        ParticipantId buyerId = isBuy ? incoming->participantId : bookOrder->participantId;
        ParticipantId sellerId = isBuy ? bookOrder->participantId : incoming->participantId;

#ifndef OB_LEAN_MODE
        participantRisk_[OTRKey(buyerId, symbolId_)].currentExposure += static_cast<int64_t>(fillQty);
        participantRisk_[OTRKey(sellerId, symbolId_)].currentExposure -= static_cast<int64_t>(fillQty);
#endif

        Trade t{};
        t.tradeId = nextTradeId_++;
        t.buyOrderId = buyId;
        t.sellOrderId = sellId;
        t.buyerId = buyerId;
        t.sellerId = sellerId;
        t.price = bestPrice;
        t.quantity = fillQty;
        t.timestamp = nowNs();
        t.sequenceNumber = nextSequenceNumber_++;
        t.symbolId = symbolId_;
        t.aggressorSide = incoming->side;
        tradeHistory_.pushOverwrite(t);
        // P1-3 BATCH FILL EVENTS: buffer the trade instead of firing the onTrade
        // vtable dispatch here; flushFills() dispatches all of them after the loop
        // in the exact same order (and P1-5 emits logTradeFill from the same
        // buffer). tradeHistory_ push stays inline (SPSC ring, not a vtable call),
        // so its write ordering — and every nextSequenceNumber_/nowNs() stamp —
        // is byte-for-byte unchanged.
        pendingFills[fillCount++].set(t);

        if (bookOrder->remainingQty == 0) [[unlikely]] {
            bookOrder->status = OrderStatus::Filled;
            // Rule 2.5 (GTDIFF-7): the trade goes out before the maker's
            // Filled. Notified inline with the trade still buffered, the
            // maker's owner heard "Filled" before the execution behind it.
            flushFills();
            notifyOrderUpdate(bookOrder->id, OrderStatus::Filled, bookOrder->cumQty, 0, bestPrice);
            stpNoteRemoved(bookOrder);
            untrackOrder(bookOrder);
            level->remove(bookOrder);
            // P1-4 DEFER erase: the node is already unlinked from its level and
            // returned to the pool below, and matching never consults
            // orderLookup_, so drop the id in one batch in flushFills(). No
            // allocate() runs during matching, so the pooled slot cannot be
            // re-handed-out before the deferred erase clears the stale mapping.
            toErase[eraseCount++] = bookOrder->id;
            orderPool_.deallocate(bookOrder);
            if (level->empty()) [[unlikely]] opposite.eraseBest();
        } else if (bookOrder->type == OrderType::Iceberg && bookOrder->visibleQty == 0) [[unlikely]] {
            // Price-time iceberg refresh: the freshly-revealed slice
            // forfeits its time priority and joins the back of the queue
            // at this price level. This is the convention at NYSE / Nasdaq
            // / LSE — a refreshed slice is treated as a "new arrival" and
            // any orders that arrived after the original iceberg
            // placement (but before the slice was refilled) fill ahead of
            // it. Tested in IcebergPriority_PriceTime_LosesPriorityOnRefresh.
            // Unlinked with the empty slice it displays now, relinked with the
            // new one, so the level's displayed total gains exactly the slice.
            level->remove(bookOrder);
            bookOrder->visibleQty = std::min(bookOrder->remainingQty, bookOrder->displayQty);
            bookOrder->status = OrderStatus::PartiallyFilled;
            level->push_back(bookOrder);
            if (!bookOrder->isHidden) {
                // Drain the buffered fills BEFORE publishing the replenished
                // slice. Two ways this goes wrong otherwise: a subscriber that
                // sees the refresh ahead of the executions that emptied the
                // previous slice decrements the NEW slice by the OLD slice's
                // fills; and deferring the event to the end of the sweep would
                // publish a slice size that later fills in this same sweep have
                // already reduced. Flushing here fixes both — and costs nothing
                // in the common case, since a refresh only happens when a slice
                // empties.
                flushFills();
                notifyBookVisible(BookVisibleUpdate::Action::Rest, bookOrder->id,
                                  bookOrder->side, bookOrder->price,
                                  displayQuantity(*bookOrder));
            }
        } else {
            bookOrder->status = OrderStatus::PartiallyFilled;
        }
    }

    // Dispatch any fills still buffered (and apply their deferred erases).
    flushFills();
    // Then the depth changes those fills caused. After flushFills so the wire
    // order is executions-then-depth, and after the loop so each level is
    // published once at its final state rather than once per order consumed.
    publishTouchedLevels();
    return firstPrint;
}

// ─── Match (Pro-Rata) ────────────────────────────────────────────────────────
// Zero-allocation: uses stack-allocated arrays instead of std::vector.

Price OrderBook::matchProRata(Order* incoming) {
    Price firstPrint = 0;  // as match(): the sweep's first print
    const bool isBuy = (incoming->side == Side::Buy);

    // Branchless opposite-book select: incoming side is ~50/50 and so
    // unpredictable by any HW branch predictor. Index a pointer array
    // instead of branching. books[isBuy] is the same-side book
    // (isBuy=true -> bids_); the resting/opposite book is books[!isBuy].
    FlatPriceMap* books[2] = {&asks_, &bids_};
    FlatPriceMap& opposite = *books[static_cast<int>(!isBuy)];

    // The collar, from the arrival touch, as in match() (MATCH-16).
    const bool useMktProt = incoming->type == OrderType::Market && marketProtectionPct_ > 0.0;
    const Price mktProtBound = useMktProt && !opposite.empty() ? marketCollar(opposite, isBuy) : 0;
    PrintBand band = printBand(referencePrice_);  // as match()

    while (incoming->remainingQty > 0) {
        if (opposite.empty()) break;

        Price bestPrice = opposite.bestPrice();
        if (useMktProt && (isBuy ? bestPrice > mktProtBound : bestPrice < mktProtBound)) break;
        if (isBuy) {
            if (incoming->type != OrderType::Market && incoming->price < bestPrice) break;
        } else {
            if (incoming->type != OrderType::Market && incoming->price > bestPrice) break;
        }

        OrderList& level = *opposite.bestLevel();

        // THR-10, as in match(): an expired maker leaves before the level is
        // allocated, so it takes no share.
        bool expiredAny = false;
        for (Order* o = level.front(); o; ) {
            Order* next = o->next;   // read before the cancel frees `o`
            if (makerExpired(*o)) [[unlikely]] {
                expireMaker(o);
                expiredAny = true;
            }
            o = next;
        }
        if (expiredAny) continue;

        // ── C1: STP pre-pass ────────────────────────────────────────────────
        // Resolve self-trade prevention BEFORE computing allocations. The
        // pre-fix code tested checkSMP inside the allocation loop and, on a
        // hit, zeroed remainingQty and returned — which (a) ignored the
        // configured mode entirely and always behaved CancelIncoming,
        // (b) produced the C1 phantom fill, since post-match read a zero
        // remainingQty as a full fill, (c) abandoned the whole
        // sweep including levels holding no same-participant order, and
        // (d) fired even for a resting order due a zero pro-rata share.
        //
        // Doing it here also avoids invalidating the allocation walk: removing
        // a resting order mid-scan would free the node whose ->next the loop is
        // about to read.
        if (!stpNoneResting(incoming->participantId)) [[unlikely]] {
            const STPMode stpMode = getSTPMode(incoming->participantId);
            bool levelChanged = false;
            for (Order* o = level.front(); o; ) {
                Order* next = o->next;   // read before any teardown frees `o`
                if (!checkSMP(*incoming, *o)) { o = next; continue; }

                const Quantity avail = (o->type == OrderType::Iceberg)
                                       ? o->visibleQty : o->remainingQty;
                const STPResult stp = SelfTradeProtection::check(
                    incoming->participantId, o->participantId, stpMode,
                    std::min(incoming->remainingQty, avail));

                switch (stp.action) {
                case STPResult::Action::NoSelfTrade:
                case STPResult::Action::CancelIncoming:
                    // Status only — remainingQty is left intact so the caller's
                    // finalizeIfStpCancelled() reports what really executed.
                    incoming->status = OrderStatus::CancelledBySTP;
                    return firstPrint;
                case STPResult::Action::CancelBoth:
                    incoming->status = OrderStatus::CancelledBySTP;
                    stpCancelRestingOrder(o, &level, opposite);
                    return firstPrint;
                case STPResult::Action::CancelResting:
                    stpCancelRestingOrder(o, &level, opposite);
                    levelChanged = true;
                    break;
                case STPResult::Action::DecreaseResting:
                    // Both shrink; see match() (MATCH-10).
                    if (stpDecreaseBoth(incoming, o))
                        stpCancelRestingOrder(o, &level, opposite);
                    else if (!o->isHidden)
                        // It shrank in place. Pro-rata publishes a level only
                        // after fills from it, and an incoming order the
                        // decrease used up never fills: the feed kept the old
                        // size (price-time marks the level touched first).
                        notifyMarketData(MarketDataUpdate::Action::Modify, o->side, o->price);
                    if (incoming->remainingQty == 0) {
                        incoming->status = OrderStatus::CancelledBySTP;
                        return firstPrint;
                    }
                    levelChanged = true;
                    break;
                }
                o = next;
            }
            // Quantities at this level moved: restart the outer loop so the
            // level totals and allocations are computed from the new state.
            // The level may also be gone entirely, in which case this picks up
            // the next best price.
            if (levelChanged) continue;
        }

        // Past the STP pre-pass, so this level will print: test its price.
        if (!band.admits(bestPrice)) [[unlikely]] {
            tripBreaker(bestPrice);
            break;
        }

        // Calculate total quantity at this level
        Quantity totalLevelQty = 0;
        for (Order* o = level.front(); o; o = o->next) {
            totalLevelQty += (o->type == OrderType::Iceberg) ? o->visibleQty : o->remainingQty;
        }
        if (totalLevelQty == 0) {
            // Two different states reach this branch, and only one is benign.
            //
            // An EMPTY level: eraseBest deactivates it and the loop moves to the
            // next price. Legitimate cleanup.
            //
            // A POPULATED level that sums to zero: every order in it contributes
            // nothing — an iceberg with no slice, or an order at remainingQty 0.
            // eraseBest refuses to deactivate a level that still holds orders
            // (correctly: it would orphan them), so it is a no-op, `continue`
            // recomputes the same zero, and this thread spins forever. Its symbol
            // stops matching while its queue keeps accepting orders it will
            // never process. That is MATCH-1, and it was silent.
            //
            // Both known routes into the second state are closed at their source
            // (modifyOrder refuses zero; addToBook slices an unsliced iceberg).
            // This is the backstop for the next one: fail loudly instead of
            // wedging. std::abort, not assert — assert depends on NDEBUG, and a
            // Release build is exactly where a silent livelock would be worst.
            // With replay on boot, a crash recovers; a livelock does not.
            if (!level.empty()) [[unlikely]] {
                size_t orders = 0;
                for (Order* o = level.front(); o; o = o->next) ++orders;
                std::fprintf(stderr,
                    "[OrderBook] FATAL: symbol %u, %s level at %lld holds %zu "
                    "order(s) with zero executable quantity. Pro-rata cannot "
                    "match it and eraseBest cannot remove it; continuing would "
                    "spin this matching thread forever. Aborting instead.\n",
                    static_cast<unsigned>(symbolId_), isBuy ? "ask" : "bid",
                    static_cast<long long>(bestPrice), orders);
                std::abort();
            }
            opposite.eraseBest();
            continue;
        }

        Quantity toFill = std::min(incoming->remainingQty, totalLevelQty);

        // Proportional allocations over the WHOLE level (MR-4: a fixed
        // 1024-slot array once left order 1025 on with nothing, gave the
        // front orders their shortfall FIFO, and lost a DMM floor past it).
        // The scratch vector is a member, reserved at construction, so a
        // level of up to kProRataReserve orders allocates nothing; a larger
        // one grows it once.
        std::vector<ProRataAlloc>& allocs = proRataScratch_;
        allocs.clear();
        Quantity allocated = 0;

        for (Order* o = level.front(); o; o = o->next) {
            // Self-crossing orders are already resolved by the pre-pass above.
            Quantity avail = (o->type == OrderType::Iceberg) ? o->visibleQty : o->remainingQty;
            Quantity share = (totalLevelQty > 0)
                ? static_cast<Quantity>(static_cast<double>(avail) / totalLevelQty * toFill)
                : 0;
            allocs.push_back({o, share});
            allocated += share;
        }
        const size_t allocCount = allocs.size();

        // ── LMM/DMM floor guarantee (pro-rata only) ──────────────────────────
        // DMM/LMM orders are guaranteed at least DMM_FLOOR_PCT of their available
        // qty from this price level. Excess beyond natural pro-rata share is taken
        // from Regular participants' allocations.
        static constexpr double DMM_FLOOR_PCT = 0.40;
        for (size_t i = 0; i < allocCount; ++i) {
            ParticipantRole role = getParticipantRole(allocs[i].order->participantId);
            if (role == ParticipantRole::Regular) continue;
            Quantity avail = (allocs[i].order->type == OrderType::Iceberg)
                ? allocs[i].order->visibleQty : allocs[i].order->remainingQty;
            Quantity floor = static_cast<Quantity>(avail * DMM_FLOOR_PCT + 0.5);
            floor = std::min(floor, toFill);
            if (allocs[i].qty < floor) {
                Quantity bump = floor - allocs[i].qty;
                Quantity remaining_bump = bump;
                for (size_t j = 0; j < allocCount && remaining_bump > 0; ++j) {
                    if (j == i) continue;
                    ParticipantRole rj = getParticipantRole(allocs[j].order->participantId);
                    if (rj != ParticipantRole::Regular) continue;
                    Quantity take = std::min(remaining_bump, allocs[j].qty);
                    allocs[j].qty -= take;
                    remaining_bump -= take;
                }
                allocs[i].qty += (bump - remaining_bump);
                // Do NOT increment allocated — this is a redistribution from Regular,
                // not new volume. Incrementing would corrupt the remainder calculation.
            }
        }

        // Distribute rounding remainder — DMM/LMM get priority, then FIFO for Regular
        Quantity remainder = toFill - allocated;
        // First pass: LMM/DMM
        for (size_t i = 0; i < allocCount && remainder > 0; ++i) {
            ParticipantRole role = getParticipantRole(allocs[i].order->participantId);
            if (role == ParticipantRole::Regular) continue;
            Quantity avail = (allocs[i].order->type == OrderType::Iceberg)
                ? allocs[i].order->visibleQty : allocs[i].order->remainingQty;
            Quantity extra = std::min(remainder, avail - allocs[i].qty);
            allocs[i].qty += extra;
            remainder -= extra;
        }
        // Second pass: Regular (FIFO)
        for (size_t i = 0; i < allocCount && remainder > 0; ++i) {
            ParticipantRole role = getParticipantRole(allocs[i].order->participantId);
            if (role != ParticipantRole::Regular) continue;
            Quantity avail = (allocs[i].order->type == OrderType::Iceberg)
                ? allocs[i].order->visibleQty : allocs[i].order->remainingQty;
            Quantity extra = std::min(remainder, avail - allocs[i].qty);
            allocs[i].qty += extra;
            remainder -= extra;
        }

        // Execute fills; filled orders are removed after the loop.
        for (size_t i = 0; i < allocCount; ++i) {
            if (allocs[i].qty == 0) continue;
            Order* bookOrder = allocs[i].order;
            Quantity fillQty = allocs[i].qty;
            const Quantity shownBefore = displayQuantity(*bookOrder);

            incoming->remainingQty -= fillQty;
            incoming->cumQty += fillQty;
            bookOrder->remainingQty -= fillQty;
            bookOrder->cumQty += fillQty;
            if (bookOrder->type == OrderType::Iceberg) bookOrder->visibleQty -= fillQty;

            if (firstPrint == 0) {
                firstPrint = bestPrice;
                if (referencePrice_ == 0) band = printBand(referencePrice_ = bestPrice);
            }
            lastTradePrice_ = bestPrice;
            lastTradeQty_ = fillQty;

            OrderId buyId = isBuy ? incoming->id : bookOrder->id;
            OrderId sellId = isBuy ? bookOrder->id : incoming->id;
            ParticipantId buyerId = isBuy ? incoming->participantId : bookOrder->participantId;
            ParticipantId sellerId = isBuy ? bookOrder->participantId : incoming->participantId;

            updateAnalytics(bestPrice, fillQty, bookOrder->participantId, incoming->participantId);
#ifndef OB_LEAN_MODE
            participantRisk_[OTRKey(buyerId, symbolId_)].currentExposure += static_cast<int64_t>(fillQty);
            participantRisk_[OTRKey(sellerId, symbolId_)].currentExposure -= static_cast<int64_t>(fillQty);
#endif

            Trade t{};
            t.tradeId = nextTradeId_++;
            t.buyOrderId = buyId;
            t.sellOrderId = sellId;
            t.buyerId = buyerId;
            t.sellerId = sellerId;
            t.price = bestPrice;
            t.quantity = fillQty;
            t.timestamp = nowNs();
            t.sequenceNumber = nextSequenceNumber_++;
            t.symbolId = symbolId_;
            t.aggressorSide = incoming->side;
            tradeHistory_.pushOverwrite(t);
            if (!muted_ && hasTradeListener_) { listener_->onTrade(t); engineListener_->onTrade(t); }

            if (bookOrder->remainingQty == 0) {
                bookOrder->status = OrderStatus::Filled;
                notifyOrderUpdate(bookOrder->id, OrderStatus::Filled, bookOrder->cumQty, 0, bestPrice);
            } else if (bookOrder->type == OrderType::Iceberg && bookOrder->visibleQty == 0) {
                // Pro-rata iceberg refresh: the slice is replenished in
                // place. Pro-rata allocation is weight-by-volume (not
                // time), so position in the level list does not affect
                // fill distribution; refreshing without re-queuing
                // matches CME-style behavior where the iceberg
                // participates continuously in proportional allocation
                // for as long as hidden quantity remains. Tested in
                // IcebergPriority_ProRata_KeepsPriorityOnRefresh.
                bookOrder->visibleQty = std::min(bookOrder->remainingQty, bookOrder->displayQty);
                bookOrder->status = OrderStatus::PartiallyFilled;
                // Safe to fire inline here: unlike match(), pro-rata dispatches
                // onTrade per fill rather than batching, so the executions that
                // emptied the previous slice have already gone out.
                if (!bookOrder->isHidden)
                    notifyBookVisible(BookVisibleUpdate::Action::Rest, bookOrder->id,
                                      bookOrder->side, bookOrder->price,
                                      displayQuantity(*bookOrder));
            } else {
                bookOrder->status = OrderStatus::PartiallyFilled;
            }
            level.restate(*bookOrder, shownBefore);  // the fill, and a refreshed slice
        }

        for (const ProRataAlloc& a : allocs) {
            Order* done = a.order;
            if (a.qty == 0 || done->remainingQty != 0) continue;
            stpNoteRemoved(done);
            untrackOrder(done);  // as match() does (MATCH-15)
            level.remove(done);
            orderLookup_.erase(done->id);
            orderPool_.deallocate(done);
        }

        if (level.empty()) {
            opposite.eraseBest();
        }

        // Republish the level this allocation consumed from, for the same
        // reason as the price-time path: fills change displayed depth and
        // nothing else reports it. Once per level, after the removals, so the
        // published state is final. Safe inline here — pro-rata dispatches
        // onTrade per fill rather than batching, so executions already went out.
        notifyMarketData(MarketDataUpdate::Action::Modify,
                         isBuy ? Side::Sell : Side::Buy, bestPrice);
    }
    return firstPrint;
}

// ─── Cancel ──────────────────────────────────────────────────────────────────

// Precondition: bookLock_ held. See the declaration for why.
bool OrderBook::ownedBy(OrderId orderId, ParticipantId requester) const {
    if (requester == kAnyParticipant) return true;
    auto* p = orderLookup_.find(orderId);
    if (!p || !*p) return true;   // absent — let not-found handling report it
    return (*p)->participantId == requester;
}

void OrderBook::cancelOrder(OrderId orderId, ParticipantId requester) {
    std::unique_lock<std::mutex> lock(bookLock_);
    if (!ownedBy(orderId, requester)) return;
    cancelOrderImpl(orderId);
}

OrderBook::OrderExposure OrderBook::cancelOrderReleasing(OrderId orderId,
                                                         ParticipantId requester,
                                                         RecordFn record) {
    std::unique_lock<std::mutex> lock(bookLock_);
    OrderExposure e;
    if (!ownedBy(orderId, requester)) {
        e.denied = true;
        return e;   // found stays false: nothing cancelled, nothing to release
    }
    if (auto* p = orderLookup_.find(orderId); p && *p) {
        const Order* o = *p;
        e.participantId = o->participantId;
        e.side          = o->side;
        e.remainingQty  = o->remainingQty;
        e.found         = true;
        if (record && !record()) [[unlikely]] {
            e.refused = true;
            return e;
        }
    }
    cancelOrderImpl(orderId);
    return e;
}

namespace {
const char* tradingStateName(TradingState s) {
    switch (s) {
    case TradingState::Continuous:    return "Continuous";
    case TradingState::Halted:        return "Halted";
    case TradingState::AuctionOpen:   return "AuctionOpen";
    case TradingState::AuctionClose:  return "AuctionClose";
    case TradingState::PreOpen:       return "PreOpen";
    case TradingState::PostClose:     return "PostClose";
    case TradingState::VolatilityAuction: return "VolatilityAuction";
    }
    return "Unknown";
}
}  // namespace

bool OrderBook::setTradingState(TradingState s, RecordFn record) {
    std::unique_lock<std::mutex> lock(bookLock_);
    const bool applied = setTradingStateLocked(s, 0, record);
    endRecordedApply();
    return applied;
}

bool OrderBook::beginSession(uint32_t tradingDate, RecordFn record) {
    std::unique_lock<std::mutex> lock(bookLock_);
    const bool applied = setTradingStateLocked(TradingState::PreOpen, tradingDate, record);
    endRecordedApply();
    return applied;
}

// Decision 7: the session transition table, docs/MatchingRules.md Rule 7.7.
// Auction.tla's LegalEdges plus the edges the engine's callers need: the
// opening auction (PreOpen -> AuctionOpen -> Continuous), an intraday call
// auction (Continuous <-> AuctionOpen, the BCS batch arm), a close with no
// closing auction (Continuous -> PostClose), an auction or a halt running
// into the close, and the next day's PreOpen. A halt is a pause, not a
// route: it resumes only to the state it was entered from, so it cannot
// carry a closed or auctioning book into Continuous around the table
// (Auction.tla NoReopenAfterClose). Precondition: bookLock_ held.
bool OrderBook::transitionAllowed(TradingState to, uint32_t tradingDate) const {
    using T = TradingState;
    if (to == T::Halted) return true;  // any state may halt
    switch (tradingState_) {
    case T::PreOpen:      return to == T::Continuous || to == T::AuctionOpen;
    case T::AuctionOpen:  return to == T::Continuous || to == T::AuctionClose;
    case T::Continuous:
        return to == T::AuctionOpen || to == T::AuctionClose || to == T::VolatilityAuction ||
               to == T::PostClose || (to == T::PreOpen && !sessionBegun_);  // boot
    case T::AuctionClose: return to == T::PostClose;
    case T::VolatilityAuction:
        return to == T::Continuous || to == T::AuctionClose || to == T::PostClose;
    case T::Halted:       return to == preHaltState_ || to == T::PostClose;
    case T::PostClose:  // the next session, on a later date
        return to == T::PreOpen && tradingDate != 0 &&
               (sessionDate_ == 0 || tradingDate > sessionDate_);
    }
    return false;
}

// Precondition: bookLock_ held. False only when the table refuses the edge;
// a reopen whose elections trip the breaker was applied, and returns true
// though the book is then in VolatilityAuction.
bool OrderBook::setTradingStateLocked(TradingState s, uint32_t tradingDate, RecordFn record) {
    // No-op transitions don't emit events; recorded as they always were, a
    // record replay ignores.
    if (tradingState_ == s) return !record || record();
    if (!replayMode_ && !transitionAllowed(s, tradingDate)) {
        obSink().log(obEvent("trading_state_refused", LogSeverity::Warn)
                         .kv("symbol", (long long)symbolId_)
                         .kv("from", tradingStateName(tradingState_))
                         .kv("to",   tradingStateName(s))
                         .kv("trading_date", (long long)tradingDate));
        return false;
    }
    // Write-ahead (Rule 2.7): the expiries the cross and the elections could
    // meet, then this transition's record, before anything below changes. A
    // refused record leaves the book in the state it was, as replay finds it.
    if (record) [[unlikely]] {
        sweepNow_ = 0;   // this operation's clock
        if (!recordFirst(record, 0)) return false;
    }
    if (s == TradingState::PreOpen) {
        sessionBegun_ = true;
        if (tradingDate != 0) sessionDate_ = tradingDate;
    }
    if (s == TradingState::Halted) preHaltState_ = tradingState_;  // replay too
    // H4 (AUCT-4, MATCH-12, TLA-3): leaving an accumulation state for one that
    // trades or closes IS the cross. The open used to be two calls — uncross,
    // then this, which only assigned the field — so an order that arrived in
    // between was admitted under auction rules and carried into continuous
    // trading: a bid over an ask with no trade, or a market order parked all
    // day. Running the uncross here, under the same lock as the flip, leaves
    // nothing in between. A Halt prints nothing, so it does not cross.
    if (inAuctionState() && (s == TradingState::Continuous || s == TradingState::PostClose))
        uncrossLocked();
    // A volatility auction's reopening print re-anchors the breaker reference,
    // so the post-auction bands measure from the fresh price. Here rather than
    // in resumeVolatilityAuction() so a replayed state change does it too.
    if (tradingState_ == TradingState::VolatilityAuction && s == TradingState::Continuous &&
        lastTradePrice_ > 0)
        referencePrice_ = lastTradePrice_;
    // Observability/audit contract: emit `trading_state_change` (symbol/from/to)
    // alongside the newer structured `trading.state_change` event so existing
    // monitoring and StructuredLogTest continue to observe the transition.
    obSink().log(obEvent("trading_state_change")
                     .kv("symbol", (long long)symbolId_)
                     .kv("from", tradingStateName(tradingState_))
                     .kv("to",   tradingStateName(s)));
    obSink().log(logTradingStateChange(symbolId_, tradingStateName(tradingState_), tradingStateName(s)));
    const TradingState from = tradingState_;
    tradingState_ = s;
    publishedState_.store(s, std::memory_order_release);
    // The feed's 'H': after the flip and the cross it ends, before what the new
    // state does (on-close release, the PostClose cancels, the elections, which
    // may trip the breaker again and report that change after this one).
    if (!muted_) listener_->onTradingState(TradingStateUpdate{symbolId_, from, s, nowNs()});
    if (s == TradingState::VolatilityAuction) volatilityClockStarted_ = false;  // a new dwell
    if (s == TradingState::AuctionClose) {
        releaseOnCloseOrders();
    }
    // H3 (AUCT-8, OTM-9): an on-close order is for THIS session's close. One
    // still parked at session end — the close never ran: halted over it, or a
    // volatility auction ran into it — used to wait for the next transition
    // into AuctionClose and execute at tomorrow's close, an overnight
    // position nobody asked for. Released ones are gone if the closing cross
    // ran; a close reached through a halt runs none, so its released MOCs and
    // LOCs and any parked market order are cancelled as an empty cross would.
    if (s == TradingState::PostClose) {
        cancelAuctionMarketOrders();
        cancelLocOrders();
        while (!onCloseOrders_.empty()) {
            const size_t last = onCloseOrders_.size() - 1;
            Order* o = onCloseOrders_[last];
            cancelOrderImpl(o->id);  // untrackOrder drops it from the list
            if (onCloseOrders_.size() > last && onCloseOrders_[last] == o)
                onCloseOrders_.erase_swap(last);  // not in the lookup: just drop it
        }
    }
    // Continuous trading resumes with the elections the book owes: those
    // latched while it could not execute them (a breaker trip mid-sweep) and
    // those the reopening cross printed through. They used to wait for the
    // next incoming order, which may never come. Replay runs this too, so a
    // restart elects the same orders at the same transition. Any state may
    // reach Continuous here; a halt resumed into it owes the same.
    if (s == TradingState::Continuous) {
        sweepNow_ = 0;   // this operation's expiry clock, not the last one's
        runTriggerSweeps(0);
    }
    return true;
}

// Drop `order` from every tracking list that holds a raw pointer to it.
//
// These lists outlive the orders they point at, so an entry left behind after
// the order returns to the pool is a dangling pointer — the next sweep over
// that list dereferences freed memory and frees it a second time. Cancel has
// always done this; the fill path did not, which is the bug this exists to
// stop from recurring: any site that returns an order to the pool calls this
// first, whether the order died by cancel, fill, expiry or uncross.
//
// Type-gated on purpose. erase_value is an O(n) scan of up to 16384 entries,
// which must not run on the matching hot path for the plain Limit orders that
// are never in any of these lists.
// Structural invariant: the price-level lists and orderLookup_ must describe
// exactly the same set of live orders. Every drift this engine has had showed
// up here first — a node linked into two levels (freed once, dangling in the
// other), or a node erased from the lookup but left linked (depth that
// overstates what the book can actually trade).
bool OrderBook::validateIntegrity(std::string* err) const {
    std::unique_lock<std::mutex> lock(bookLock_);

    std::set<OrderId> seen;
    std::string problem;

    auto checkSide = [&](const FlatPriceMap& book, Side side, const char* label) {
        book.forEachLevel([&](Price levelPrice, const OrderList& level) {
            // The level's maintained displayed totals must equal a walk of it
            // (PERF-1): every path that changes a resting order's display
            // has to tell its level, and this is where one that forgot shows.
            Quantity shownQty = 0;
            uint32_t shownCount = 0;
            for (const Order* o = level.front(); o; o = o->next) {
                if (o->isHidden) continue;
                shownQty += displayQuantity(*o);
                ++shownCount;
            }
            if (problem.empty() &&
                (shownQty != level.visibleQty() || shownCount != level.visibleCount())) {
                problem = std::string(label) + " level " + std::to_string(levelPrice)
                        + " carries displayed totals " + std::to_string(level.visibleQty())
                        + " in " + std::to_string(level.visibleCount())
                        + " orders, but its orders display " + std::to_string(shownQty)
                        + " in " + std::to_string(shownCount);
            }
            for (Order* o = level.front(); o; o = o->next) {
                if (!problem.empty()) return;
                auto fail = [&](const std::string& why) {
                    problem = std::string(label) + " level " + std::to_string(levelPrice)
                            + ": order #" + (o ? std::to_string(o->id) : std::string("?"))
                            + " " + why;
                };
                if (!seen.insert(o->id).second) {
                    fail("appears in the book more than once (double-linked node)");
                    return;
                }
                auto* looked = orderLookup_.find(o->id);
                if (!looked) {
                    fail("is linked in the book but absent from orderLookup_");
                    return;
                }
                if (*looked != o) {
                    fail("is linked in the book but orderLookup_ maps its id elsewhere");
                    return;
                }
                if (!o->inBook) {
                    fail("is linked in the book with inBook == false");
                    return;
                }
                if (o->price != levelPrice) {
                    fail("sits at the wrong price level (order says "
                         + std::to_string(o->price) + ")");
                    return;
                }
                if (o->side != side) {
                    fail("is on the wrong side of the book");
                    return;
                }
                if (o->remainingQty == 0) {
                    fail("rests with remainingQty == 0");
                    return;
                }
                if (o->visibleQty > o->remainingQty) {
                    fail("shows visibleQty " + std::to_string(o->visibleQty) +
                         " > remainingQty " + std::to_string(o->remainingQty));
                    return;
                }
            }
        });
    };

    checkSide(bids_, Side::Buy, "bid");
    if (problem.empty()) checkSide(asks_, Side::Sell, "ask");

    // Continuous matching never leaves the touch crossed or locked; the
    // auction states are where crossing orders legitimately accumulate.
    if (problem.empty() && tradingState_ == TradingState::Continuous &&
        !bids_.empty() && !asks_.empty() && bids_.bestPrice() >= asks_.bestPrice()) {
        problem = "book is crossed in Continuous: best bid " + std::to_string(bids_.bestPrice()) +
                  " >= best ask " + std::to_string(asks_.bestPrice());
    }

    // The other direction: anything orderLookup_ calls resting must be linked.
    // And on every live order, parked ones included, fills and leaves make up
    // its size: cumQty is recorded, not derived, so a path that moves one
    // without the other — an overfill, a phantom fill — shows up here.
    if (problem.empty()) {
        orderLookup_.forEach([&](OrderId id, Order* o) {
            if (!problem.empty() || !o) return;
            if (o->inBook && seen.find(id) == seen.end()) {
                problem = "order #" + std::to_string(id) +
                          " has inBook == true but is not linked into any price level";
            } else if (o->cumQty + o->remainingQty != o->initialQty) {
                problem = "order #" + std::to_string(id) + " has cumQty " +
                          std::to_string(o->cumQty) + " + remainingQty " +
                          std::to_string(o->remainingQty) + " != initialQty " +
                          std::to_string(o->initialQty);
            }
        });
    }

    // Parked stops and trailing stops are elected in list order, which is
    // arrival order (Rule 5.7): a removal must not reorder them.
    auto checkArrivalOrder = [&](const auto& list, const char* label) {
        for (size_t i = 1; problem.empty() && i < list.size(); ++i)
            if (list[i - 1]->arrivalSeq >= list[i]->arrivalSeq)
                problem = std::string(label) + " list out of arrival order at #" +
                          std::to_string(list[i]->id);
    };
    if (problem.empty()) checkArrivalOrder(stopOrders_, "stop");
    if (problem.empty()) checkArrivalOrder(trailingStopOrders_, "trailing-stop");

    if (!problem.empty()) {
        if (err) *err = problem;
        return false;
    }
    return true;
}

void OrderBook::untrackOrder(Order* order) {
    if (!order) return;
    // Whatever it still had working leaves with it (STP-10): cancel, kill,
    // expiry, DAY and on-close sweeps, STP cuts, IOC/FOK/market remainders.
    // A full fill reaches here at zero.
    releaseWorking(*order, order->remainingQty);
    switch (order->type) {
        case OrderType::Stop:
        case OrderType::StopLimit:
        case OrderType::MIT:
            stopOrders_.erase_value_ordered(order);
            break;
        case OrderType::TrailingStop:
            trailingStopOrders_.erase_value_ordered(order);
            break;
        case OrderType::Pegged:
            peggedOrders_.erase_value_ordered(order);
            break;
        case OrderType::MOC:
            // An MOC moves from onCloseOrders_ into auctionMarketOrders_ when
            // the closing cross releases it, so it can be sitting in either.
            onCloseOrders_.erase_value_ordered(order);
            locActiveIds_.erase_value(order->id);
            auctionMarketOrders_.erase_value_ordered(order);
            break;
        case OrderType::LOC:
            onCloseOrders_.erase_value_ordered(order);
            locActiveIds_.erase_value(order->id);
            break;
        case OrderType::Market:
            // A market order submitted during an auction parks here until the
            // uncross. Missing this was a live dangling pointer: cancelling a
            // parked market order freed it while auctionMarketOrders_ kept
            // pointing at the slot, the pool re-handed that slot to an
            // unrelated new order, and the next uncross() repriced THAT order
            // and addToBook'd it a second time — one node in two price levels.
            auctionMarketOrders_.erase_value_ordered(order);
            break;
        default:
            break;
    }
}

void OrderBook::cancelOrderImpl(OrderId orderId) {
    auto* orderPtr = orderLookup_.find(orderId);
    if (!orderPtr) [[unlikely]] return;

    Order* order = *orderPtr;
    if (!order) return;
    // No ordersSubmitted++ here: a cancel is not a submission. Counting it
    // inflated getOTR() (and the /otr admin endpoint) on every cancel, so a
    // participant that quotes and pulls normally reads as an OTR abuser.
    // Submissions are counted once, at admission (recordOrderSubmit).

    untrackOrder(order);

    // Capture before removeFromBook clears the flag. A parked order was never
    // displayed at this price, so cancelling it changes no visible level and
    // must not publish a Delete for one.
    const bool wasDisplayed = order->inBook && !order->isHidden;
    removeFromBook(order);

    if (wasDisplayed)
        notifyMarketData(MarketDataUpdate::Action::Delete, order->side, order->price);

    notifyOrderUpdate(orderId, OrderStatus::Cancelled, order->cumQty, 0);
    obSink().log(logOrderCancelled(orderId, symbolId_, order->participantId));

    orderLookup_.erase(orderId);
    orderPool_.deallocate(order);
}

// ─── Modify (quantity reduction only, preserves time priority) ───────────────

bool OrderBook::modifyOrder(OrderId orderId, Quantity newQty,
                            ParticipantId requester) {
    RejectReason ignored = RejectReason::None;
    return modifyOrder(orderId, newQty, ignored, requester);
}

bool OrderBook::modifyOrder(OrderId orderId, Quantity newQty, RejectReason& reason,
                            ParticipantId requester, RecordFn record) {
    std::unique_lock<std::mutex> lock(bookLock_);
    reason = RejectReason::None;

    auto* orderPtr = orderLookup_.find(orderId);
    if (!orderPtr) [[unlikely]] { reason = RejectReason::OrderNotFound; return false; }

    Order* order = *orderPtr;
    if (!order) { reason = RejectReason::OrderNotFound; return false; }

    if (!ownedBy(orderId, requester)) [[unlikely]] {
        reason = RejectReason::NotOrderOwner;
        return false;
    }

    // Zero is arithmetically a reduction and is not a modify. Applied, it left
    // the order LINKED IN ITS LEVEL at zero quantity, and the two match
    // algorithms then failed differently: price-time published a TRADE OF
    // QUANTITY ZERO to the tape and to both participants before dropping the
    // order (so an aggressor expecting the displayed 50 received nothing), and
    // pro-rata hit `if (totalLevelQty == 0) { opposite.eraseBest(); continue; }`
    // — where eraseBest correctly declines to deactivate a level that still
    // holds orders, making it a no-op, so the matching thread spun forever on
    // the same zero total. One symbol permanently dead per malformed amendment.
    //
    // A client that means "remove it" has cancel. cancelReplace has refused this
    // same quantity since it was written; this path just never asked.
    if (newQty == 0) [[unlikely]] { reason = RejectReason::InvalidQuantity; return false; }

    if (newQty < order->remainingQty) {
        const Quantity cut = order->remainingQty - newQty;
        if (const RejectReason r = admitAmend(*order, order->price, order->initialQty - cut, newQty);
            r != RejectReason::None) [[unlikely]] {
            reason = r;
            return false;
        }
        if (record && !record()) [[unlikely]] {   // a reduce reserved nothing
            reason = RejectReason::JournalHalted;
            return false;
        }
        releaseWorking(*order, cut);
        const Quantity displayBefore = displayQuantity(*order);
        // newQty is the new LEAVES; the total drops by the same cut. Leaving
        // initialQty alone used to report the cut as a fill (GTDIFF-1).
        order->initialQty -= order->remainingQty - newQty;
        order->remainingQty = newQty;
        // Preserve the iceberg invariant visibleQty <= remainingQty (the same
        // clamp the match loop applies). Without it a modify-down below the
        // current slice leaves the order displaying more than it can deliver.
        if (order->type == OrderType::Iceberg)
            order->visibleQty = std::min(order->visibleQty, order->remainingQty);
        restateLevel(*order, displayBefore);
        const Quantity displayAfter = displayQuantity(*order);

        if (!order->isHidden) {
            notifyMarketData(MarketDataUpdate::Action::Modify, order->side, order->price);
            // Only the displayed shrink is public. A modify-down that consumes
            // an iceberg's reserve without touching its slice changes nothing
            // the market can see, so it emits nothing.
            if (displayAfter < displayBefore)
                notifyBookVisible(BookVisibleUpdate::Action::Reduce, order->id,
                                  order->side, order->price,
                                  displayBefore - displayAfter);
        }
        return true;
    }

    // Found, but newQty is not a reduction. Growing in place would forfeit time
    // priority anyway, so that is a cancel-replace, not a modify — and
    // answering OrderNotFound told the client its live order had vanished.
    reason = RejectReason::InvalidQuantity;
    return false;
}

// ─── Cancel/Replace (full amendment, price change loses priority) ────────────

bool OrderBook::cancelReplace(OrderId orderId, Price newPrice, Quantity newQty,
                              ParticipantId requester) {
    RejectReason ignored = RejectReason::None;
    return cancelReplace(orderId, newPrice, newQty, ignored, requester);
}

bool OrderBook::cancelReplace(OrderId orderId, Price newPrice, Quantity newQty,
                              RejectReason& reason, ParticipantId requester,
                              RecordFn record) {
    std::unique_lock<std::mutex> lock(bookLock_);
    const uint64_t arrivalBefore = nextArrival_;
    const bool applied =
        cancelReplaceLocked(orderId, newPrice, newQty, reason, requester, record);
    endRecordedApply();
    // Not journaled when refused, so no age used, as addOrder.
    if (!applied) [[unlikely]] nextArrival_ = arrivalBefore;
    return applied;
}

bool OrderBook::cancelReplaceLocked(OrderId orderId, Price newPrice, Quantity newQty,
                                    RejectReason& reason, ParticipantId requester,
                                    RecordFn record) {
    sweepNow_ = 0;
    reason = RejectReason::OrderNotFound;

    auto* orderPtr = orderLookup_.find(orderId);
    if (!orderPtr) [[unlikely]] return false;

    Order* order = *orderPtr;
    if (!order) return false;

    if (!ownedBy(orderId, requester)) [[unlikely]] {
        reason = RejectReason::NotOrderOwner;
        return false;
    }

    if (newQty == 0) [[unlikely]] { reason = RejectReason::InvalidQuantity; return false; }
    if (newPrice <= 0) [[unlikely]] { reason = RejectReason::InvalidPrice; return false; }

    // Parked order types (Stop, StopLimit, TrailingStop, Pegged) live in
    // their own tracking lists and not in the priced book. cancelReplace
    // is defined for in-book orders and would leave a parked order in
    // both its tracking list AND the book if applied — leading to a
    // double-deallocate when the trigger path fires later. Refuse the
    // operation; clients should cancel + add fresh for these types.
    if (order->type == OrderType::Stop ||
        order->type == OrderType::StopLimit ||
        order->type == OrderType::TrailingStop ||
        order->type == OrderType::Pegged) [[unlikely]] {
        reason = RejectReason::OrderTypeNotAllowedInState;
        return false;
    }

    // A parked order is not a resting order. MOC, LOC-before-release and a
    // market order held for an auction all live in their own tracking list
    // with inBook == false, waiting to be released into the book later.
    // Repricing one used to run the resting-order path below — removeFromBook
    // (a silent no-op, it was never in the book) and then addToBook — which
    // put a parked order into the LIVE book while it was still queued for
    // release. releaseOnCloseOrders() then handed that same node to uncross(),
    // which addToBook'd it a second time: one node linked into two price
    // levels at once. The uncross freed it via one level and left the other
    // pointing at freed memory, so the next match() over that level freed it
    // again — a double free, and before that a book whose level totals
    // disagreed with their own contents.
    //
    // Gate on the invariant rather than extending the type list above: that
    // list has already drifted once (it never covered MOC/LOC), and inBook is
    // the property that actually decides whether the code below is valid.
    if (!order->inBook) [[unlikely]] {
        reason = RejectReason::OrderTypeNotAllowedInState;
        return false;
    }

    // newQty is the order's new TOTAL (FIX OrderQty), executed shares
    // included (1.5-E1, MATCH-4). It used to become the leaves with the size
    // left alone: 100 with 60 filled, replaced "to 100", executed 160. A total
    // that does not exceed what already executed leaves nothing to work, so it
    // is refused rather than read as a cancel.
    if (newQty <= order->cumQty) [[unlikely]] {
        reason = RejectReason::InvalidQuantity;
        return false;
    }
    // The display size does not change on a replace, so a total grown past
    // displayQty * kMaxIcebergSlices is the admission floor bypassed (MATCH-19).
    if (order->type == OrderType::Iceberg &&
        order->displayQty < minIcebergDisplay(newQty)) [[unlikely]] {
        reason = RejectReason::InvalidDisplayQty;
        return false;
    }

    // H2: a replace is a fresh admission decision. Previously cancelReplace
    // ran only the qty/price sanity checks above, so it bypassed the trading
    // state gate, risk limits (hence arbitrary quantity increases), the LULD
    // price band, the circuit breaker, and — most seriously — the PostOnly
    // would-cross test, letting a repriced PostOnly match as an AGGRESSOR.
    // (Pool pressure is not in this list: cancelReplace reuses the existing
    // Order and never calls orderPool_.allocate(), so there is nothing to
    // shed.) Rejecting leaves the original order untouched and resting.
    if (const RejectReason admit =
            checkAdmission(order->participantId, order->side, newPrice, newQty,
                           order->type, /*riskChecksBypassed=*/false);
        admit != RejectReason::None) [[unlikely]] {
        // Was flattened to a bare false, so every admission failure — risk
        // limit, price band, breaker, post-only would-cross — reached the
        // client as "order not found".
        reason = admit;
        return false;
    }
    const Quantity newLeaves = newQty - order->cumQty;
    // Rule 9.5 on a replace (MR-5). An order that has not executed and carries
    // a minimum (one that rested through an auction, which does not apply it)
    // trades at least that much on the replace's sweep, or nothing: a sweep
    // that would fill less is refused with the liquidity screen's reason.
    // Screened before admitAmend, which reserves any growth: refused after it,
    // the growth stayed reserved with nothing working behind it.
    if (order->minQty > 0 && order->cumQty == 0 && newPrice != order->price &&
        !inAuctionState()) [[unlikely]] {
        Order probe = *order;
        probe.price = newPrice;
        probe.remainingQty = newLeaves;
        const Quantity fills = sweepFillQty(probe);
        if (fills > 0 && fills < order->minQty) {
            reason = RejectReason::FOKInsufficientLiquidity;
            return false;
        }
    }
    if (const RejectReason r = admitAmend(*order, newPrice, newQty, newLeaves);
        r != RejectReason::None) [[unlikely]] {
        reason = r;
        return false;
    }
    // The expiries its sweep could meet go first, recorded, then its own
    // record (recordFirst): recorded after it, replay traded the maker.
    if (record && !recordFirst(record, orderId)) [[unlikely]] {
        // Refused after admitAmend reserved any growth: give it back.
        if (newLeaves > order->remainingQty) releaseWorking(*order, newLeaves - order->remainingQty);
        reason = RejectReason::JournalHalted;
        return false;
    }
    if (newLeaves < order->remainingQty) releaseWorking(*order, order->remainingQty - newLeaves);

    reason = RejectReason::None;
    order->initialQty = newQty;
    Price oldPrice = order->price;
    bool priceChanged = (newPrice != oldPrice);

    if (priceChanged) {
        removeFromBook(order);
        if (!order->isHidden) {
            notifyMarketData(MarketDataUpdate::Action::Delete, order->side, oldPrice);
            // Stop displaying it BEFORE the match below. While repriced the
            // order is off the book and acts as an aggressor, so its fills
            // must surface through the resting maker's execution only — as
            // any aggressor's do. Publishing them against the stale entry
            // reported the trade a second time, at the pre-replace size.
            notifyBookVisible(BookVisibleUpdate::Action::Remove, order->id,
                              order->side, oldPrice, 0);
        }

        order->price = newPrice;
        order->remainingQty = newLeaves;
        order->arrivalSeq = nextArrival_++;
        const Quantity cumBefore = order->cumQty;
        // The new leaves are told before the sweep below, so the fills it
        // makes count down from them. Told after (by the engine), those fills
        // carried the pre-replace leaves.
        notifyOrderUpdate(orderId, order->status, order->cumQty, order->remainingQty);

        // Check if new price crosses — if so, match first
        bool wouldCross = false;
        if (order->side == Side::Buy)
            wouldCross = !asks_.empty() && newPrice >= asks_.bestPrice();
        else
            wouldCross = !bids_.empty() && newPrice <= bids_.bestPrice();

        // In an auction state the repriced order rests, crossed or not, and
        // waits for the uncross like every other order (H4, MATCH-6). Decided
        // before the match: one the breaker stops still runs the sweeps
        // below, which latch what its in-band prints elected.
        const bool inAuction = inAuctionState();
        Price firstPrint = 0;
        if (wouldCross && !inAuction) firstPrint = sweep(order);

        // A repriced order acts as an aggressor, so it can self-cross too.
        // Otherwise the same tail as addOrder; addToBook re-slices an iceberg
        // against what the match left.
        if (!finalizeIfStpCancelled(order))
            finalizeRemainingQty(order, orderId, order->side, newPrice, order->type, cumBefore);

        // As addOrder, and for the same reason after the tail: a replace that
        // printed through a stop's trigger never elected it (MATCH-5).
        if (!inAuction) runTriggerSweeps(firstPrint);
    } else {
        // Same price
        const Quantity displayBefore = displayQuantity(*order);
        if (newLeaves < order->remainingQty) {
            // Shrink in place: the order keeps its queue position, so this is
            // a reduction rather than a re-add. Same shape as modifyOrder —
            // and it needs the same order-level event, or the displayed feed
            // keeps the old size forever while the L2 feed sees the modify.
            order->remainingQty = newLeaves;
            if (order->type == OrderType::Iceberg)
                order->visibleQty = std::min(order->visibleQty, order->remainingQty);
            restateLevel(*order, displayBefore);
            const Quantity displayAfter = displayQuantity(*order);
            if (!order->isHidden && displayAfter < displayBefore)
                notifyBookVisible(BookVisibleUpdate::Action::Reduce, order->id,
                                  order->side, order->price,
                                  displayBefore - displayAfter);
        } else {
            // Same or larger leaves: re-add at the back, which loses time
            // priority — a growth must not jump the queue it joined smaller.
            removeFromBook(order);
            order->remainingQty = newLeaves;
            order->arrivalSeq = nextArrival_++;
            if (!addToBook(order)) {  // re-announces: back of the queue, new size
                notifyOrderUpdate(orderId, OrderStatus::Cancelled, order->cumQty, 0);
                if (!order->isHidden)
                    notifyMarketData(MarketDataUpdate::Action::Delete, order->side, order->price);
                untrackOrder(order);
                orderLookup_.erase(orderId);
                orderPool_.deallocate(order);
                return true;
            }
        }
        if (!order->isHidden)
            notifyMarketData(MarketDataUpdate::Action::Modify, order->side, order->price);
        notifyOrderUpdate(orderId, order->status, order->cumQty, order->remainingQty);
    }

    return true;
}

// ─── Kill Switch ─────────────────────────────────────────────────────────────

uint64_t OrderBook::cancelAllForParticipant(ParticipantId participantId) {
    std::unique_lock<std::mutex> lock(bookLock_);

    // Scan the live book. This used to consult a per-participant index
    // (participantOrders_), which was wrong three ways at once: it was a
    // FixedVector<OrderId, 4096> whose push_back return was ignored, so once
    // full it silently stopped recording; cancelOrderImpl never removed from
    // it, so it filled with the ids of long-dead orders; and the sweep copied
    // only its first 4096 entries before clearing the whole thing. For any
    // participant past 4096 lifetime orders in a book that combination
    // cancelled nothing — every id filtered out by contains() — while leaving
    // their live orders resting AND untracked, so a second call could not find
    // them either. An engaged kill switch that silently leaves orders working
    // is worse than one that fails loudly.
    //
    // orderLookup_ is the authoritative record, so ask it directly and drop the
    // index entirely. ponytail: O(lookup capacity) per sweep instead of O(live
    // orders for this participant). The kill switch is a rare control-plane
    // operation and correctness beats speed here; this is also exactly what the
    // OB_LEAN_MODE build already did.
    constexpr size_t kBatch = 4096;
    uint64_t count = 0;
    OrderId ids[kBatch];

    // Re-scan until a pass finds nothing: one pass caps out at kBatch, and
    // cancelOrderImpl mutates orderLookup_, so collect then cancel.
    for (;;) {
        size_t n = 0;
        orderLookup_.forEach([&](OrderId id, Order* order) {
            if (order && order->participantId == participantId && n < kBatch) {
                ids[n++] = id;
            }
        });
        if (n == 0) break;
        for (size_t i = 0; i < n; ++i) {
            if (orderLookup_.contains(ids[i])) {
                cancelOrderImpl(ids[i]);  // already holding the lock
                ++count;
            }
        }
    }

    return count;
}

// ─── Time-based expiry ───────────────────────────────────────────────────────

void OrderBook::expireOrders(uint64_t currentTime, const ExpireFn& onExpire) {
    bool refused = false;
    size_t expired = 0;
    do {   // a batch at a time, and between two a waiting read gets in
        std::unique_lock<std::mutex> lock(bookLock_);
        if (currentTime < earliestExpiry_) return;   // nothing is due: no walk
        expired = expireDueLocked(currentTime, onExpire, refused);
        lock.unlock();
        letReadersIn();
    } while (expired == kMaxExpiryBatch && !refused);
}

// Precondition: bookLock_ held. See the declaration.
size_t OrderBook::expireDueLocked(uint64_t currentTime, const ExpireFn& onExpire,
                                  bool& refused, OrderId except) {
    // Collect expired order IDs into stack buffer (avoids heap allocation)
    OrderId toExpire[kMaxExpiryBatch];
    size_t expireCount = 0;
    uint64_t earliestLeft = UINT64_MAX;   // of the orders this pass leaves

    orderLookup_.forEach([&](OrderId id, Order* order) {
        if (!order || expireCount >= kMaxExpiryBatch || order->expiryTime == 0) return;
        if (order->timeInForce != TimeInForce::GTD && order->timeInForce != TimeInForce::DAY)
            return;   // the field means nothing to it
        if (currentTime >= order->expiryTime && id != except)
            toExpire[expireCount++] = id;
        else
            earliestLeft = std::min(earliestLeft, order->expiryTime);
    });

    for (size_t i = 0; i < expireCount; ++i) {
        // Recorded (e.g. journaled) BEFORE the cancel; a refused record leaves
        // this order and the rest, as the disk has them.
        if (onExpire && !onExpire(toExpire[i])) {
            refused = true;
            return i;
        }
        cancelOrderImpl(toExpire[i]);          // already holding the lock
    }
    // Every order seen and every due one gone: the bound is exact again.
    if (expireCount < kMaxExpiryBatch) earliestExpiry_ = earliestLeft;
    return expireCount;
}

// The clock is read once per operation (sweepNow_). Expired at expiryTime
// itself, as the sweep counts it.
bool OrderBook::expiredNow(const Order& o) const {
    // Replay, and an operation past its own record (recordFirst), never read
    // the clock: what expired before the record was cancelled ahead of it.
    if (replayMode_ || recordedApply_ ||
        (o.timeInForce != TimeInForce::GTD && o.timeInForce != TimeInForce::DAY))
        return false;
    if (sweepNow_ == 0) sweepNow_ = expiryClockNow();
    return sweepNow_ >= o.expiryTime;
}

uint64_t OrderBook::expiryClockNow() const {
    if (expiryClock_) return expiryClock_();
    // Wall-clock ns since the Unix epoch, expiryTime's unit (MatchingEngine::expiryNow).
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count());
}

// Reached only by an operation without a record (no journal, or a caller that
// records after it: not write-ahead); one with a record expired every due
// order before that record (recordFirst) and reads no clock after it. Without
// a record nothing is refused: the cancel is applied whatever onExpire says,
// as the rest of the operation is.
void OrderBook::expireMaker(Order* o) {
    const OrderId id = o->id;
    if (onLazyExpire_) (void)onLazyExpire_(id);   // journal BEFORE the cancel, as the sweep does
    cancelOrderImpl(id);
}

// ─── Stop Order Triggers ─────────────────────────────────────────────────────

// The election is the owner's news, told once: when the latch goes from clear
// to set, before any fill the elected order makes. A latched election that
// waits for budget or for Continuous was already told. A restored latch
// (restoreStopElection) sets the flag directly and tells nobody again.
void OrderBook::latchElection(Order& order) {
    if (order.isStopTriggered) return;
    order.isStopTriggered = true;
    notifyOrderUpdate(order.id, OrderStatus::Triggered, order.cumQty, order.remainingQty);
}

void OrderBook::checkStopOrders(Price lowPrint, Price highPrint) {
    if (stopOrders_.empty()) [[unlikely]] return;

    // ponytail: the scan is O(all resting stops) on every sweep, ~1.8 ns each
    // here, so a full 16384-entry stopOrders_ costs ~30 us of pure scanning
    // whether or not anything is elected — and the sweep runs on every order
    // once the book has ever traded, not only on orders that print. That is a
    // SECOND latency term, independent of the execution bound below, and this
    // is its ceiling. Upgrade path if it matters: index stopOrders_ by trigger
    // price (two price-ordered buckets, buy-side and sell-side) so a sweep
    // touches only the stops the print actually reached.

    // Executions performed in THIS sweep, against kMaxStopExecutionsPerSweep.
    // Elections beyond the cap are latched, not dropped — see the constant.
    size_t executed = 0;

    // Index-based iteration; an executed stop leaves with erase_ordered, so the
    // rest keep arrival order and the next one slides into slot i.
    size_t i = 0;
    while (i < stopOrders_.size()) {
        Order* order = stopOrders_[i];

        // Already elected by an earlier sweep that ran out of execution budget.
        // The election is NOT re-decided here: a stop elected by a print that
        // went through its level must fire even if the price has since come
        // back, or the bound would silently cancel it instead of deferring it.
        bool triggered = order->isStopTriggered;

        if (!triggered)
            triggered = reachesTrigger(order->type, order->side, order->stopPrice,
                                       lowPrint, highPrint);

        if (triggered) {
            // Latch the election before deciding whether there is budget to act
            // on it, so the deferred ones are the SAME set this print elected.
            latchElection(*order);

            if (executed >= kMaxStopExecutionsPerSweep ||
                tradingState_ != TradingState::Continuous) [[unlikely]] {
                // Out of budget, or an earlier election in this sweep tripped
                // the breaker: leave it parked and latched. The next sweep in
                // Continuous (every addOrder runs one once the book has traded)
                // executes it, and its prints face the band then (MR-2). It
                // stays cancellable by its owner until then.
                ++i;
                continue;
            }
            ++executed;

            if (order->type == OrderType::StopLimit) {
                order->type = OrderType::Limit;
                order->price = order->stopLimitPrice;
            } else {
                order->type = OrderType::Market;   // Stop and MIT fire a market order
            }

            stopOrders_.erase_ordered(i);
            sweep(order);

            // A triggered stop becomes an aggressor and can self-cross.
            // erase_ordered already moved the next element here, so `continue`
            // without incrementing i, exactly as the tail of this block does.
            if (finalizeIfStpCancelled(order)) continue;

            // The same tail as addOrder (MATCH-8): this sweep's hand-copied one
            // freed a full fill with no Filled update and rested without the
            // L2 Add. A triggered Stop or MIT is now a Market order, so its
            // remainder is cancelled there rather than rested.
            finalizeRemainingQty(order, order->id, order->side, order->price, order->type);
            // Don't increment i — erase_ordered moved the next element here
        } else {
            ++i;
        }
    }
}

// ─── Trailing Stop Updates ───────────────────────────────────────────────────

void OrderBook::updateTrailingStops(Price firstPrint, Price lastPrint) {
    if (trailingStopOrders_.empty()) [[unlikely]] return;

    // Same fan-out bound as checkStopOrders: one print can elect every trailing
    // stop at once, and each election is a full match(). See
    // kMaxStopExecutionsPerSweep.
    size_t executed = 0;

    size_t i = 0;
    while (i < trailingStopOrders_.size()) {
        Order* order = trailingStopOrders_[i];

        // Latched by an earlier sweep that ran out of budget. Skipping the
        // ratchet as well as the trigger test is the point: a deferred election
        // whose trail kept following the price could stop qualifying, which
        // would cancel it rather than defer it.
        bool triggered = order->isStopTriggered;

        // The first print, then the last: the sweep printed monotonically from
        // one to the other, so this is the ratchet and the trigger in the
        // order the prices traded.
        for (const Price lastTradePrice : {firstPrint, lastPrint}) {
            if (triggered) break;
            if (order->side == Side::Buy) {
                if (lastTradePrice < order->trailRefPrice) {
                    order->trailRefPrice = lastTradePrice;
                    order->stopPrice = order->trailRefPrice + order->trailAmount;
                }
                if (lastTradePrice >= order->stopPrice) triggered = true;
            } else {
                if (lastTradePrice > order->trailRefPrice) {
                    order->trailRefPrice = lastTradePrice;
                    // Floor at 0 (see addOrder TrailingStop init).
                    order->stopPrice = (order->trailAmount <= order->trailRefPrice)
                                       ? order->trailRefPrice - order->trailAmount : 0;
                }
                if (lastTradePrice <= order->stopPrice) triggered = true;
            }
        }

        if (triggered) {
            latchElection(*order);

            if (executed >= kMaxStopExecutionsPerSweep ||
                tradingState_ != TradingState::Continuous) [[unlikely]] {  // as checkStopOrders
                ++i;
                continue;
            }
            ++executed;

            order->type = OrderType::Limit;
            order->price = order->stopPrice;
            trailingStopOrders_.erase_ordered(i);
            sweep(order);

            if (finalizeIfStpCancelled(order)) continue;

            finalizeRemainingQty(order, order->id, order->side, order->price, order->type);
        } else {
            ++i;
        }
    }
}

// ─── Pegged Order Re-pricing ─────────────────────────────────────────────────

void OrderBook::updatePeggedOrders() {
    size_t i = 0;
    while (i < peggedOrders_.size()) {
        Order* order = peggedOrders_[i];

        // Check if order was removed
        auto* lookupPtr = orderLookup_.find(order->id);
        if (!lookupPtr || *lookupPtr != order) {
            peggedOrders_.erase_ordered(i);
            continue;
        }

        // Clamped, not matched: a reprice that reaches the opposite touch stops
        // one unit behind it (STP-13).
        const Price newPrice = behindOppositeTouch(
            order->side, pegPrice(order->side, order->price, order->pegType, order->pegOffset));

        if (newPrice != order->price && newPrice > 0) {
            // A peg moving is a depth change at two levels, and it happens
            // without any client action — nothing else would tell a subscriber.
            // Unpublished, every incremental consumer kept showing the order at
            // a price it had left, indefinitely.
            const Price oldPrice = order->price;
            removeFromBook(order);
            order->price = newPrice;
            order->arrivalSeq = nextArrival_++;
            const bool rested = addToBook(order);
            if (!order->isHidden) {
                notifyMarketData(MarketDataUpdate::Action::Delete, order->side, oldPrice);
                if (rested)
                    notifyMarketData(MarketDataUpdate::Action::Add, order->side, newPrice);
            }
            if (!rested) {
                // Off the book at its old price and not on it at the new one:
                // finish it rather than leave it live in no level (MATCH-11).
                notifyOrderUpdate(order->id, OrderStatus::Cancelled, order->cumQty, 0);
                untrackOrder(order);  // erases slot i, as erase_ordered(i) does
                orderLookup_.erase(order->id);
                orderPool_.deallocate(order);
                continue;
            }
        }

        ++i;
    }
}

// ─── Analytics ───────────────────────────────────────────────────────────────

void OrderBook::updateAnalytics(Price price, Quantity qty, ParticipantId p1, ParticipantId p2) {
    double tradeValue = static_cast<double>(price) * qty;
    // Saturate rather than silently wrap the uint64 VWAP denominator at extreme
    // session volume (which would diverge the next computed VWAP).
    if (qty > std::numeric_limits<Quantity>::max() - totalQty_) [[unlikely]] {
        totalQty_ = std::numeric_limits<Quantity>::max();
    } else {
        vwap_ = (vwap_ * totalQty_ + tradeValue) / static_cast<double>(totalQty_ + qty);
        totalQty_ += qty;
    }

    cumulativePrice_ += price;
    priceUpdates_++;

    if (p1 > 0) participantRisk_[OTRKey(p1, symbolId_)].tradesExecuted++;
    if (p2 > 0) participantRisk_[OTRKey(p2, symbolId_)].tradesExecuted++;
}

// ─── Uncross (Auction) ──────────────────────────────────────────────────────

// Whether `a` arrived no earlier than `b`: the auction's "incoming" order of a
// self-crossing pair. The one place the uncross asks which of two orders is
// older. Age is the per-book arrival sequence a checkpoint carries (MIDS-1);
// two orders on one book never share one, so there are no ties.
static bool arrivedNoEarlierThan(const Order& a, const Order& b) {
    return a.arrivalSeq >= b.arrivalSeq;
}
// Uses stack-allocated FixedVector to avoid heap allocation during auction.

bool OrderBook::uncross(RecordFn record) {
    std::unique_lock<std::mutex> lock(bookLock_);
    sweepNow_ = 0;   // this operation's clock
    // As a transition: the expiries, its record, then the cross (Rule 2.7).
    if (!recordFirst(record, 0)) return false;
    uncrossLocked();
    endRecordedApply();
    return true;
}

// The first order the cross at res would fill below an unmet minimum, or
// null. Mirrors the cross's allocation on each side: parked market orders in
// list order, then the levels at or through the price, best first, in queue
// order, each taking min(its leaves, what is left of the paired volume).
// Precondition: bookLock_ held.
Order* OrderBook::minQtyShortInCross(const AuctionResult& res) const {
    const Price px = res.indicativePrice;
    for (const Side side : {Side::Buy, Side::Sell}) {
        Quantity left = res.pairedVolume;
        Order* found = nullptr;
        auto take = [&](Order* o) {
            const Quantity alloc = std::min(o->remainingQty, left);
            left -= alloc;
            if (o->minQty > 0 && o->cumQty == 0 && alloc > 0 && alloc < o->minQty) found = o;
            return left > 0 && !found;
        };
        bool more = true;
        for (Order* m : auctionMarketOrders_)
            if (more && m && m->side == side) more = take(m);
        const FlatPriceMap& book = side == Side::Buy ? bids_ : asks_;
        if (more)
            book.forEachLevelWhile([&](Price p, const OrderList& level) {
                if (side == Side::Buy ? p < px : p > px) return false;
                for (Order* o : level)
                    if (!take(o)) return false;
                return true;
            });
        if (found) return found;
    }
    return nullptr;
}

// Precondition: bookLock_ held.
void OrderBook::uncrossLocked() {
    // THR-10: an order past its expiry takes no part in the cross. Replay applies
    // the cancels this journaled instead.
    if (!replayMode_ && !recordedApply_) {
        const uint64_t now = expiryClockNow();
        bool refused = false;   // without a record, as expireMaker: nothing to refuse
        while (expireDueLocked(now, onLazyExpire_, refused) == kMaxExpiryBatch && !refused) {}
    }

    // Discover the clearing price via the shared, non-destructive core —
    // the same logic computeAuctionState() publishes pre-cross, so the
    // indicative feed and the executed price can never disagree.
    // The price assumes the self-crossing pairs are gone (H5), so each pass
    // cancels the ones its plan names.
    // Rule 9.5 in the cross: an unexecuted minQty order the cross would fill
    // below its minimum is cancelled untraded, as on arrival, and the price is
    // found again without it: at the new price another pair can meet, so the
    // plan is made again too. Each pass removes one order, so it ends.
    AuctionResult res;
    for (;;) {
        std::vector<Order*> selfCrossed;
        res = planAuctionSelfCrosses(selfCrossed);
        for (Order* o : selfCrossed) stpCancelAuctionOrder(o);
        Order* shortOfMin = res.hasCross ? minQtyShortInCross(res) : nullptr;
        if (!shortOfMin) break;
        cancelOrderImpl(shortOfMin->id);
    }
    if (!res.hasCross) {
        // Nothing crosses: empty / one-sided / non-overlapping book, or
        // parked market orders with no limit prices to anchor on. Parked
        // markets cannot fill — cancel them (no-op if there are none).
        cancelAuctionMarketOrders();
        cancelLocOrders();
        return;
    }

    const Price bestUncrossPrice = res.indicativePrice;
    Quantity remainingVolume = res.pairedVolume;
    UncrossReport report;
    report.symbolId  = symbolId_;
    report.price     = bestUncrossPrice;
    report.fromState = tradingState_;

    // An auction fills against an order's FULL remaining size, not its
    // displayed slice, so an iceberg's slice has to be re-derived after every
    // fill. Two things break without this: visibleQty can end up larger than
    // remainingQty (so the L2 snapshot advertises depth that no longer
    // exists), and the order-level feed — which only ever saw the slice —
    // cannot follow a fill that exceeded it. Re-announcing the order resyncs
    // subscribers to the exact post-fill slice regardless of what the
    // execution message could express.
    auto resliceIceberg = [&](Order* o) {
        if (o->type != OrderType::Iceberg || o->remainingQty == 0) return;
        o->visibleQty = std::min(o->remainingQty, o->displayQty);
        if (!o->isHidden)
            notifyBookVisible(BookVisibleUpdate::Action::Rest, o->id, o->side,
                              o->price, displayQuantity(*o));
    };

    // H2 (AUCT-2): a parked market order outranks every limit on its side,
    // whatever the limit's price — it is the most aggressive instruction there
    // is. These used to be addToBook'd AT the clearing price, at the back of
    // that level, so a later limit there (or any limit priced through the
    // cross) filled first and the market order was cancelled unfilled.
    //
    // They stay out of the book: each side's next order is its oldest
    // unfilled parked market order, and only then the best limit. A parked
    // order that leaves during the cross has its slot nulled rather than
    // erased, so the cursors stay valid and nothing below reads freed memory.
    size_t buyCursor = 0, sellCursor = 0;
    auto nextParked = [&](Side side, size_t& cursor) -> Order* {
        for (; cursor < auctionMarketOrders_.size(); ++cursor) {
            Order* m = auctionMarketOrders_[cursor];
            if (m && m->side == side) return m;
        }
        return nullptr;
    };
    // Takes an order out of the cross: a parked one by nulling its slot, a
    // resting one through its level (retireFilled).
    auto releaseParked = [&](size_t cursor) { auctionMarketOrders_[cursor] = nullptr; };

    // Execute trades at the uncross price

    while (remainingVolume > 0) {
        OrderList* bidLevel = nullptr;
        OrderList* askLevel = nullptr;

        Order* buyer = nextParked(Side::Buy, buyCursor);
        if (!buyer) {
            if (bids_.empty() || bids_.bestPrice() < bestUncrossPrice) break;
            bidLevel = bids_.bestLevel();
            buyer = bidLevel->front();
        }
        Order* seller = nextParked(Side::Sell, sellCursor);
        if (!seller) {
            if (asks_.empty() || asks_.bestPrice() > bestUncrossPrice) break;
            askLevel = asks_.bestLevel();
            seller = askLevel->front();
        }

        if (!buyer || !seller) break;

        // No self-match here (MIDS-5): planAuctionSelfCrosses resolved every
        // same-owner pair executable at this price, and a buyer and seller
        // that meet here are both executable at it (a parked order, or a
        // limit at or through the price). The in-loop STP branch that once
        // stood here was never executed by any test or fuzz run.
        assert(!checkSMP(*buyer, *seller) && "self-cross plan missed a pair");

        Quantity fillQty = std::min({buyer->remainingQty, seller->remainingQty, remainingVolume});
        const Quantity buyerShown = displayQuantity(*buyer);
        const Quantity sellerShown = displayQuantity(*seller);

        buyer->remainingQty -= fillQty;
        buyer->cumQty += fillQty;
        seller->remainingQty -= fillQty;
        seller->cumQty += fillQty;
        remainingVolume -= fillQty;
        // As a continuous fill does; retireFilled makes an exhausted one Filled.
        // Left Accepted, a part-filled survivor said Accepted live and
        // PartiallyFilled after a restore (restoreExecutedQty).
        buyer->status = OrderStatus::PartiallyFilled;
        seller->status = OrderStatus::PartiallyFilled;

        lastTradePrice_ = bestUncrossPrice;
        if (referencePrice_ == 0) referencePrice_ = bestUncrossPrice;  // an auction result (MR-1)
        lastTradeQty_ = fillQty;
        updateAnalytics(bestUncrossPrice, fillQty, buyer->participantId, seller->participantId);
        participantRisk_[OTRKey(buyer->participantId, symbolId_)].currentExposure += static_cast<int64_t>(fillQty);
        participantRisk_[OTRKey(seller->participantId, symbolId_)].currentExposure -= static_cast<int64_t>(fillQty);

        Trade t{};
        t.tradeId = nextTradeId_++;
        t.buyOrderId = buyer->id;
        t.sellOrderId = seller->id;
        t.buyerId = buyer->participantId;
        t.sellerId = seller->participantId;
        t.price = bestUncrossPrice;
        t.quantity = fillQty;
        t.timestamp = nowNs();
        t.sequenceNumber = nextSequenceNumber_++;
        t.symbolId = symbolId_;
        t.auctionCross = true;
        if (report.volume == 0) report.firstTradeId = t.tradeId;
        report.volume += fillQty;
        tradeHistory_.pushOverwrite(t);
        if (!muted_ && hasTradeListener_) { listener_->onTrade(t); engineListener_->onTrade(t); }

        // After the execution, before either side is torn down — both
        // pointers are still valid here, and a fully-filled order is skipped
        // by the lambda's own guard.
        resliceIceberg(buyer);
        resliceIceberg(seller);
        // Into the levels' displayed totals; a parked order is on no level.
        if (bidLevel) bidLevel->restate(*buyer, buyerShown);
        if (askLevel) askLevel->restate(*seller, sellerShown);

        // Both sides' levels changed. Published per fill rather than batched:
        // an auction runs once per session, so the repeated level walk costs
        // nothing that matters, and it keeps this path obviously correct.
        const Price buyerPrice = buyer->price;
        const Price sellerPrice = seller->price;

        // Retiring a fully-filled order in the cross. The per-order removal
        // MUST be published: an auction fills against an order's full
        // remaining size, so an iceberg's slice is re-derived and re-announced
        // (Rest) after every fill. If the order is then exhausted and freed
        // silently, the last thing the feed heard about it was that fresh
        // slice — and every downstream book keeps displaying it forever, size
        // that no longer exists and can never trade. The level-scoped Modify
        // published below updates L2 aggregates but says nothing about the
        // order, so it cannot retire the entry either.
        auto retireFilled = [&](Order* o, OrderList* lvl, FlatPriceMap& book, size_t cur) {
            const bool    wasDisplayed = o->inBook && !o->isHidden;
            const OrderId id           = o->id;
            const Side    side         = o->side;
            const Price   px           = o->price;

            o->status = OrderStatus::Filled;
            notifyOrderUpdate(id, OrderStatus::Filled, o->initialQty, 0, bestUncrossPrice);
            if (lvl) {
                stpNoteRemoved(o);
                untrackOrder(o);
                lvl->remove(o);
                if (lvl->empty()) book.eraseBest();
            } else {
                releaseParked(cur);
            }
            orderLookup_.erase(id);
            orderPool_.deallocate(o);

            if (wasDisplayed)
                notifyBookVisible(BookVisibleUpdate::Action::Remove, id, side, px, 0);
        };

        if (buyer->remainingQty == 0) {
            retireFilled(buyer, bidLevel, bids_, buyCursor);
        }

        if (seller->remainingQty == 0) {
            retireFilled(seller, askLevel, asks_, sellCursor);
        }

        // Publish after the teardown so each level reports its settled state.
        // A parked market order was never on a level, so it changed none.
        if (bidLevel) notifyMarketData(MarketDataUpdate::Action::Modify, Side::Buy, buyerPrice);
        if (askLevel) notifyMarketData(MarketDataUpdate::Action::Modify, Side::Sell, sellerPrice);
    }

    // Step 3: cancel any parked market orders that did not fully fill.
    // A market order is auction-only; once the uncross is done, it does
    // not get to rest as a limit at bestUncrossPrice (it would lie about
    // its admission semantics). Slots of orders that already left the
    // cross (filled or STP-cancelled) were nulled above.
    for (Order* m : auctionMarketOrders_) {
        if (!m) continue;
        Quantity filled = m->initialQty - m->remainingQty;
        notifyOrderUpdate(m->id, OrderStatus::Cancelled, filled, 0);
        releaseWorking(*m, m->remainingQty);  // the list is cleared below
        orderLookup_.erase(m->id);
        orderPool_.deallocate(m);
    }
    auctionMarketOrders_.clear();

    // Cancel any LOC orders that did not fill at the uncross price.
    cancelLocOrders();

    if (report.volume > 0 && !muted_) listener_->onUncross(report);
}

void OrderBook::cancelAuctionMarketOrders() {
    for (Order* m : auctionMarketOrders_) {
        auto* p = orderLookup_.find(m->id);
        if (!p || *p != m) continue;
        // removeFromBook before freeing, exactly as uncross()'s own cancel
        // pass does. A parked market order is normally not in the book, but
        // "normally" is what the double free above relied on: if anything
        // ever rests one, freeing it here would leave its level pointing at
        // freed memory. Free nothing that is still linked.
        // Not untrackOrder: it erases from the list this loop walks, and the
        // list is cleared below.
        removeFromBook(m);
        releaseWorking(*m, m->remainingQty);
        // A market order the breaker parked mid-sweep has fills (cumQty).
        notifyOrderUpdate(m->id, OrderStatus::Cancelled, m->cumQty, 0);
        orderLookup_.erase(m->id);
        orderPool_.deallocate(m);
    }
    auctionMarketOrders_.clear();
}

// ─── On-Close Order Release ──────────────────────────────────────────────────

void OrderBook::releaseOnCloseOrders() {
    for (Order* o : onCloseOrders_) {
        // Already acked, so a list with no room cannot refuse it: cancel it
        // and say so, rather than leave it in no list at all (AUCT-6).
        if (o->type == OrderType::MOC) {
            if (auctionMarketOrders_.push_back(o)) continue;
        } else if (!locActiveIds_.full() && addToBook(o)) {
            (void)locActiveIds_.push_back(o->id);
            continue;
        }
        Quantity filled = o->initialQty - o->remainingQty;
        notifyOrderUpdate(o->id, OrderStatus::Cancelled, filled, 0);
        releaseWorking(*o, o->remainingQty);  // the list is cleared below
        orderLookup_.erase(o->id);
        orderPool_.deallocate(o);
    }
    onCloseOrders_.clear();
}

void OrderBook::cancelLocOrders() {
    // H4: this was a range-for over locActiveIds_ while cancelOrderImpl
    // swap-erases from that same container (:1580), which broke two ways.
    //
    //  1. Skipping. erase_swap(i) moves the LAST element into slot i; the
    //     iterator then advances to i+1, so the relocated element is never
    //     visited. Roughly half the LOC orders were skipped.
    //  2. Stale tail reads. Range-for captures __end once, at the original
    //     size_, so the loop kept reading indices past the shrunken size_.
    //     Those slots are valid storage in a fixed T[16384] holding
    //     already-processed ids, so this is NOT out of bounds and no
    //     sanitizer reports it — it just silently does nothing.
    //
    // The survivors then stayed resting while the trailing clear() wiped the
    // tracking list, orphaning them: live in the book, invisible to every
    // later LOC sweep.
    //
    // Drain from the tail instead. Copying the id list first would be 128 KB
    // of stack for a 16384-entry FixedVector; taking the last element is O(1)
    // and immune to the swap, because the element erase_swap relocates is the
    // one we are already holding.
    while (!locActiveIds_.empty()) {
        const size_t last = locActiveIds_.size() - 1;
        const OrderId id = locActiveIds_[last];
        cancelOrderImpl(id);
        // cancelOrderImpl erases the id itself for a live LOC order. If the
        // order was ALREADY gone it early-returns on the orderLookup_ miss
        // without erasing, so drop the entry here or this loop never
        // terminates.
        if (!locActiveIds_.empty() &&
            locActiveIds_.size() - 1 == last &&
            locActiveIds_[last] == id) {
            locActiveIds_.erase_swap(last);
        }
    }
    locActiveIds_.clear();
}

// ─── Auction price discovery (shared core, non-destructive) ──────────────────
// Single source of truth for the auction clearing price. uncross() drives
// execution from it; computeAuctionState() publishes it as the indicative.
// Both routing through here is what guarantees the pre-cross indicative the
// market sees equals the price the cross actually executes at.
// H5 (AUCT-3): the orders STP removes before price discovery. Discovery used to
// count every resting order, including a participant's own buy and sell that
// STP would never let trade with each other, and STP only ran inside the
// execution loop — after the price was fixed. One participant's buy and sell
// of 1000 at 99 moved an honest 105 cross to 99, published 1100 paired instead
// of 100, and were then cancelled unfilled, so they cost their owner nothing.
//
// MIDS-5: only a pair that can meet is resolved — both orders executable at
// the clearing price (priceless, or a limit at or through it), as continuous
// STP fires only on orders that would trade. Crossing each other is not
// enough: P's buy@101 and sell@99 under Q's buy@105 clear at 105, where P's
// buy cannot trade, and cutting P's sell voided Q's 100-lot cross.
//
// The price depends on what is cut, so this is a fixed point: discover the
// price without the orders cut so far, resolve the same-owner pairs
// executable at it, and repeat until a pass cuts nothing (each pass cuts at
// least one order, so at most one pass per order). Per participant, its
// executable buys and sells are walked most aggressive first — parked market
// orders in arrival order, then limits in price-time order — and each pair is
// resolved by the owner's mode: "incoming" is the later arrival, ties go to
// the buyer. DecreaseResting cuts the older order: in the cross it was
// decremented by the newer order's size, pair after pair, until it was gone.
//
// Pure read; returns the discovery without the victims. uncross() cancels
// them first, after which the plan is empty — so the published indicative
// equals the print.
// ponytail: allocates per pass and re-runs discovery per pass; the auction
// runs once per session and the admin indicative is on demand.
AuctionResult OrderBook::planAuctionSelfCrosses(std::vector<Order*>& victims) const {
    auto priceless = [](const Order* o) {
        return o->type == OrderType::Market || o->type == OrderType::MOC;
    };
    std::vector<Order*> cut;  // sorted copy of victims, for lookup
    for (;;) {
        cut.assign(victims.begin(), victims.end());
        std::sort(cut.begin(), cut.end());
        const AuctionResult res = discoverExcluding(cut);
        if (!res.hasCross) return res;
        const Price px = res.indicativePrice;

        struct Sides { std::vector<Order*> buys, sells; };
        std::map<ParticipantId, Sides> byOwner;  // ordered: deterministic cancel order
        auto note = [&](Order* o) {
            if (std::binary_search(cut.begin(), cut.end(), o)) return;
            const bool buy = o->side == Side::Buy;
            if (!priceless(o) && (buy ? o->price < px : o->price > px)) return;
            Sides& s = byOwner[o->participantId];
            (buy ? s.buys : s.sells).push_back(o);
        };
        for (Order* m : auctionMarketOrders_) note(m);
        bids_.forEachLevel([&](Price, const OrderList& l) { for (Order* o : l) note(o); });
        asks_.forEachLevel([&](Price, const OrderList& l) { for (Order* o : l) note(o); });

        const size_t before = victims.size();
        for (const auto& [owner, s] : byOwner) {
            size_t bi = 0, si = 0;
            while (bi < s.buys.size() && si < s.sells.size()) {
                Order* buy = s.buys[bi];
                Order* sell = s.sells[si];
                const bool buyIsNewer = arrivedNoEarlierThan(*buy, *sell);
                const STPResult stp = SelfTradeProtection::check(
                    owner, owner, getSTPMode(owner), std::min(buy->remainingQty, sell->remainingQty));
                bool cutBuy = false, cutSell = false;
                switch (stp.action) {
                case STPResult::Action::NoSelfTrade:
                case STPResult::Action::CancelIncoming:
                    (buyIsNewer ? cutBuy : cutSell) = true;
                    break;
                case STPResult::Action::CancelResting:
                case STPResult::Action::DecreaseResting:
                    (buyIsNewer ? cutSell : cutBuy) = true;
                    break;
                case STPResult::Action::CancelBoth:
                    cutBuy = cutSell = true;
                    break;
                }
                if (cutBuy)  { victims.push_back(buy);  ++bi; }
                if (cutSell) { victims.push_back(sell); ++si; }
            }
        }
        if (victims.size() == before) return res;
    }
}

// Cancels an order the self-cross plan picked, wherever it sits: on any level
// of either side, or parked. CancelledBySTP, never Cancelled — the owner did
// not ask for this. Precondition: bookLock_ held.
void OrderBook::stpCancelAuctionOrder(Order* o) {
    const bool    wasDisplayed = o->inBook && !o->isHidden;
    const OrderId id           = o->id;
    const Side    side         = o->side;
    const Price   px           = o->price;

    o->status = OrderStatus::CancelledBySTP;
    notifyOrderUpdate(id, OrderStatus::CancelledBySTP, o->initialQty - o->remainingQty, 0);
    untrackOrder(o);     // parked market / MOC / LOC lists
    removeFromBook(o);   // no-op for a parked order
    orderLookup_.erase(id);
    orderPool_.deallocate(o);

    if (wasDisplayed) {
        notifyMarketData(MarketDataUpdate::Action::Delete, side, px);
        notifyBookVisible(BookVisibleUpdate::Action::Remove, id, side, px, 0);
    }
}

AuctionResult OrderBook::discoverUncrossPrice() const {
    // Orders STP takes out before the cross count for nothing (H5).
    std::vector<Order*> selfCrossed;
    return planAuctionSelfCrosses(selfCrossed);
}

// Discovery over the book without `selfCrossed` (sorted).
AuctionResult OrderBook::discoverExcluding(const std::vector<Order*>& selfCrossed) const {
    auto qtyOf = [&](const Order* o) -> Quantity {
        return std::binary_search(selfCrossed.begin(), selfCrossed.end(), o) ? 0 : o->remainingQty;
    };

    // Parked market orders participate at every candidate price — they have
    // no limit to anchor on, so they add uniformly to both cumulants.
    Quantity marketBuyTotal = 0, marketSellTotal = 0;
    for (Order* m : auctionMarketOrders_) {
        if (m->side == Side::Buy) marketBuyTotal += qtyOf(m);
        else                      marketSellTotal += qtyOf(m);
    }

    // H6 (AUCT-6): the candidates are every populated price on either side,
    // merged from the two level maps (bids arrive descending, asks
    // ascending), with no cap. They used to go into a FixedVector<Price, 4096>
    // bids-first, so past 4096 levels the ask levels were dropped and the true
    // clearing price was never evaluated — one participant's 4095 one-lot bids
    // moved the print. Merged per-price quantities also turn the cumulative
    // curves into one sweep instead of a full re-scan per candidate. A level
    // whose every order is self-crossed is no candidate: the cross removes it.
    struct Level { Price price; Quantity buy; Quantity sell; };
    auto levelQty = [&](const OrderList& list) {
        Quantity q = 0;
        for (const Order* o : list) q += qtyOf(o);
        return q;
    };
    std::vector<Level> bidLevels, askLevels, levels;
    bidLevels.reserve(bids_.size());
    askLevels.reserve(asks_.size());
    bids_.forEachLevel([&](Price p, const OrderList& list) {
        if (const Quantity q = levelQty(list)) bidLevels.push_back({p, q, 0});
    });
    asks_.forEachLevel([&](Price p, const OrderList& list) {
        if (const Quantity q = levelQty(list)) askLevels.push_back({p, 0, q});
    });
    std::reverse(bidLevels.begin(), bidLevels.end());  // ascending, like asks
    levels.reserve(bidLevels.size() + askLevels.size());
    size_t b = 0, a = 0;
    while (b < bidLevels.size() || a < askLevels.size()) {
        if (a == askLevels.size() ||
            (b < bidLevels.size() && bidLevels[b].price < askLevels[a].price)) {
            levels.push_back(bidLevels[b++]);
        } else if (b == bidLevels.size() || askLevels[a].price < bidLevels[b].price) {
            levels.push_back(askLevels[a++]);
        } else {
            levels.push_back({bidLevels[b].price, bidLevels[b].buy, askLevels[a].sell});
            ++b; ++a;
        }
    }

    // Book-wide totals — the imbalance to publish when nothing crosses (a
    // one-sided book still carries a meaningful NOII imbalance figure).
    Quantity totalBuy = marketBuyTotal, totalSell = marketSellTotal;
    for (const Level& l : levels) { totalBuy += l.buy; totalSell += l.sell; }

    AuctionResult res{};
    auto fillNoCross = [&]() {
        res.imbalanceQty  = (totalBuy >= totalSell) ? totalBuy - totalSell
                                                    : totalSell - totalBuy;
        res.imbalanceSide = (totalBuy >= totalSell) ? Side::Buy : Side::Sell;
    };

    // No limit levels on either side → no candidate prices to discover. Market
    // orders on both sides still cross, at the reference: the last trade price
    // (the book keeps no separate prior close). They used to be cancelled
    // unfilled (AUCT-14). Before any trade there is no price to cross at.
    if (levels.empty()) {
        fillNoCross();
        const Quantity vol = std::min(marketBuyTotal, marketSellTotal);
        if (vol > 0 && lastTradePrice_ > 0) {
            res.hasCross        = true;
            res.indicativePrice = lastTradePrice_;
            res.pairedVolume    = vol;
        }
        return res;
    }

    bool     haveBest = false;
    Price    bestPrice = 0;
    Quantity bestVol = 0, bestImb = 0;
    bool     bestBuySurplus = true;

    // Ascending sweep: cumSell(p) = market sells + asks at or below p,
    // cumBuy(p) = market buys + bids at or above p = totalBuy - bids below p.
    Quantity sellUpTo = marketSellTotal, buyBelow = 0;
    for (const Level& level : levels) {
        const Price p = level.price;
        sellUpTo += level.sell;
        const Quantity cumBuy  = totalBuy - buyBelow;
        const Quantity cumSell = sellUpTo;
        buyBelow += level.buy;

        Quantity vol = std::min(cumBuy, cumSell);
        Quantity imb = (cumBuy >= cumSell) ? cumBuy - cumSell : cumSell - cumBuy;
        bool buySurplus = (cumBuy >= cumSell);

        // Deterministic venue tie-break cascade, applied as a strict
        // ordering over candidate prices:
        //   1. maximize executable volume
        //   2. minimize imbalance (unmatched quantity)
        //   3. minimize distance to the reference price (when one exists)
        //   4. market pressure: buy surplus clears higher, sell surplus lower
        bool better;
        if (!haveBest) {
            better = true;
        } else if (vol != bestVol) {
            better = vol > bestVol;
        } else if (imb != bestImb) {
            better = imb < bestImb;
        } else if (referencePrice_ > 0) {
            Price dCur  = p - referencePrice_;
            Price dBest = bestPrice - referencePrice_;
            if (dCur  < 0) dCur  = -dCur;
            if (dBest < 0) dBest = -dBest;
            better = (dCur != dBest) ? (dCur < dBest)
                                     : (bestBuySurplus ? (p > bestPrice) : (p < bestPrice));
        } else {
            better = bestBuySurplus ? (p > bestPrice) : (p < bestPrice);
        }

        if (better) {
            haveBest = true;
            bestPrice = p; bestVol = vol; bestImb = imb; bestBuySurplus = buySurplus;
        }
    }

    if (bestVol == 0) {
        // A two-sided book exists but the spread never closes (best bid <
        // best ask): no candidate price produces any crossing volume.
        fillNoCross();
        return res;
    }

    res.hasCross        = true;
    res.indicativePrice = bestPrice;
    res.pairedVolume    = bestVol;
    res.imbalanceQty    = bestImb;
    res.imbalanceSide   = bestBuySurplus ? Side::Buy : Side::Sell;
    return res;
}

AuctionResult OrderBook::computeAuctionState() const {
    const auto lock = lockForRead();
    return discoverUncrossPrice();
}

bool OrderBook::volatilityAuctionDue(uint64_t now, RecordFn record) {
    std::unique_lock<std::mutex> lock(bookLock_);
    if (tradingState_ != TradingState::VolatilityAuction) return false;
    if (!volatilityClockStarted_) {
        if (record && !record()) return false;
        volatilityClockStarted_ = true;
        volatilityClockStart_ = now;
    }
    // A clock that stepped back before the start delays the reopen; it never
    // wraps into an early one.
    return now >= volatilityClockStart_ && now - volatilityClockStart_ >= volatilityDwellNs_;
}

bool OrderBook::resumeVolatilityAuction() {
    std::unique_lock<std::mutex> lock(bookLock_);
    if (tradingState_ != TradingState::VolatilityAuction) return false;

    // The reopening cross, the re-anchor and the flip, under one lock (H4).
    setTradingStateLocked(TradingState::Continuous);
    return true;
}

BookSnapshotEvent OrderBook::displayedSnapshotLocked() const {
    BookSnapshotEvent snap;
    snap.symbolId = symbolId_;
    snap.state = tradingState_;
    if (sessionBegun_)
        snap.session = tradingState_ == TradingState::Halted ? preHaltState_ : tradingState_;
    snap.timestamp = nowNs();
    forEachDisplayedOrder([&](const Order& o) {
        snap.orders.push_back({o.id, o.side, o.price, displayQuantity(o)});
    });
    return snap;
}

// ─── Market Data Snapshot ────────────────────────────────────────────────────

MarketDataSnapshot OrderBook::getSnapshot(size_t depth) const {
    // EXCLUSIVE lock, not a shared one — this comment used to say "shared lock:
    // many concurrent readers" and that stopped being true when bookLock_ was
    // changed from std::shared_mutex to a plain std::mutex (the uncontended
    // write-lock of a shared_mutex costs more than a mutex, and every real
    // caller here writes). Readers serialise against each other and against
    // matching.
    //
    // Closes the torn-read window documented in spec/Snapshot.tla — a
    // side-flipping cancelReplace can no longer interleave between the bid
    // traversal and the ask traversal.
    //
    // SO AN ADMIN READ CAN STALL MATCHING, AND THE COST DEPENDS ENTIRELY ON
    // QUEUE DEPTH. /book and /audit reach this through
    // MatchingEngine::getSnapshot, so a dashboard polling them takes the same
    // lock addOrder needs.
    //
    // The cost is O(depth x ORDERS-PER-LEVEL), not O(book size) and not
    // O(levels): the loop above stops after maxDepth levels, but walks every
    // order inside each one. Measured hold (benchmarks/SnapshotContentionBenchmark):
    //
    //   orders/level   hold P50    duty at a 1,000 req/s poll
    //             1        42 ns    0.00%
    //            10       167 ns    0.02%
    //           100      2.79 us    0.28%
    //         1,000       124 us   12.39%
    //        10,000      15.9 ms   poll rate physically unreachable
    //
    // An earlier version of this comment said "P50 291 ns ... not worth a
    // seqlock". That number was taken at ~10 orders per level and did not
    // generalise: a book with a deep queue at the touch holds this lock for
    // MILLISECONDS. The conclusion is now conditional, and the condition is
    // queue depth at the touch, not book size.
    //
    // READ dP99 TOGETHER WITH DUTY CYCLE, OR IT WILL MISLEAD YOU. At a paced
    // 1,000 req/s the matching path's P99 barely moves even at 1,000
    // orders/level (+0 ns) — because a 12% duty cycle puts the stall at P88,
    // below where P99 looks. Flat-out scraping at that depth collapses
    // matching throughput to 0-1% of control with a 188 ms P99. Monitoring
    // cannot stall this engine at a sane poll rate; it can absolutely starve it
    // without one.
    //
    // A seqlock or double-buffered snapshot IS worth building if books here are
    // expected to carry deep queues. It is not worth it for shallow ones, which
    // is what this deployment has had so far. /metrics and /prometheus do NOT
    // come through here.
    const auto lock = lockForRead();

    MarketDataSnapshot snap{};
    snap.symbolId = symbolId_;
    snap.lastTradePrice = lastTradePrice_;
    snap.lastTradeQty = lastTradeQty_;
    snap.timestamp = nowNs();
    snap.bidLevels = bids_.size();
    snap.askLevels = asks_.size();

    size_t maxDepth = std::min(depth, MarketDataSnapshot::MAX_DEPTH);

    bids_.forEachLevelWhile([&](Price price, const OrderList& level) -> bool {
        if (snap.bidCount >= maxDepth) return false;
        const PriceLevel pl{price, level.visibleQty(), level.visibleCount()};
        if (pl.orderCount > 0) {
            snap.bids[snap.bidCount++] = pl;
        }
        return true;
    });

    asks_.forEachLevelWhile([&](Price price, const OrderList& level) -> bool {
        if (snap.askCount >= maxDepth) return false;
        const PriceLevel pl{price, level.visibleQty(), level.visibleCount()};
        if (pl.orderCount > 0) {
            snap.asks[snap.askCount++] = pl;
        }
        return true;
    });

    return snap;
}

// ─── All Orders (for snapshots) ──────────────────────────────────────────────

size_t OrderBook::getAllOrders(const Order** out, size_t maxOrders) const {
    size_t count = 0;
    orderLookup_.forEach([&](OrderId, Order* order) {
        if (order && count < maxOrders) {
            out[count++] = order;
        }
    });
    return count;
}

// ─── Getters ─────────────────────────────────────────────────────────────────

const Order* OrderBook::getOrder(OrderId orderId) const {
    const auto* ptr = orderLookup_.find(orderId);
    return ptr ? *ptr : nullptr;
}

RejectReason OrderBook::restoreOrder(OrderId orderId, ParticipantId participantId, Side side,
                                     Price price, Quantity qty, OrderType type, Price stopPrice,
                                     Quantity displayQty, TimeInForce tif, uint64_t expiryTime,
                                     Price stopLimitPrice, PegType pegType, Price pegOffset,
                                     Price trailAmount, Quantity minQty, bool hidden,
                                     uint64_t arrivalSeq) {
    std::unique_lock<std::mutex> lock(bookLock_);
    if (qty == 0) return RejectReason::InvalidQuantity;
    if (orderLookup_.find(orderId)) return RejectReason::DuplicateOrderId;
    // Putting an order back is nobody's news, and draws no event number: the
    // checkpoint's Counters record carries the book's next one.
    struct Muted {
        bool& flag; const bool was;
        ~Muted() { flag = was; }
    } muted{muted_, muted_};
    muted_ = true;

    const TradingState state =
        tradingState_ == TradingState::Halted ? preHaltState_ : tradingState_;
    const bool released = state == TradingState::AuctionClose || state == TradingState::PostClose;
    FixedVector<Order*, 16384>* list = nullptr;
    bool rests = false, releasedLoc = false;
    switch (type) {
    case OrderType::Stop:
    case OrderType::StopLimit:
    case OrderType::MIT:          list = &stopOrders_; break;
    case OrderType::TrailingStop: list = &trailingStopOrders_; break;
    case OrderType::Market:       list = &auctionMarketOrders_; break;
    case OrderType::MOC:          list = released ? &auctionMarketOrders_ : &onCloseOrders_; break;
    case OrderType::LOC:
        if (released) rests = releasedLoc = true;
        else list = &onCloseOrders_;
        break;
    case OrderType::Pegged:       list = &peggedOrders_; rests = true; break;
    case OrderType::Limit:
    case OrderType::PostOnly:
    case OrderType::Iceberg:
    case OrderType::Hidden:       rests = true; break;
    case OrderType::IOC:
    case OrderType::FOK:          break;
    }
    if (!list && !rests) return RejectReason::OrderTypeNotAllowedInState;  // never rests
    if ((list && list->full()) || (releasedLoc && locActiveIds_.full()))
        return RejectReason::CapacityExhausted;

    const uint64_t counterBefore = nextArrival_;
    Order* order = allocateAndRegisterOrder(orderId, participantId, side, price, qty, type,
                                           stopPrice, displayQty, tif, expiryTime, stopLimitPrice,
                                           pegType, pegOffset, trailAmount, minQty, hidden);
    if (!order) return RejectReason::CapacityExhausted;
    if (arrivalSeq != 0) {  // the checkpoint's age, not a fresh one
        order->arrivalSeq = arrivalSeq;
        nextArrival_ = std::max(counterBefore, arrivalSeq + 1);
    }
    if (rests && !addToBook(order)) {
        orderLookup_.erase(orderId);
        orderPool_.deallocate(order);
        return RejectReason::OutOfPriceRange;
    }
    if (list) (void)list->push_back(order);  // slots checked above
    if (releasedLoc) (void)locActiveIds_.push_back(orderId);
    return RejectReason::None;
}

// A trailing stop's reference from its trigger: the ratchet, inverted. A sell
// trigger floored at 0 says only that the high was at most the trail; taking
// the trail ratchets the same from here.
static Price trailRefFor(const Order& o, Price stopPrice) {
    return o.side == Side::Buy ? stopPrice - o.trailAmount : stopPrice + o.trailAmount;
}

void OrderBook::restoreStopElection(OrderId orderId, Price stopPrice) {
    std::unique_lock<std::mutex> lock(bookLock_);
    Order** found = orderLookup_.find(orderId);
    Order* o = found ? *found : nullptr;
    if (!o || (o->type != OrderType::Stop && o->type != OrderType::StopLimit &&
               o->type != OrderType::MIT && o->type != OrderType::TrailingStop))
        return;
    o->isStopTriggered = true;
    // A trailing stop's trigger moved with the price until it was elected;
    // replay re-derived it from scratch, so put back the one it was elected at,
    // and the reference it was ratcheted from. Nothing reads the reference
    // once the stop is elected, but a restored book that differs from the live
    // one in a field nothing reads today is the next divergence.
    o->stopPrice = stopPrice;
    if (o->type == OrderType::TrailingStop) o->trailRefPrice = trailRefFor(*o, stopPrice);
}

void OrderBook::restoreTrailingStop(OrderId orderId, Price stopPrice) {
    std::unique_lock<std::mutex> lock(bookLock_);
    Order** found = orderLookup_.find(orderId);
    Order* o = found ? *found : nullptr;
    if (!o || o->type != OrderType::TrailingStop || o->isStopTriggered) return;
    o->stopPrice = stopPrice;
    o->trailRefPrice = trailRefFor(*o, stopPrice);
}

void OrderBook::restoreExecutedQty(OrderId orderId, Quantity cumQty) {
    std::unique_lock<std::mutex> lock(bookLock_);
    Order** found = orderLookup_.find(orderId);
    Order* o = found ? *found : nullptr;
    if (!o || cumQty == 0) return;
    o->cumQty = cumQty;
    o->initialQty = cumQty + o->remainingQty;
    o->status = OrderStatus::PartiallyFilled;
}

void OrderBook::restoreIcebergSlice(OrderId orderId, Quantity visibleQty) {
    std::unique_lock<std::mutex> lock(bookLock_);
    Order** found = orderLookup_.find(orderId);
    Order* o = found ? *found : nullptr;
    if (!o || o->type != OrderType::Iceberg || !o->inBook || visibleQty == 0) return;
    const Quantity shownBefore = displayQuantity(*o);
    o->visibleQty = std::min(visibleQty, o->remainingQty);
    restateLevel(*o, shownBefore);
}

// ponytail: a linear find per record, O(pegs^2) per restore; carry each
// peg's index in the record if a book ever rests thousands of pegs.
void OrderBook::restorePegQueue(OrderId orderId) {
    std::unique_lock<std::mutex> lock(bookLock_);
    Order** found = orderLookup_.find(orderId);
    Order** const end = peggedOrders_.end();
    Order** const at = found ? std::find(peggedOrders_.begin(), end, *found) : end;
    if (at != end) std::rotate(at, at + 1, end);
}

void OrderBook::restoreLocQueue(OrderId orderId) {
    std::unique_lock<std::mutex> lock(bookLock_);
    OrderId* const end = locActiveIds_.end();
    OrderId* const at = std::find(locActiveIds_.begin(), end, orderId);
    if (at != end) std::rotate(at, at + 1, end);
}

size_t OrderBook::getBidLevelsCount() const { return bids_.size(); }
size_t OrderBook::getAskLevelsCount() const { return asks_.size(); }

Price OrderBook::getBestBid() const {
    return bids_.bestPrice();
}

Price OrderBook::getBestAsk() const {
    return asks_.bestPrice();
}

Price OrderBook::getMidPrice() const {
    Price bb = getBestBid();
    Price ba = getBestAsk();
    if (bb == 0 || ba == std::numeric_limits<Price>::max()) return 0;
    // bb + ba overflows int64 for large prices, and signed overflow is UB that
    // wraps to a negative mid. Both are validated positive, so ba - bb cannot
    // overflow and this form is exact for every representable pair.
    return bb + (ba - bb) / 2;
}

} // namespace OrderMatcher
