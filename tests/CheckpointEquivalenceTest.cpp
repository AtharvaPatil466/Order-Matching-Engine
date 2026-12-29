// CheckpointEquivalenceTest — two engines that agree on a book make identical
// decisions from then on, however one of them got there.
//
// Per seed: a randomized flow runs into engine A, which journals it. At a
// random point the journal is copied (C's source: the plain journal), A takes a
// checkpoint, and the checkpointed journal is copied (B's source). B replays
// the checkpoint and C the plain journal, each into a fresh engine. The rest
// of the flow then runs on A, B and C, and after every operation each must
// have emitted the same trades and order updates and hold the same book:
// every resting and parked order in queue order with its age, fills, slice,
// trigger and latch, the trading state and the last trade.
//
// The flow covers continuous trading, call periods and uncrosses, halts and
// PostClose, stops, stop-limits, MIT and trailing stops, pegs, icebergs and
// hidden orders, post-only, IOC/FOK/Market, modifies and replaces, and three
// participants trading against themselves under different STP modes. Like
// DifferentialFuzzFlow.h it draws only with rng() % n, so a seed reproduces on
// libc++ and libstdc++ alike; it does not reuse that header's Op, which has no
// session, stop, peg or iceberg operations.
//
// About a third of the orders are GTD or DAY on a virtual clock that moves one
// unit per operation, and only some operations are followed by an expiry sweep.
// So orders expire before the cut, are past their time but not yet swept at it
// (still resting, for the next sweep, or the next request to cancel), and expire
// after it.
//
// The async runs do the same to the cut a running engine takes (THR-13). A has
// two workers, a book each, and a size threshold that has the checkpoint thread
// cut it while both still have requests queued; what they journal after the cut
// is carried onto the checkpoint. P is the same engine, never cut. B restarts
// from A's journal. The requests go in bursts, and after each A must agree with
// P, and with B once there is one. The clock stands still within a burst, or
// what a queued request finds expired would depend on when its worker got to
// it; sweeps of later times are queued among the requests instead.
//
// The last runs trip the breaker, enter the volatility auction by session change
// too, and let its dwell end, so books reopen on the clock: before the cut, across
// it and after it. Every sweep of a sync run is held to the rule: the first one in
// the auction starts the dwell, the first one a dwell later reopens the book, no
// other does. B carries the start and is compared throughout.
//
// Not compared, by rule (docs/MatchingRules.md, Rule 7.4): a journal carries no
// dwell start, so a C cut inside a started dwell starts it again. C is still
// compared until A reopens on the clock ahead of it; from then on it is another
// history, and only the rule above is checked on it. If the flow ends that auction
// first, or one sweep finds both due, C is compared to the end. An async B is in
// C's place when the dwell started after A's cut: it is compared until that auction
// ends, and that the loss was due to the cut's place is not checked (B in the sync
// runs shows that a checkpoint carries a dwell that had started).
//
//   CheckpointEquivalenceTest [firstSeed] [seeds] [ops] [cut]
// A single seed runs both ways; of several, every third runs async as well.

#include "MatchingEngine.h"
#include "StructuredLog.h"
#include "TempPath.h"

#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

using namespace OrderMatcher;
namespace fs = std::filesystem;

namespace {

constexpr SymbolId S = 0;
constexpr Price kMid = 10000;

// The engines' clock. Not zero: an expiryTime of 0 is none.
constexpr uint64_t kClockStart = 1'000'000;
std::atomic<uint64_t> gNow{kClockStart};

// The volatility auction's dwell for the run, in units of that clock.
constexpr uint64_t kNoDwellEnd = std::numeric_limits<uint64_t>::max();
constexpr uint64_t kShortDwell = 15;
uint64_t gDwell = kNoDwellEnd;

struct Op {
    enum class Kind : uint8_t { Add, Cancel, Modify, Replace, State, Uncross };
    Kind kind = Kind::Add;
    OrderId id = 0;
    ParticipantId owner = 0;
    Side side = Side::Buy;
    OrderType type = OrderType::Limit;
    Price price = 0, stopPrice = 0, stopLimitPrice = 0, pegOffset = 0, trail = 0;
    Quantity qty = 0, display = 0;
    PegType peg = PegType::None;
    bool hidden = false;
    TradingState state = TradingState::Continuous;
    TimeInForce tif = TimeInForce::GTC;
    uint64_t ttl = 0;       // a GTD/DAY order's time to live, in clock units
    bool sweep = false;     // the expiry sweep runs after this operation
};

class Generator {
public:
    explicit Generator(uint64_t seed) : rng_(seed), timeRng_(~seed) {}

