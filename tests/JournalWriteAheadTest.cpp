// JournalWriteAheadTest — a request whose record the disk refuses changes
// nothing: after the refusal the book in memory is the book a restart builds
// from the journal (Rule 2.7, JOURNAL-6).
//
// A cancel, a modify and a cancel-replace were already recorded before they
// were applied (JournalRecordBeforeEventTest pins those). A new order, a
// session transition, an uncross and an expiry sweep were applied first and
// recorded after, so the record that failed left its operation standing in
// memory until a restart dropped it: an order resting or traded, a state
// flipped, a cross printed, every expired order of a sweep gone.
//
// Each case runs in a forked child. The setup writes whole records; then the
// file size limit (RLIMIT_FSIZE, SIGXFSZ ignored, so write(2) answers EFBIG)
// is set so that the case's k-th record is the one the disk refuses. The child
// prints the book it holds — every order, the trading state, the last and
// reference prices the breaker reads, the trade-id and arrival counters a
// restart restores — and the book a fresh engine replays from the same file,
// and exits non-zero if they differ. k = 0 refuses nothing: the replay must
// still match (a replace that meets an expired maker).

#include "MatchingEngine.h"
#include "OrderBook.h"
#include "TempPath.h"

#include <atomic>
#include <cassert>
#include <csignal>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <random>
#include <sstream>
#include <string>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

using namespace OrderMatcher;

namespace {

constexpr SymbolId kSym = 1;
constexpr Price kPx = 1'000'000;
constexpr uint64_t kExpiry = 1'000;     // GTD expiry on the test clock
constexpr uint64_t kBefore = 500;       // the clock while the setup runs
constexpr uint32_t kDate = 20261208;

enum Code : int { kOk = 0, kSetup = 90, kNotHalted, kDiverged };

std::atomic<uint64_t> gClock{kBefore};

using Step = std::function<bool(MatchingEngine&)>;

struct Case {
    const char* name;
    Step setup;    // false: setup failed
    Step action;   // the path under test; its return is ignored
    int failAt;    // which of the action's records the disk refuses; 0 none
};

SubmitResult order(MatchingEngine& e, OrderId id, ParticipantId p, Side side, Price px,
                   Quantity qty, OrderType type = OrderType::Limit,
                   TimeInForce tif = TimeInForce::GTC, uint64_t expiry = 0) {
    return e.submitOrder(kSym, id, p, side, px, qty, type, 0, 0, tif, expiry);
}

bool rest(MatchingEngine& e, OrderId id, ParticipantId p, Side side, Price px, Quantity qty,
          OrderType type = OrderType::Limit, TimeInForce tif = TimeInForce::GTC,
          uint64_t expiry = 0) {
    const bool ok = order(e, id, p, side, px, qty, type, tif, expiry).isAccepted();
    e.waitForDrain();
    return ok;
}

std::string fingerprint(MatchingEngine& e) {
    OrderBook& b = *e.getOrderBook(kSym);
    std::ostringstream out;
    const auto prices = b.checkpointPricesLocked();
    out << "state=" << static_cast<int>(b.getTradingState()) << " last=" << prices.lastTrade
        << " ref=" << prices.reference << " lastQty=" << prices.lastTradeQty
        << " nextTrade=" << b.nextTradeIdLocked() << " nextArrival=" << b.nextArrivalLocked()
        << "\n";
    b.forEachOrderLocked([&](const Order& o) {
        out << "  id=" << o.id << " side=" << static_cast<int>(o.side) << " px=" << o.price
            << " rem=" << o.remainingQty << " cum=" << o.cumQty << " vis=" << o.visibleQty
            << " type=" << static_cast<int>(o.type) << " inBook=" << o.inBook
            << " trig=" << o.isStopTriggered << " age=" << o.arrivalSeq << "\n";
    });
    return out.str();
}

// The soft limit only, so the child can lift it again to replay.
bool limitFileSize(rlim_t bytes) {
    std::signal(SIGXFSZ, SIG_IGN);
    struct rlimit rl{};
    if (getrlimit(RLIMIT_FSIZE, &rl) != 0) return false;
    rl.rlim_cur = bytes;
    return setrlimit(RLIMIT_FSIZE, &rl) == 0;
}

bool liftFileSizeLimit() {
    struct rlimit rl{};
    if (getrlimit(RLIMIT_FSIZE, &rl) != 0) return false;
    rl.rlim_cur = rl.rlim_max;
    return setrlimit(RLIMIT_FSIZE, &rl) == 0;
}

void configure(MatchingEngine& e) {
    e.addSymbol(kSym);
    e.setExpiryClock([] { return gClock.load(); });
}

int child(const std::string& path, const Case& c, bool async) {
    std::string live;
    {
        MatchingEngine e;
        configure(e);
        if (!e.enableJournal(path, Journal::SyncPolicy::Immediate)) return kSetup;
        if (async) e.startAsync(1); else e.start();
        if (!c.setup(e) || e.getJournal()->halted()) return kSetup;
        if (c.failAt > 0) {
            // Every record so far is whole on disk (Immediate).
            const auto size = std::filesystem::file_size(path);
            const rlim_t limit = size + (c.failAt - 1) * sizeof(JournalEntry) +
                                 sizeof(JournalEntry) / 2;
            if (!limitFileSize(limit)) return kSetup;
        }
        (void)c.action(e);
        e.waitForDrain();
        const bool halted = e.getJournal()->halted();
        if (!liftFileSizeLimit()) return kSetup;
        live = fingerprint(e);
        if (async) e.stopAsync(); else e.stop();
        if (c.failAt > 0 && !halted) return kNotHalted;
    }
    MatchingEngine restarted;
    configure(restarted);
    if (!restarted.enableJournal(path)) return kSetup;
    restarted.replayJournal();
    const std::string replayed = fingerprint(restarted);
    if (live == replayed) return kOk;
    std::printf("    live:\n%s    replayed:\n%s", live.c_str(), replayed.c_str());
    std::fflush(stdout);   // the child leaves by _exit
    return kDiverged;
}

int runCase(const Case& c, bool async) {
    const std::string path = uniqueTempPath("write_ahead.wal");
    std::filesystem::remove(path);
    std::fflush(nullptr);
    gClock.store(kBefore);
    const pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) _exit(child(path, c, async));
    int status = 0;
    assert(waitpid(pid, &status, 0) == pid);
    std::filesystem::remove(path);
    const int rc = WIFEXITED(status) ? WEXITSTATUS(status) : -WTERMSIG(status);
    const char* what = rc == kOk         ? "live book = replayed book"
                       : rc == kDiverged  ? "DIVERGED: the live book is not the replayed book"
                       : rc == kNotHalted ? "the journal did not halt"
                                          : "setup failed";
    std::printf("  %-5s %-46s %s\n", async ? "async" : "sync", c.name, what);
    return rc;
}

