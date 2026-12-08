// DaySweepWorkerTest — in async mode the session-end DAY sweep runs on each
// book's worker, like every other change the engine makes to a book.
//
// WHAT WAS WRONG. Kill sweeps, expiry and session transitions ran on the
// owning worker as control requests; MatchingEngine::cancelDayOrders, reached
// from endTradingSession and gracefulShutdown(true), walked the books and
// cancelled on the CALLER's thread. Two consequences (round-1 gateway report):
//   1. Durability, GroupCommit only. TcpGateway files every event of a book
//      under the book's worker and releases it at that worker's next step end,
//      whose `durable` came from a sync that ran before. A caller-thread cancel
//      appended after that sync and queued before that step end's push was
//      released with its record still unsynced.
//   2. The worker reads its books without the lock where only the owner
//      mutates (reportAmendOutcome's getOrder, emitReject's sequence draw); a
//      caller-thread sweep broke that (DaySweepAmendRaceTest, for TSan).
//
// WHAT IS PINNED.
//   threads: every event of a book reaches its listener on one thread, the
//            worker that ran the book's orders, through endTradingSession,
//            gracefulShutdown(true) and expireOrders (public, and swept on the
//            caller's thread too); the counts and the per-order
//            day_order_cancelled_at_shutdown line are as before.
//   replay:  replay, and the replay mode it toggles, refuse while the workers
//            run (they would change the workers' books from the caller's thread).
//   durable: under GroupCommit a DAY-sweep cancel is never released to the
//            gateway's downstream before its record is synced. Deterministic:
//            a seam (TcpGatewayTestAccess) holds a step end between its sync
//            and its push while another thread runs the sweep, and the file
//            size limit refuses the next write, so a cancel released early is
//            one the journal never takes.

#include "MatchingEngine.h"
#include "OrderBook.h"
#include "StructuredLog.h"
#include "TcpGateway.h"
#include "TempPath.h"

#include <atomic>
#include <cassert>
#include <csignal>
#include <cstdio>
#include <filesystem>
#include <map>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

namespace OrderMatcher {
// The step-end window and the report pump, which the gateway's event thread
// otherwise runs. The gateway is never started here: this thread pumps.
struct TcpGatewayTestAccess {
    static void setStepEndWindow(TcpGateway& g, std::function<void(size_t)> fn) {
        g.stepEndWindow_ = std::move(fn);
    }
    static void pump(TcpGateway& g) { g.pumpReports(); }
};
// endTradingSession and gracefulShutdown drain the workers before they sweep,
// so neither can run inside a step end the test is holding; the sweep alone can.
struct MatchingEngineTestAccess {
    static size_t cancelDayOrders(MatchingEngine& e, const std::vector<SymbolId>& symbols) {
        return e.cancelDayOrders(symbols);
    }
};
}  // namespace OrderMatcher

using namespace OrderMatcher;
namespace fs = std::filesystem;