    std::vector<Op> flow(size_t n) {
        std::vector<Op> ops;
        ops.reserve(n);
        for (size_t i = 0; i < n; ++i) ops.push_back(timed(next()));
        // Trips alone put few books in a dwell: when it can end, half of the
        // session changes enter the volatility auction, as an operator may.
        if (gDwell != kNoDwellEnd)
            for (Op& op : ops)
                if (op.kind == Op::Kind::State &&
                    (op.state == TradingState::AuctionOpen || op.state == TradingState::Halted ||
                     op.state == TradingState::PostClose))
                    op.state = TradingState::VolatilityAuction;
        return ops;
    }

private:
    uint64_t pick(uint64_t n) { return rng_() % n; }
    Price near() { return kMid - 15 + static_cast<Price>(pick(31)); }
    OrderId anyId() { return nextId_ > 1 ? 1 + pick(nextId_ - 1) : 1; }

    Op next() {
        Op op;
        const uint64_t r = pick(100);
        if (r < 3) {
            static constexpr TradingState kStates[] = {
                TradingState::Continuous, TradingState::Continuous, TradingState::AuctionOpen,
                TradingState::AuctionOpen, TradingState::Halted, TradingState::AuctionClose,
                TradingState::PreOpen, TradingState::PostClose};
            op.kind = Op::Kind::State;
            op.state = kStates[pick(sizeof(kStates) / sizeof(kStates[0]))];
            return op;
        }
        if (r < 4) { op.kind = Op::Kind::Uncross; return op; }
        if (r < 14) { op.kind = Op::Kind::Cancel; op.id = anyId(); return op; }
        if (r < 19) {
            op.kind = Op::Kind::Modify; op.id = anyId(); op.qty = 1 + pick(8); return op;
        }
        if (r < 25) {
            op.kind = Op::Kind::Replace; op.id = anyId(); op.price = near();
            op.qty = 1 + pick(12);
            return op;
        }
        op.kind = Op::Kind::Add;
        op.id = nextId_++;
        op.owner = 1 + static_cast<ParticipantId>(pick(3));
        op.side = pick(2) ? Side::Buy : Side::Sell;
        op.price = near();
        op.qty = 1 + pick(12);
        static constexpr OrderType kTypes[] = {
            OrderType::Limit, OrderType::Limit, OrderType::Limit, OrderType::Limit,
            OrderType::Market, OrderType::IOC, OrderType::FOK, OrderType::PostOnly,
            OrderType::Iceberg, OrderType::Hidden, OrderType::Stop, OrderType::StopLimit,
            OrderType::MIT, OrderType::TrailingStop, OrderType::Pegged, OrderType::MOC,
            OrderType::LOC};
        op.type = kTypes[pick(sizeof(kTypes) / sizeof(kTypes[0]))];
        const bool buy = op.side == Side::Buy;
        switch (op.type) {
        case OrderType::Iceberg: op.display = 1 + pick(4); break;
        case OrderType::Stop:
        case OrderType::StopLimit:
            op.stopPrice = buy ? kMid + static_cast<Price>(pick(10))
                               : kMid - static_cast<Price>(pick(10));
            if (op.type == OrderType::StopLimit)
                op.stopLimitPrice = op.stopPrice + (buy ? 2 : -2);
            break;
        case OrderType::MIT:
            op.stopPrice = buy ? kMid - static_cast<Price>(pick(10))
                               : kMid + static_cast<Price>(pick(10));
            break;
        case OrderType::TrailingStop: op.trail = 1 + static_cast<Price>(pick(6)); break;
        case OrderType::Pegged:
            op.peg = pick(2) ? PegType::PrimaryPeg : PegType::MidPeg;
            op.pegOffset = static_cast<Price>(pick(3));
            break;
        case OrderType::Market:
        case OrderType::MOC:
            op.price = 0;
            break;
        default: break;
        }
        op.hidden = op.type == OrderType::Limit && pick(10) == 0;
        return op;
    }

    // Drawn apart, so that a seed's flow is the one it was without a clock.
    Op timed(Op op) {
        op.sweep = timeRng_() % 12 == 0;
        if (op.kind != Op::Kind::Add || timeRng_() % 3 != 0) return op;
        op.tif = timeRng_() % 2 ? TimeInForce::GTD : TimeInForce::DAY;
        op.ttl = 1 + timeRng_() % 60;
        return op;
    }