// ── The paths ───────────────────────────────────────────────────────────────

constexpr ParticipantId kMaker = 1, kMaker2 = 2, kTaker = 3;

// A trade at kPx seeds the breaker's reference (it is journaled; the breaker's
// configured reference is not).
bool seedReference(MatchingEngine& e) {
    return rest(e, 900, kMaker, Side::Sell, kPx, 1) && rest(e, 901, kTaker, Side::Buy, kPx, 1);
}

std::vector<Case> cases() {
    return {
        {"new order that rests",
         [](MatchingEngine& e) { return rest(e, 1, kMaker, Side::Sell, kPx + 10, 10); },
         [](MatchingEngine& e) { return order(e, 2, kTaker, Side::Buy, kPx, 10).isAccepted(); },
         1},
        {"new order that trades",
         [](MatchingEngine& e) {
             return rest(e, 1, kMaker, Side::Sell, kPx, 10) &&
                    rest(e, 2, kMaker2, Side::Sell, kPx + 1, 10);
         },
         [](MatchingEngine& e) { return order(e, 3, kTaker, Side::Buy, kPx + 1, 15).isAccepted(); },
         1},
        // Its match meets an expired GTD maker: that maker's cancel is the
        // first record, the order's own the second.
        {"new order meeting an expired maker, cancel fails",
         [](MatchingEngine& e) {
             const bool ok = rest(e, 1, kMaker, Side::Sell, kPx, 10, OrderType::Limit,
                                  TimeInForce::GTD, kExpiry) &&
                             rest(e, 2, kMaker2, Side::Sell, kPx, 10);
             gClock.store(kExpiry + 1);
             return ok;
         },
         [](MatchingEngine& e) { return order(e, 3, kTaker, Side::Buy, kPx, 10).isAccepted(); },
         1},
        {"new order meeting an expired maker, add fails",
         [](MatchingEngine& e) {
             const bool ok = rest(e, 1, kMaker, Side::Sell, kPx, 10, OrderType::Limit,
                                  TimeInForce::GTD, kExpiry) &&
                             rest(e, 2, kMaker2, Side::Sell, kPx, 10);
             gClock.store(kExpiry + 1);
             return ok;
         },
         [](MatchingEngine& e) { return order(e, 3, kTaker, Side::Buy, kPx, 10).isAccepted(); },
         2},
        // In band at kPx, then +10% past the 5% breaker: the order trips it.
        {"new order that trips the breaker",
         [](MatchingEngine& e) {
             return seedReference(e) && rest(e, 1, kMaker, Side::Sell, kPx, 5) &&
                    rest(e, 2, kMaker2, Side::Sell, kPx + 100'000, 10);
         },
         [](MatchingEngine& e) {
             return order(e, 3, kTaker, Side::Buy, kPx + 100'000, 15).isAccepted();
         },
         1},
        {"new order that trips the breaker, trip record fails",
         [](MatchingEngine& e) {
             return seedReference(e) && rest(e, 1, kMaker, Side::Sell, kPx, 5) &&
                    rest(e, 2, kMaker2, Side::Sell, kPx + 100'000, 10);
         },
         [](MatchingEngine& e) {
             return order(e, 3, kTaker, Side::Buy, kPx + 100'000, 15).isAccepted();
         },
         2},
        // PreOpen -> Continuous is the opening cross.
        {"transition PreOpen -> Continuous",
         [](MatchingEngine& e) {
             return e.beginTradingSession({kSym}, kDate) == 1 &&
                    rest(e, 1, kMaker, Side::Sell, kPx, 10) &&
                    rest(e, 2, kTaker, Side::Buy, kPx + 5, 6);
         },
         [](MatchingEngine& e) {
             return e.setTradingStateBatch({kSym}, TradingState::Continuous) == 1;
         },
         1},
        // Continuous -> PostClose cancels the parked on-close orders.
        {"transition Continuous -> PostClose",
         [](MatchingEngine& e) {
             return rest(e, 1, kMaker, Side::Sell, kPx, 10, OrderType::MOC) &&
                    rest(e, 2, kTaker, Side::Buy, kPx, 10, OrderType::LOC) &&
                    rest(e, 3, kTaker, Side::Buy, kPx - 10, 10);
         },
         [](MatchingEngine& e) {
             return e.setTradingStateBatch({kSym}, TradingState::PostClose) == 1;
         },
         1},
        {"uncross (the opening cross)",
         [](MatchingEngine& e) {
             return e.beginTradingSession({kSym}, kDate) == 1 &&
                    rest(e, 1, kMaker, Side::Sell, kPx, 10) &&
                    rest(e, 2, kTaker, Side::Buy, kPx + 5, 6);
         },
         [](MatchingEngine& e) { return e.uncrossBatch({kSym}) == 1; },
         1},
        // The order trips the breaker; buyers and sellers then meet in the
        // auction, and the reopen crosses them.
        {"volatility auction reopening cross",
         [](MatchingEngine& e) {
             return seedReference(e) && rest(e, 1, kMaker, Side::Sell, kPx + 100'000, 10) &&
                    rest(e, 2, kTaker, Side::Buy, kPx + 100'000, 4) &&
                    e.getOrderBook(kSym)->getTradingState() == TradingState::VolatilityAuction &&
                    rest(e, 3, kTaker, Side::Buy, kPx + 100'000, 3);
         },
         [](MatchingEngine& e) { return e.resumeVolatilityAuctions() == 1; },
         1},
        // Three orders due; the second cancel's record is refused.
        {"expiry sweep halting after its first cancel",
         [](MatchingEngine& e) {
             for (OrderId id = 1; id <= 3; ++id)
                 if (!rest(e, id, kMaker, Side::Buy, kPx - static_cast<Price>(id), 10,
                           OrderType::Limit, TimeInForce::GTD, kExpiry))
                     return false;
             return rest(e, 4, kMaker, Side::Buy, kPx - 10, 10);
         },
         [](MatchingEngine& e) {
             e.expireOrders(kExpiry + 1);
             return true;
         },
         2},
        // Nothing refused: a replace whose sweep meets an expired maker. Its
        // record went ahead of the expiry's, so replay traded the maker.
        {"replace meeting an expired maker (no failure)",
         [](MatchingEngine& e) {
             const bool ok = rest(e, 1, kMaker, Side::Sell, kPx, 10, OrderType::Limit,
                                  TimeInForce::GTD, kExpiry) &&
                             rest(e, 2, kMaker2, Side::Sell, kPx, 10) &&
                             rest(e, 3, kTaker, Side::Buy, kPx - 10, 10);
             gClock.store(kExpiry + 1);
             return ok;
         },
         [](MatchingEngine& e) {
             return e.submitCancelReplace(kSym, 3, kPx, 10, kTaker).isAccepted();
         },
         0},
    };
}

// ── A random flow, nothing refused ──────────────────────────────────────────
// Orders, stops, cancels, replaces, time passing, expiry sweeps, sessions and
// crosses at random; the live book must be the book replay builds. Against the
// code before write-ahead, 9 of these 12 runs diverged with no write refused,
// and 6 still did with replaces left out.
bool randomFlowMatchesReplay(uint64_t seed, bool async) {
    const std::string path = uniqueTempPath("write_ahead_random.wal");
    std::filesystem::remove(path);
    gClock.store(kBefore);
    std::mt19937_64 rng(seed);
    std::string live;
    {
        MatchingEngine e;
        configure(e);
        if (!e.enableJournal(path, Journal::SyncPolicy::GroupCommit)) return false;
        if (async) e.startAsync(1); else e.start();
        std::vector<OrderId> placed;
        OrderId next = 1;
        for (int i = 0; i < 4000; ++i) {
            const int op = static_cast<int>(rng() % 100);
            const Side side = (rng() & 1) ? Side::Buy : Side::Sell;
            const Price px = kPx - 10'000 + static_cast<Price>(rng() % 21) * 1000;
            const Quantity qty = 1 + rng() % 50;
            const ParticipantId p = 1 + rng() % 6;
            if (op < 55) {
                const bool gtd = rng() % 3 == 0;
                const OrderType type = rng() % 10 == 0 ? OrderType::IOC : OrderType::Limit;
                const uint64_t expiry = gtd ? gClock.load() + 1 + rng() % 400 : 0;
                if (order(e, next, p, side, px, qty, type,
                          gtd ? TimeInForce::GTD : TimeInForce::GTC, expiry).isAccepted()) {
                    placed.push_back(next);
                }
                ++next;
            } else if (op < 62) {
                (void)e.submitOrder(kSym, next++, p, side, 0, qty, OrderType::Stop, px);
            } else if (op < 72 && !placed.empty()) {
                (void)e.submitCancel(kSym, placed[rng() % placed.size()]);
            } else if (op < 82 && !placed.empty()) {
                (void)e.submitCancelReplace(kSym, placed[rng() % placed.size()], px, qty + 50);
            } else if (op < 92) {
                gClock.fetch_add(50 + rng() % 100);   // time passes; lazy expiry may fire
            } else if (op < 95) {
                e.expireOrders(gClock.load());
            } else if (op < 97) {
                (void)e.beginTradingSession({kSym}, kDate + static_cast<uint32_t>(i));
            } else if (op < 99) {
                (void)e.setTradingStateBatch({kSym}, TradingState::Continuous);
            } else {
                (void)e.uncrossBatch({kSym});
            }
        }
        e.waitForDrain();
        e.commitJournal();
        live = fingerprint(e);
        if (async) e.stopAsync(); else e.stop();
    }
    MatchingEngine restarted;
    configure(restarted);
    const bool opened = restarted.enableJournal(path);
    if (opened) restarted.replayJournal();
    const std::string replayed = opened ? fingerprint(restarted) : std::string();
    std::filesystem::remove(path);
    const bool same = opened && live == replayed;
    std::printf("  %-5s random flow, seed %-28llu %s\n", async ? "async" : "sync",
                static_cast<unsigned long long>(seed),
                same ? "live book = replayed book" : "DIVERGED: the live book is not the replayed book");
    if (!same) std::printf("    live:\n%s    replayed:\n%s", live.c_str(), replayed.c_str());
    return same;
}

}  // namespace

int main() {
    int failures = 0;
    for (const Case& c : cases())
        for (const bool async : {false, true})
            if (runCase(c, async) != kOk) ++failures;
    for (uint64_t seed = 1; seed <= 6; ++seed)
        for (const bool async : {false, true})
            if (!randomFlowMatchesReplay(seed, async)) ++failures;
    std::printf("%d case(s) failed\n", failures);
    assert(failures == 0 && "a refused record left the live book unlike the replayed one");
    std::puts(failures == 0 ? "JournalWriteAheadTest passed" : "JournalWriteAheadTest FAILED");
    return failures == 0 ? 0 : 1;
}