namespace {

// Records which threads emitted this book's events, and its cancels.
struct ThreadRecorder : EventListener {
    std::mutex mu;
    std::set<std::thread::id> threads;
    std::set<OrderId> cancelled;
    void note() {
        std::lock_guard<std::mutex> lock(mu);
        threads.insert(std::this_thread::get_id());
    }
    void onTrade(const Trade&) override { note(); }
    void onMarketData(const MarketDataUpdate&) override { note(); }
    void onBookVisible(const BookVisibleUpdate&) override { note(); }
    void onUncross(const UncrossReport&) override { note(); }
    void onTradingState(const TradingStateUpdate&) override { note(); }
    void onOrderUpdate(const OrderUpdate& u) override {
        std::lock_guard<std::mutex> lock(mu);
        threads.insert(std::this_thread::get_id());
        if (u.status == OrderStatus::Cancelled) cancelled.insert(u.orderId);
    }
};

// Counts the sweep's audit lines; the workers log them concurrently.
struct CountingSink : StructuredSink {
    std::atomic<int> dayCancelLines{0};
    void log(const LogEvent& e) override {
        if (e.name == "day_order_cancelled_at_shutdown") dayCancelLines.fetch_add(1);
    }
};

void submit(MatchingEngine& e, SymbolId s, OrderId id, ParticipantId p, Side side, Price px,
            Quantity qty, TimeInForce tif) {
    const auto r = e.submitOrder(s, id, p, side, px, qty, OrderType::Limit, 0, 0, tif);
    assert(r.isAccepted());
    (void)r;
}

// GTD expiry is wall-clock ns; this one is due in 2100.
constexpr uint64_t kNotDue = 4'102'444'800ULL * 1'000'000'000ULL;

void everyEventOnTheBooksWorker() {
    constexpr SymbolId kSymbols = 4;
    MatchingEngine engine;
    std::vector<std::unique_ptr<ThreadRecorder>> recorders;
    for (SymbolId s = 0; s < kSymbols; ++s) {
        engine.addSymbol(s);
        recorders.push_back(std::make_unique<ThreadRecorder>());
        engine.getOrderBook(s)->setEventListener(recorders.back().get());
    }
    CountingSink sink;
    setObSink(&sink);
    engine.startAsync(2);

    // Per book: a DAY buy a GTC sell partly fills, a GTC buy, a DAY sell.
    for (SymbolId s = 0; s < kSymbols; ++s) {
        const OrderId base = 100 * (s + 1);
        submit(engine, s, base + 1, 1, Side::Buy, 100, 10, TimeInForce::DAY);
        submit(engine, s, base + 2, 1, Side::Buy, 99, 10, TimeInForce::GTC);
        submit(engine, s, base + 3, 2, Side::Sell, 102, 10, TimeInForce::DAY);
        submit(engine, s, base + 4, 2, Side::Sell, 100, 4, TimeInForce::GTC);
        const bool gtd = engine.submitOrder(s, base + 5, 1, Side::Buy, 98, 10, OrderType::Limit,
                                            0, 0, TimeInForce::GTD, kNotDue).isAccepted();
        assert(gtd && "GTD order refused");
        (void)gtd;
    }
    engine.waitForDrain();

    // A session end for half the books, then the end-of-day stop for the rest.
    engine.setTradingStateBatch({0, 1}, TradingState::AuctionClose);
    const size_t ended = engine.endTradingSession({0, 1});
    const auto report = engine.gracefulShutdown(/*cancelDayOrders=*/true);
    // The workers still run: expire the GTD orders through the public call.
    engine.expireOrders(kNotDue + 1);
    engine.waitForDrain();
    engine.stopAsync();
    setObSink(nullptr);

    std::printf("  endTradingSession cancelled %zu, gracefulShutdown(true) %zu, %d audit lines\n",
                ended, report.dayOrdersCancelled, sink.dayCancelLines.load());
    assert(ended == 4 && "endTradingSession: two DAY orders on each of two books");
    assert(report.dayOrdersCancelled == 4 && "gracefulShutdown(true): two on each of the other two");
    assert(sink.dayCancelLines.load() == 8 && "one day_order_cancelled_at_shutdown line per cancel");

    const std::thread::id caller = std::this_thread::get_id();
    for (SymbolId s = 0; s < kSymbols; ++s) {
        ThreadRecorder& r = *recorders[s];
        const OrderId base = 100 * (s + 1);
        assert(r.cancelled.count(base + 1) && r.cancelled.count(base + 3) &&
               "the DAY orders were cancelled and their listener told");
        assert(!r.cancelled.count(base + 2) && "a GTC order was swept");
        assert(!engine.getOrderBook(s)->getOrder(base + 5) && "the GTD order did not expire");
        std::printf("  book %u (worker %zu): events on %zu thread(s)%s\n", s, engine.workerOf(s),
                    r.threads.size(), r.threads.count(caller) ? ", one of them the caller's" : "");
        assert(!r.threads.count(caller) && "a book event was emitted on the caller's thread");
        assert(r.threads.size() == 1 &&
               "a book's events came from more than one thread: not all on its worker");
    }
    std::puts("everyEventOnTheBooksWorker passed");
}

void replayRefusedWhileWorkersRun() {
    MatchingEngine engine;
    engine.addSymbol(0);
    engine.startAsync(1);
    int refused = 0;
    try {
        (void)engine.replayEntries({});
    } catch (const std::logic_error&) {
        ++refused;
    }
    try {
        engine.setReplayModeAllBooks(true);
    } catch (const std::logic_error&) {
        ++refused;
    }
    engine.stopAsync();
    assert(refused == 2 && "replay ran on, or changed the mode of, a book its worker owns");
    std::puts("replayRefusedWhileWorkersRun passed");
}

// ── Never ahead of durability ───────────────────────────────────────────────

constexpr SymbolId kSym = 0;
constexpr OrderId kDayOrder = 1;
enum Code : int { kOk = 0, kSetup = 90, kReleasedUnsynced, kNotSwept, kNotHalted, kNotWithheld };

// Hears what the gateway releases downstream.
struct Feed : EventListener {
    std::atomic<int> rests{0};
    std::atomic<bool> dayCancelHeard{false};
    void onOrderUpdate(const OrderUpdate& u) override {
        if (u.orderId != kDayOrder) return;
        if (u.status == OrderStatus::Accepted) rests.fetch_add(1);
        if (u.status == OrderStatus::Cancelled) dayCancelHeard.store(true);
    }
};

int durabilityChild(const std::string& path) {
    MatchingEngine engine;
    engine.addSymbol(kSym);
    if (!engine.enableJournal(path, Journal::SyncPolicy::GroupCommit)) return kSetup;
    Feed feed;
    engine.getOrderBook(kSym)->setEventListener(&feed);
    TcpGateway gateway(engine);
    gateway.enableExecutionReports();

    // Armed once: at that step end, between its sync and its push, run the
    // DAY sweep on another thread. Waits until the sweep has finished, or has
    // queued work behind this request (which only this worker can run).
    std::atomic<bool> armed{false};
    std::atomic<bool> windowClosed{false};   // the sweeper is assigned and the wait is over
    std::atomic<bool> swept{false};
    std::atomic<size_t> sweptCount{0};
    std::thread sweeper;
    TcpGatewayTestAccess::setStepEndWindow(gateway, [&](size_t) {
        if (!armed.exchange(false)) return;
        sweeper = std::thread([&] {
            sweptCount.store(MatchingEngineTestAccess::cancelDayOrders(engine, {kSym}));
            swept.store(true);
        });
        while (!swept.load() && engine.getSubmittedCount() - engine.getProcessedCount() < 2)
            std::this_thread::yield();
        windowClosed.store(true);
    });
    engine.startAsync(1);

    if (!engine.submitOrder(kSym, kDayOrder, 1, Side::Buy, 100, 10, OrderType::Limit, 0, 0,
                            TimeInForce::DAY).isAccepted())
        return kSetup;
    engine.waitForDrain();
    TcpGatewayTestAccess::pump(gateway);
    if (feed.rests.load() != 1) return kSetup;

    // That step end synced: everything so far is on disk. Refuse the next
    // write, so a record still batched when its cancel is released never
    // reaches the disk at all.
    std::signal(SIGXFSZ, SIG_IGN);
    const rlim_t limit = fs::file_size(path) + sizeof(JournalEntry) / 2;
    struct rlimit rl{limit, limit};
    if (setrlimit(RLIMIT_FSIZE, &rl) != 0) return kSetup;

    // Any request will do for the step end: a cancel of an unknown order
    // appends nothing.
    armed.store(true);
    if (!engine.submitCancel(kSym, 999).isAccepted()) return kSetup;
    while (!windowClosed.load()) std::this_thread::yield();
    sweeper.join();
    engine.waitForDrain();
    TcpGatewayTestAccess::pump(gateway);

    std::printf("  child: swept %zu, journal halted %d, cancel heard %d, withheld %llu\n",
                sweptCount.load(), engine.getJournal()->halted() ? 1 : 0,
                feed.dayCancelHeard.load() ? 1 : 0,
                (unsigned long long)gateway.reportsWithheld());
    std::fflush(stdout);   // the child leaves by _exit
    if (feed.dayCancelHeard.load()) return kReleasedUnsynced;
    if (sweptCount.load() != 1 || engine.getOrderBook(kSym)->getOrder(kDayOrder)) return kNotSwept;
    if (!engine.getJournal()->halted()) return kNotHalted;
    if (gateway.reportsWithheld() == 0) return kNotWithheld;
    engine.stopAsync();
    return kOk;
}

void daySweepCancelNeverAheadOfItsSync() {
    const std::string path = uniqueTempPath("day_sweep_durable.wal");
    fs::remove(path);
    std::fflush(nullptr);
    const pid_t pid = fork();
    if (pid == 0) _exit(durabilityChild(path));
    int status = 0;
    waitpid(pid, &status, 0);
    fs::remove(path);
    const int rc = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    std::printf("  child exit %d\n", rc);
    assert(rc != kReleasedUnsynced &&
           "a DAY-sweep cancel was released downstream before its record was synced");
    assert(rc == kOk);
    std::puts("daySweepCancelNeverAheadOfItsSync passed");
}

}  // namespace

// An argument names one case, to run it alone.
int main(int argc, char** argv) {
    const std::string only = argc > 1 ? argv[1] : "";
    if (only.empty() || only == "threads") everyEventOnTheBooksWorker();
    if (only.empty() || only == "replay") replayRefusedWhileWorkersRun();
    if (only.empty() || only == "durable") daySweepCancelNeverAheadOfItsSync();
    std::puts("DaySweepWorkerTest passed");
    return 0;
}