    std::mt19937_64 rng_, timeRng_;
    OrderId nextId_ = 1;
};

// What a book emits, in order.
struct Recorder : EventListener {
    std::vector<std::tuple<uint64_t, OrderId, OrderId, Price, Quantity>> trades;
    std::vector<std::tuple<OrderId, int, Quantity, Quantity, Price, int>> updates;
    void onTrade(const Trade& t) override {
        trades.emplace_back(t.tradeId, t.buyOrderId, t.sellOrderId, t.price, t.quantity);
    }
    void onOrderUpdate(const OrderUpdate& u) override {
        updates.emplace_back(u.orderId, static_cast<int>(u.status), u.filledQty,
                             u.remainingQty, u.lastFillPrice, static_cast<int>(u.rejectReason));
    }
    bool operator==(const Recorder& o) const {
        return trades == o.trades && updates == o.updates;
    }
    void clear() { trades.clear(); updates.clear(); }
};

// Order::status too: a status query (and an amend's restatement, which reads
// it) must say the same after a restart as before it.
using OrderKey = std::tuple<OrderId, ParticipantId, int, int, Price, Quantity, Quantity, Quantity,
                            Price, bool, Price, uint64_t, int, int, uint64_t>;

struct BookState {
    std::vector<OrderKey> orders;   // forEachOrderLocked order: levels front to back, then lists
    std::vector<OrderId> pegs;      // the reprice pass's order
    TradingState state{};
    Price lastTrade = 0;
    Quantity lastTradeQty = 0;
    Price reference = 0;   // the breaker's, and the uncross's tie-break
    uint64_t dwellStart = 0;   // of the volatility auction the book is in; 0: not started
    bool operator==(const BookState&) const = default;
};

BookState capture(MatchingEngine& e, SymbolId sym = S) {
    BookState s;
    OrderBook* b = e.getOrderBook(sym);
    b->forEachOrderLocked([&](const Order& o) {
        // A stop's trigger fields mean nothing once it has become the order
        // it fires as; nothing reads them, so they are not compared then.
        const bool stop = o.type == OrderType::Stop || o.type == OrderType::StopLimit ||
                          o.type == OrderType::MIT || o.type == OrderType::TrailingStop;
        s.orders.emplace_back(o.id, o.participantId, static_cast<int>(o.side),
                              static_cast<int>(o.type), o.price, o.remainingQty, o.cumQty,
                              o.type == OrderType::Iceberg ? o.visibleQty : 0,
                              stop ? o.stopPrice : 0, stop && o.isStopTriggered,
                              o.type == OrderType::TrailingStop ? o.trailRefPrice : 0,
                              o.arrivalSeq, static_cast<int>(o.status),
                              static_cast<int>(o.timeInForce), o.expiryTime);
    });
    b->forEachPeggedOrderLocked([&](const Order& o) { s.pegs.push_back(o.id); });
    s.state = b->getTradingState();
    const MarketDataSnapshot snap = b->getSnapshot();
    s.lastTrade = snap.lastTradePrice;
    s.lastTradeQty = snap.lastTradeQty;
    s.reference = b->checkpointPricesLocked().reference;
    uint64_t start = 0;
    if (s.state == TradingState::VolatilityAuction && b->volatilityClockLocked(start))
        s.dwellStart = start;
    return s;
}

// The breaker's band for the run. Off (1e9) leaves every seed in the states the
// flow drives; kTightBand trips it on this flow's few-tick moves, so stops are
// elected and latched in a volatility auction and replay has to trip at the
// same fill as live did. With a dwell that never ends a tripped book stays in the
// auction until the flow's own state changes move it; with kShortDwell an expiry
// sweep reopens it.
constexpr double kBreakerOff = 1e9;
constexpr double kTightBand = 0.0005;
double gBreakerThreshold = kBreakerOff;

void setup(MatchingEngine& e, SymbolId sym = S) {
    e.setExpiryClock([] { return gNow.load(); });
    e.addSymbol(sym);
    OrderBook* b = e.getOrderBook(sym);
    b->setVolatilityAuctionDwellNs(gDwell);
    b->setCircuitBreakerThreshold(gBreakerThreshold);
    b->setSTPMode(2, STPMode::CancelResting);
    b->setSTPMode(3, STPMode::DecreaseAndCancel);
}

void apply(MatchingEngine& e, const Op& op, SymbolId sym = S) {
    switch (op.kind) {
    case Op::Kind::Add:
        (void)e.submitOrder(sym, op.id, op.owner, op.side, op.price, op.qty, op.type, op.stopPrice,
                            op.display, op.tif, op.ttl != 0 ? gNow.load() + op.ttl : 0,
                            op.stopLimitPrice, op.peg, op.pegOffset, op.trail, 0, op.hidden);
        break;
    case Op::Kind::Cancel: e.cancelOrder(sym, op.id); break;
    case Op::Kind::Modify: (void)e.modifyOrder(sym, op.id, op.qty); break;
    case Op::Kind::Replace: (void)e.cancelReplace(sym, op.id, op.price, op.qty); break;
    case Op::Kind::State: (void)e.setTradingStateBatch({sym}, op.state); break;
    case Op::Kind::Uncross: (void)e.uncrossBatch({sym}); break;
    }
}

// Resting or parked orders whose time has come and no sweep has taken yet.
size_t dueOrders(const BookState& s) {
    size_t n = 0;
    for (const OrderKey& o : s.orders) n += std::get<14>(o) != 0 && std::get<14>(o) <= gNow.load();
    return n;
}

bool dwellDue(const BookState& s) {
    return s.dwellStart != 0 && gNow.load() - s.dwellStart >= gDwell;
}

// The dwell's rule, over one expiry sweep of a book.
bool sweptByTheRule(const BookState& before, const BookState& after) {
    if (before.state != TradingState::VolatilityAuction) return after.state == before.state;
    // Reopened; an election may have tripped it again, into a dwell not started.
    if (dwellDue(before)) return after.dwellStart == 0;
    return after.state == before.state &&
           after.dwellStart == (before.dwellStart != 0 ? before.dwellStart : gNow.load());
}

// What the runs met, over all seeds. Zero anywhere means the flow has stopped
// reaching what this test is for.
struct Coverage {
    size_t sweptBefore = 0, dueAtCut = 0, sweptAfter = 0;   // sync
    size_t busyCuts = 0, dueInBurst = 0;                    // async
    // The dwell, sync: A's reopens on the clock, before the cut; of a dwell that
    // started before it; of a later one, C compared too; and C, having lost the
    // start, waiting on after A and then reopening on its own clock.
    size_t reopenBefore = 0, reopenAcross = 0, reopenAfter = 0, plainLate = 0, plainOwn = 0;
    size_t asyncKept = 0, asyncLost = 0;   // B restarted inside a started dwell
} gMet;

const char* kindName(Op::Kind k) {
    switch (k) {
    case Op::Kind::Add: return "add";
    case Op::Kind::Cancel: return "cancel";
    case Op::Kind::Modify: return "modify";
    case Op::Kind::Replace: return "replace";
    case Op::Kind::State: return "state";
    case Op::Kind::Uncross: return "uncross";
    }
    return "?";
}

void printBook(const char* tag, const BookState& s) {
    std::printf("      %s state=%d last=%lld/%llu ref=%lld dwell=%llu\n", tag,
                static_cast<int>(s.state), static_cast<long long>(s.lastTrade),
                static_cast<unsigned long long>(s.lastTradeQty), static_cast<long long>(s.reference),
                static_cast<unsigned long long>(s.dwellStart));
    for (const auto& o : s.orders)
        std::printf("        #%llu p%llu side=%d type=%d px=%lld rem=%llu cum=%llu vis=%llu stop=%lld "
                    "trig=%d ref=%lld age=%llu st=%d tif=%d exp=%llu\n",
                    static_cast<unsigned long long>(std::get<0>(o)),
                    static_cast<unsigned long long>(std::get<1>(o)), std::get<2>(o),
                    std::get<3>(o), static_cast<long long>(std::get<4>(o)),
                    static_cast<unsigned long long>(std::get<5>(o)),
                    static_cast<unsigned long long>(std::get<6>(o)),
                    static_cast<unsigned long long>(std::get<7>(o)),
                    static_cast<long long>(std::get<8>(o)), std::get<9>(o),
                    static_cast<long long>(std::get<10>(o)),
                    static_cast<unsigned long long>(std::get<11>(o)), std::get<12>(o),
                    std::get<13>(o), static_cast<unsigned long long>(std::get<14>(o)));
}

void printEvents(const char* tag, const Recorder& r) {
    std::printf("      %s trades:", tag);
    for (const auto& [id, b, s, p, q] : r.trades)
        std::printf(" t%llu(%llu/%llu %llu@%lld)", static_cast<unsigned long long>(id),
                    static_cast<unsigned long long>(b), static_cast<unsigned long long>(s),
                    static_cast<unsigned long long>(q), static_cast<long long>(p));
    std::printf("\n      %s updates:", tag);
    for (const auto& [id, st, f, rem, px, why] : r.updates)
        std::printf(" #%llu:%d f%llu r%llu r%d", static_cast<unsigned long long>(id), st,
                    static_cast<unsigned long long>(f), static_cast<unsigned long long>(rem), why);
    std::printf("\n");
}

struct Replica {
    MatchingEngine engine;
    Recorder events;
};

void boot(Replica& r, const std::string& journal) {
    setup(r.engine);
    assert(r.engine.enableJournal(journal, Journal::SyncPolicy::GroupCommit));
    r.engine.replayJournal();
    r.engine.start();
    r.engine.getOrderBook(S)->setEventListener(&r.events);
}

// Returns true when A, B and C agree throughout.
bool runSeed(uint64_t seed, size_t nOps, size_t forcedCut) {
    Generator gen(seed);
    const std::vector<Op> flow = gen.flow(nOps);
    const size_t cut = forcedCut != 0 ? forcedCut
                                      : 1 + std::mt19937_64(seed ^ 0x9e3779b97f4a7c15ULL)() % (nOps - 1);

    const std::string base = uniqueTempPath("ckpt_equiv_" + std::to_string(seed));
    const std::string live = base + ".wal", plain = base + ".plain", ckpt = base + ".ckpt";
    for (const auto& p : {live, plain, ckpt}) fs::remove(p);

    Replica a;
    setup(a.engine);
    assert(a.engine.enableJournal(live, Journal::SyncPolicy::GroupCommit));
    a.engine.start();
    a.engine.getOrderBook(S)->setEventListener(&a.events);
    gNow = kClockStart;
    for (size_t i = 0; i < cut; ++i) {
        ++gNow;
        apply(a.engine, flow[i]);
        // Not after the last one: what is due then is what the cut has to carry.
        if (!flow[i].sweep || i + 1 == cut) continue;
        const BookState before = capture(a.engine);
        gMet.sweptBefore += dueOrders(before);
        gMet.reopenBefore += dwellDue(before);
        a.engine.expireOrders(gNow);
    }
    const BookState atCut = capture(a.engine);
    gMet.dueAtCut += dueOrders(atCut);
    // flush(), not commitJournal(): on the io_uring path a commit only
    // submits the write chain, and a copy taken then misses the tail.
    a.engine.getJournal()->flush();
    fs::copy_file(live, plain);
    a.engine.checkpoint();
    a.engine.getJournal()->flush();
    fs::copy_file(live, ckpt);

    Replica b, c;
    boot(b, ckpt);
    boot(c, plain);
    bool ok = b.engine.restoreRefusals() == 0 && b.engine.replayRefusals() == 0 &&
              c.engine.restoreRefusals() == 0 && c.engine.replayRefusals() == 0;
    if (!ok) std::printf("  seed %llu: refusals on restart (cut %zu)\n",
                         static_cast<unsigned long long>(seed), cut);

    bool cLostDwell = atCut.dwellStart != 0;   // until that auction ends
    bool cApart = false;                       // A reopened first: not compared from there
    for (size_t i = cut; ok && i <= nOps; ++i) {
        a.events.clear(); b.events.clear(); c.events.clear();
        if (i > cut) {   // i == cut compares the books as restarted
            const Op& op = flow[i - 1];
            ++gNow;
            apply(a.engine, op); apply(b.engine, op); apply(c.engine, op);
            if (op.sweep) {
                const BookState before = capture(a.engine), cBefore = capture(c.engine);
                gMet.sweptAfter += dueOrders(before);
                for (Replica* r : {&a, &b, &c}) r->engine.expireOrders(gNow);
                ok = sweptByTheRule(before, capture(a.engine)) &&
                     sweptByTheRule(cBefore, capture(c.engine));
                if (!ok)
                    std::printf("  seed %llu: a sweep at op %zu broke the dwell's rule, cut %zu\n",
                                static_cast<unsigned long long>(seed), i, cut);
                if (dwellDue(before)) {
                    // cLostDwell still speaks of the auction before the sweep.
                    ++(cLostDwell ? gMet.reopenAcross : gMet.reopenAfter);
                    if (cLostDwell && !dwellDue(cBefore)) { cApart = true; ++gMet.plainLate; }
                }
                gMet.plainOwn += cApart && dwellDue(cBefore);
            }
        }
        const BookState sa = capture(a.engine), sb = capture(b.engine);
        BookState sc = capture(c.engine);
        cLostDwell = cLostDwell && sa.dwellStart == atCut.dwellStart;
        if (cLostDwell && sc.state == sa.state) sc.dwellStart = sa.dwellStart;
        // The live book's own invariants too: among them, parked stops and
        // trailing stops stay in arrival order through removals (Rule 5.7).
        if (std::string err; !a.engine.getOrderBook(S)->validateIntegrity(&err)) {
            std::printf("  seed %llu: live book invalid at op %zu: %s\n",
                        static_cast<unsigned long long>(seed), i, err.c_str());
            ok = false;
            break;
        }
        const bool sameB = sa == sb && a.events == b.events;
        const bool sameC = cApart || (sa == sc && a.events == c.events);
        if (sameB && sameC) continue;
        ok = false;
        std::printf("  seed %llu: %s diverged at op %zu (%s #%llu), cut %zu\n",
                    static_cast<unsigned long long>(seed),
                    !sameB ? (!sameC ? "B and C" : "B (checkpoint)") : "C (plain journal)", i,
                    i > cut ? kindName(flow[i - 1].kind) : "restart",
                    static_cast<unsigned long long>(i > cut ? flow[i - 1].id : 0), cut);
        printBook("A", sa); printEvents("A", a.events);
        if (!sameB) { printBook("B", sb); printEvents("B", b.events); }
        if (!sameC) { printBook("C", sc); printEvents("C", c.events); }
    }
    a.engine.stop(); b.engine.stop(); c.engine.stop();
    for (const auto& p : {live, plain, ckpt}) fs::remove(p);
    return ok;
}

// ─── The cut of a running engine ────────────────────────────────────────────

constexpr size_t kBooks = 2;    // and workers: symbol s is worker s's
constexpr size_t kBursts = 8;
constexpr uint64_t kBurstTicks = 20;   // clock units a burst's sweeps reach over
constexpr auto kGiveUp = std::chrono::seconds(120);   // on a checkpoint that never comes

// Sees to it that A's cut finds requests queued. A worker's first event of a
// burst waits until the whole burst is queued, and once the journal is over its
// threshold every event waits a little for the cut, which the checkpoint thread
// takes between two requests. Whether it worked is read, not assumed: a request
// not yet processed when the copy is done was queued at the cut.
class CutWatch : public StructuredSink {
public:
    CutWatch(MatchingEngine& cut, size_t threshold) : engine_(cut), threshold_(threshold) {
        setObSink(this);
    }
    ~CutWatch() override { setObSink(nullptr); }

    void log(const LogEvent& e) override {
        if (!e.name.starts_with("checkpoint_")) return;
        std::lock_guard<std::mutex> lk(m_);
        if (e.name == "checkpoint_prepared") {
            if (!prepared_) busy_ = engine_.getProcessedCount() < engine_.getSubmittedCount();
            prepared_ = true;
        } else {
            (e.name == "checkpoint_committed" ? committed_ : failed_) = true;
        }
        cv_.notify_all();
    }
    void queueing(bool on) {
        std::lock_guard<std::mutex> lk(m_);
        queueing_ = on;
        cv_.notify_all();
    }
    void onWorkerEvent() {
        std::unique_lock<std::mutex> lk(m_);
        cv_.wait(lk, [&] { return !queueing_; });
        if (!prepared_ && engine_.getJournal()->needsCheckpoint(threshold_, SIZE_MAX))
            cv_.wait_for(lk, std::chrono::milliseconds(1), [&] { return prepared_; });
    }
    bool prepared() { std::lock_guard<std::mutex> lk(m_); return prepared_; }
    bool busy() { std::lock_guard<std::mutex> lk(m_); return busy_; }
    bool awaitCommitted() {
        std::unique_lock<std::mutex> lk(m_);
        return cv_.wait_for(lk, kGiveUp, [&] { return committed_ || failed_; }) && !failed_;
    }

private:
    MatchingEngine& engine_;
    const size_t threshold_;
    std::mutex m_;
    std::condition_variable cv_;
    bool queueing_ = false, prepared_ = false, committed_ = false, failed_ = false,
         busy_ = false;
};

struct PacedRecorder : Recorder {
    CutWatch* watch = nullptr;
    void onTrade(const Trade& t) override { Recorder::onTrade(t); pace(); }
    void onOrderUpdate(const OrderUpdate& u) override { Recorder::onOrderUpdate(u); pace(); }
    void pace() { if (watch) watch->onWorkerEvent(); }
};

struct AsyncVenue {
    MatchingEngine engine;
    std::array<PacedRecorder, kBooks> events;

    void boot(const std::string& journal, CutWatch* watch = nullptr) {
        for (SymbolId s = 0; s < kBooks; ++s) setup(engine, s);
        assert(engine.enableJournal(journal, Journal::SyncPolicy::GroupCommit));
        engine.replayJournal();
        for (SymbolId s = 0; s < kBooks; ++s) {
            events[s].watch = watch;
            engine.getOrderBook(s)->setEventListener(&events[s]);
        }
        engine.startAsync(kBooks);
    }
};

// A session change waits for the workers, so within a burst it would drain the
// queues: those run at the burst's end.
bool waitsForWorkers(const Op& op) {
    return op.kind == Op::Kind::State || op.kind == Op::Kind::Uncross;
}

using Flows = std::array<std::vector<Op>, kBooks>;

void runBurst(MatchingEngine& e, const Flows& flows, size_t from, size_t to) {
    for (size_t i = from; i < to; ++i)
        for (SymbolId s = 0; s < kBooks; ++s) {
            const Op& op = flows[s][i];
            if (!waitsForWorkers(op)) apply(e, op, s);
            if (op.sweep) e.expireOrders(gNow + (i - from) * kBurstTicks / (to - from));
        }
}

void endBurst(MatchingEngine& e, const Flows& flows, size_t from, size_t to) {
    e.waitForDrain();
    for (size_t i = from; i < to; ++i)
        for (SymbolId s = 0; s < kBooks; ++s)
            if (waitsForWorkers(flows[s][i])) apply(e, flows[s][i], s);
    e.waitForDrain();
}

// Per book: A's dwell start when B restarted without it, 0 if B has it, kApart once
// that auction has ended, on another clock than A's.
using LostDwell = std::array<uint64_t, kBooks>;
constexpr uint64_t kApart = std::numeric_limits<uint64_t>::max();

bool sameVenue(uint64_t seed, size_t burst, const char* tag, AsyncVenue& a, AsyncVenue& other,
               bool compareEvents, LostDwell* lost = nullptr) {
    for (SymbolId s = 0; s < kBooks; ++s) {
        const BookState sa = capture(a.engine, s);
        BookState so = capture(other.engine, s);
        if (lost && (*lost)[s] != 0) {
            if (sa.dwellStart != (*lost)[s]) (*lost)[s] = kApart;
            if ((*lost)[s] == kApart) continue;
            if (so.state == sa.state) so.dwellStart = sa.dwellStart;
        }
        const Recorder &ea = a.events[s], &eo = other.events[s];
        if (sa == so && (!compareEvents || ea == eo)) continue;
        std::printf("  seed %llu: async, book %llu: %s diverged from A after burst %zu%s\n",
                    static_cast<unsigned long long>(seed), static_cast<unsigned long long>(s), tag,
                    burst, compareEvents ? "" : " (as restarted)");
        printBook("A", sa); printBook(tag, so);
        if (compareEvents) { printEvents("A", ea); printEvents(tag, eo); }
        return false;
    }
    return true;
}

bool runAsyncSeed(uint64_t seed, size_t nOps) {
    Flows flows;
    for (size_t s = 0; s < kBooks; ++s) {
        flows[s] = Generator(seed * kBooks + s).flow(nOps);
        // A book closed or halted at a burst's end would refuse the whole next
        // one, which then has nothing to queue; the sync runs have those states.
        for (Op& op : flows[s])
            if (op.state == TradingState::Halted || op.state == TradingState::AuctionClose ||
                op.state == TradingState::PostClose)
                op.state = TradingState::Continuous;
    }
    // In records, of which the two flows journal more than nOps between them:
    // the cut lands in one of the first bursts.
    const size_t threshold = 40 + std::mt19937_64(seed)() % (nOps / 2);

    const std::string base = uniqueTempPath("ckpt_equiv_async_" + std::to_string(seed));
    const std::string live = base + ".wal", plain = base + ".plain", ckpt = base + ".ckpt";
    for (const auto& p : {live, plain, ckpt}) fs::remove(p);

    AsyncVenue a, p;
    std::unique_ptr<AsyncVenue> b;
    LostDwell lost{};
    CutWatch watch(a.engine, threshold);   // before the workers, which log to it
    a.engine.setCheckpointThresholds(threshold, SIZE_MAX);
    a.boot(live, &watch);
    p.boot(plain);

    gNow = kClockStart;
    bool ok = true;
    for (size_t burst = 0; ok && burst < kBursts; ++burst) {
        const size_t from = burst * nOps / kBursts, to = (burst + 1) * nOps / kBursts;
        for (AsyncVenue* v : {&a, &p, b.get()})
            if (v) for (auto& r : v->events) r.clear();
        gNow += kBurstTicks;
        for (SymbolId s = 0; s < kBooks; ++s) gMet.dueInBurst += dueOrders(capture(a.engine, s));

        watch.queueing(true);
        runBurst(a.engine, flows, from, to);
        watch.queueing(false);
        endBurst(a.engine, flows, from, to);
        for (AsyncVenue* v : {&p, b.get()}) {
            if (!v) continue;
            runBurst(v->engine, flows, from, to);
            endBurst(v->engine, flows, from, to);
            ok = ok && sameVenue(seed, burst, v == &p ? "P (never cut)" : "B (restarted)", a, *v,
                                 true, v == &p ? nullptr : &lost);
        }
        if (!ok || b || !watch.prepared()) continue;

        // Cut in this burst: B restarts from the checkpoint and what A's workers
        // journaled after it.
        if (!watch.awaitCommitted() || !a.engine.syncJournalForReports()) {
            std::printf("  seed %llu: async, A's checkpoint did not finish\n",
                        static_cast<unsigned long long>(seed));
            ok = false;
            break;
        }
        gMet.busyCuts += watch.busy();
        fs::copy_file(live, ckpt);
        b = std::make_unique<AsyncVenue>();
        b->boot(ckpt);
        if (b->engine.restoreRefusals() != 0 || b->engine.replayRefusals() != 0) {
            std::printf("  seed %llu: async, refusals on restart\n",
                        static_cast<unsigned long long>(seed));
            ok = false;
        }
        for (SymbolId s = 0; s < kBooks; ++s) {
            const uint64_t start = capture(a.engine, s).dwellStart;
            if (start == 0) continue;
            const bool kept = capture(b->engine, s).dwellStart != 0;
            ++(kept ? gMet.asyncKept : gMet.asyncLost);
            if (!kept) lost[s] = start;
        }
        ok = sameVenue(seed, burst, "B (restarted)", a, *b, false, &lost) && ok;
    }
    if (ok && !b) {
        std::printf("  seed %llu: async, no checkpoint was taken (threshold %zu, %llu records)\n",
                    static_cast<unsigned long long>(seed), threshold,
                    static_cast<unsigned long long>(a.engine.getJournal()->lastIndex()));
        ok = false;
    }
    for (AsyncVenue* v : {&a, &p, b.get()}) if (v) v->engine.stopAsync();
    for (const auto& f : {live, plain, ckpt}) fs::remove(f);
    return ok;
}

}  // namespace

int main(int argc, char** argv) {
    const uint64_t first = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 1;
    const uint64_t seeds = argc > 2 ? std::strtoull(argv[2], nullptr, 10) : 60;
    const size_t ops = argc > 3 ? std::strtoull(argv[3], nullptr, 10) : 400;
    const size_t cut = argc > 4 ? std::strtoull(argv[4], nullptr, 10) : 0;   // to bisect a seed
    size_t failed = 0, runs = 0, asyncRuns = 0;
    const auto count = [&](bool ok) {
        ++runs;
        if (ok) return;
        std::printf("  (breaker band %g, dwell %llu)\n", gBreakerThreshold,
                    static_cast<unsigned long long>(gDwell));
        ++failed;
    };
    for (const auto& [band, dwell] : {std::pair{kBreakerOff, kNoDwellEnd},
                                      std::pair{kTightBand, kNoDwellEnd},
                                      std::pair{kTightBand, kShortDwell}}) {
        gBreakerThreshold = band;
        gDwell = dwell;
        for (uint64_t seed = first; seed < first + seeds; ++seed) {
            count(runSeed(seed, ops, cut));
            if (seed % 3 != 0 && seeds != 1) continue;   // most of an async run is syncs
            ++asyncRuns;
            count(runAsyncSeed(seed, ops));
        }
    }
    if (failed != 0) {
        std::printf("CheckpointEquivalenceTest FAILED: %zu of %zu runs diverged\n", failed, runs);
        return 1;
    }
    std::printf("CheckpointEquivalenceTest: orders expired before the cut %zu, due at it %zu, "
                "expired after it %zu; async: cuts with requests queued %zu of %zu, due in a "
                "burst %zu\n", gMet.sweptBefore, gMet.dueAtCut, gMet.sweptAfter, gMet.busyCuts,
                asyncRuns, gMet.dueInBurst);
    std::printf("CheckpointEquivalenceTest: reopened on the clock before the cut %zu, across it %zu, "
                "after it %zu; plain journal late %zu, then on its own clock %zu; async restarts in "
                "a dwell: start kept %zu, lost %zu\n", gMet.reopenBefore, gMet.reopenAcross,
                gMet.reopenAfter, gMet.plainLate, gMet.plainOwn, gMet.asyncKept, gMet.asyncLost);
    // A few seeds, to reproduce one, may miss a case; the suite's may not.
    if (seeds >= 20 && (gMet.sweptBefore == 0 || gMet.dueAtCut == 0 || gMet.sweptAfter == 0 ||
                        gMet.busyCuts == 0 || gMet.dueInBurst == 0 || gMet.reopenBefore == 0 ||
                        gMet.reopenAcross == 0 || gMet.reopenAfter == 0 || gMet.plainLate == 0 ||
                        gMet.plainOwn == 0)) {
        std::printf("CheckpointEquivalenceTest FAILED: the runs never met one of these cases\n");
        return 1;
    }
    std::printf("CheckpointEquivalenceTest passed: %llu seeds x %zu ops, breaker off and tight, "
                "dwell endless and short\n",
                static_cast<unsigned long long>(seeds), ops);
    return 0;
}
