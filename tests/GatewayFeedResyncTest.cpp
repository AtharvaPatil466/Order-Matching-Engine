// GatewayFeedResyncTest — a market-data feed behind TcpGateway's durable report
// path hears trading-state changes, and recovers from events the gateway's
// queue dropped by a snapshot delivered in order, built from durable state only.
//
// WHAT WAS WRONG. The gateway's BookTap forwarded trades, order updates, depth,
// book-visible updates and uncross reports, nothing else: a halt never reached
// the feed. And the report queue drops an event when full ("the worker never
// blocks"): a feed behind it then disagreed with the book for the rest of the
// session, with nothing to resync from but the live book, which can be ahead of
// what the gateway has released (MD-9).
//
// WHAT IS PINNED.
//   1. onTradingState reaches the downstream after durability, in order with
//      the book's other events, on an async engine; a sync engine's tap passes
//      it straight on.
//   2. Flood the queue (a tiny one, with the event thread held still), rebuild
//      each book from what the downstream hears, quiesce: the rebuilt book is
//      the engine's displayed book for every symbol, with drops and snapshots
//      observed. The resync of the last losses comes from the expiry sweep's
//      step ends: a quiet book is not left wrong.
//      The shared-memory feed (/orderbook_md's MarketDataPublisher) rides the
//      same flood: a reader of its ring rebuilds every symbol's L2 depth from
//      the incremental entries and the snapshots it republishes, and holds the
//      engine's displayed depth at every level.
//   3. A request whose journal write is refused shows nothing: neither its
//      state change nor a snapshot of the book it left needing one.
//
// The event thread is held by its tick handler (setTickHandler), which runs
// after each pass's pumpReports: while held, nothing leaves the queue, so the
// workers overflow it deterministically.

#include "MarketDataPublisher.h"
#include "MatchingEngine.h"
#include "MultiplexListener.h"
#include "OrderBook.h"
#include "TcpGateway.h"
#include "TempPath.h"

#include <atomic>
#include <cassert>
#include <csignal>
#include <cstdio>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace OrderMatcher;

namespace {

// Rebuilds one book's displayed orders from what the gateway delivers, as an
// order-level feed would; a snapshot replaces the book. Called on the gateway's
// event thread, read by the test thread.
struct RebuiltFeed : EventListener {
    struct Shown { Side side; Price price; Quantity qty; };
    std::mutex mu;
    std::map<OrderId, Shown> book;
    std::vector<TradingStateUpdate> states;
    std::vector<char> sequence;   // 'R' rest, 'H' state change, 'S' snapshot
    int snapshots = 0;

    void take(OrderId id, Quantity qty) {
        auto it = book.find(id);
        if (it == book.end()) return;
        it->second.qty -= std::min(it->second.qty, qty);
        if (it->second.qty == 0) book.erase(it);
    }
    void onBookVisible(const BookVisibleUpdate& u) override {
        std::lock_guard<std::mutex> lock(mu);
        switch (u.action) {
        case BookVisibleUpdate::Action::Rest:
            book[u.orderId] = Shown{u.side, u.price, u.quantity};
            sequence.push_back('R');
            break;
        case BookVisibleUpdate::Action::Reduce: take(u.orderId, u.quantity); break;
        case BookVisibleUpdate::Action::Remove: book.erase(u.orderId); break;
        }
    }
    void onOrderUpdate(const OrderUpdate& u) override {
        std::lock_guard<std::mutex> lock(mu);
        if (u.status == OrderStatus::Cancelled || u.status == OrderStatus::CancelledBySTP ||
            u.status == OrderStatus::Filled)
            book.erase(u.orderId);
    }
    void onTrade(const Trade& t) override {
        std::lock_guard<std::mutex> lock(mu);
        take(t.buyOrderId, t.quantity);
        take(t.sellOrderId, t.quantity);
    }
    void onTradingState(const TradingStateUpdate& u) override {
        std::lock_guard<std::mutex> lock(mu);
        states.push_back(u);
        sequence.push_back('H');
    }
    void onBookSnapshot(const BookSnapshotEvent& s) override {
        std::lock_guard<std::mutex> lock(mu);
        book.clear();
        for (const auto& e : s.orders) book[e.orderId] = Shown{e.side, e.price, e.displayed};
        ++snapshots;
        sequence.push_back('S');
    }
    // Whether this is `engineBook`'s displayed book, order for order.
    bool matches(const OrderBook& engineBook) {
        const BookSnapshotEvent truth = engineBook.displayedSnapshot();
        std::lock_guard<std::mutex> lock(mu);
        if (truth.orders.size() != book.size()) return false;
        for (const auto& e : truth.orders) {
            auto it = book.find(e.orderId);
            if (it == book.end() || it->second.side != e.side || it->second.price != e.price ||
                it->second.qty != e.displayed)
                return false;
        }
        return true;
    }
};

// What a reader of the shared-memory ring holds: per symbol, price -> shown
// shares per side. A Snapshot entry replaces the symbol's book with its levels;
// an incremental entry sets or removes one level.
struct ShmDepth {
    using Side2 = std::map<Price, Quantity>;
    std::map<SymbolId, Side2> bids, asks;
    int snapshots = 0;

    // Read everything the ring holds; false if the reader lost entries.
    bool drain(MarketDataSubscriber& sub) {
        ShmEntry e{};
        for (;;) {
            const PollResult r = sub.poll(e);
            if (r == PollResult::Empty) return true;
            if (r != PollResult::Entry) return false;
            apply(e);
        }
    }
    void apply(const ShmEntry& e) {
        if (e.type == ShmEntry::Type::Snapshot) {
            Side2& b = bids[e.symbolId] = {};
            Side2& a = asks[e.symbolId] = {};
            for (uint32_t i = 0; i < e.bidCount; ++i)
                b[e.bidLevels[i].price] = e.bidLevels[i].totalQuantity;
            for (uint32_t i = 0; i < e.askCount; ++i)
                a[e.askLevels[i].price] = e.askLevels[i].totalQuantity;
            ++snapshots;
            return;
        }
        Side2& side = (e.update.side == Side::Buy ? bids : asks)[e.symbolId];
        if (e.update.action == MarketDataUpdate::Action::Delete || e.update.level.totalQuantity == 0)
            side.erase(e.update.level.price);
        else
            side[e.update.level.price] = e.update.level.totalQuantity;
    }
};

// The engine's displayed depth of one side, price -> shares.
std::map<Price, Quantity> displayedDepth(const OrderBook& book, Side side) {
    std::map<Price, Quantity> depth;
    for (const auto& o : book.displayedSnapshot().orders)
        if (o.side == side) depth[o.price] += o.displayed;
    return depth;
}

// Holds the gateway's event thread in its tick handler on request, and counts
// its passes. Set before gateway.start().
struct EventThreadHold {
    std::atomic<bool> hold{false};
    std::atomic<bool> held{false};
    std::atomic<uint64_t> passes{0};
    void install(TcpGateway& gw) {
        gw.setTickHandler([this] {
            passes.fetch_add(1, std::memory_order_acq_rel);
            while (hold.load(std::memory_order_acquire)) {
                held.store(true, std::memory_order_release);
                std::this_thread::yield();
            }
            held.store(false, std::memory_order_release);
        });
    }
    void stop() {
        hold.store(true, std::memory_order_release);
        while (!held.load(std::memory_order_acquire)) std::this_thread::yield();
    }
    void go() { hold.store(false, std::memory_order_release); }
    // Two more passes start: at least one whole pumpReports ran after this call.
    void settle() {
        const uint64_t from = passes.load(std::memory_order_acquire);
        while (passes.load(std::memory_order_acquire) < from + 2) std::this_thread::yield();
    }
};

void restOne(MatchingEngine& e, SymbolId sym, OrderId id, Side side, Price px, Quantity qty) {
    const SubmitResult r = e.submitOrder(sym, id, 1, side, px, qty, OrderType::Limit);
    assert(r.isAccepted());
}

// ── 1. State changes reach the feed ─────────────────────────────────────────

void stateChangesReachTheFeed() {
    {
        MatchingEngine engine;
        engine.addSymbol(0);
        RebuiltFeed feed;
        engine.getOrderBook(0)->setEventListener(&feed);
        TcpGateway gateway(engine);
        EventThreadHold thread;
        thread.install(gateway);
        gateway.enableExecutionReports();
        engine.startAsync(1);
        assert(gateway.start(0));
        restOne(engine, 0, 1, Side::Buy, 100, 10);
        assert(engine.setTradingStateBatch({0}, TradingState::Halted) == 1);
        engine.waitForDrain();
        thread.settle();
        {
            std::lock_guard<std::mutex> lock(feed.mu);
            assert(feed.states.size() == 1 && "the halt never reached the feed behind the gateway");
            assert(feed.states[0].fromState == TradingState::Continuous &&
                   feed.states[0].state == TradingState::Halted && feed.states[0].symbolId == 0);
            assert(feed.sequence.size() == 2 && feed.sequence[0] == 'R' && feed.sequence[1] == 'H' &&
                   "the halt overtook the rest before it");
        }
        gateway.stop();
        engine.stopAsync();
    }
    {
        MatchingEngine engine;   // sync: the tap passes events straight on
        engine.addSymbol(0);
        RebuiltFeed feed;
        engine.getOrderBook(0)->setEventListener(&feed);
        TcpGateway gateway(engine);
        gateway.enableExecutionReports();
        engine.start();
        assert(engine.setTradingStateBatch({0}, TradingState::Halted) == 1);
        std::lock_guard<std::mutex> lock(feed.mu);
        assert(feed.states.size() == 1 && "a sync engine's tap swallowed the halt");
    }
    std::puts("  a halt reaches the feed in order, async and sync");
}

// ── 2. Loss leads to a snapshot, in order ───────────────────────────────────

void lossIsRepairedBySnapshot() {
    constexpr SymbolId kSymbols = 4;
    constexpr size_t kTinyQueue = 64;
    constexpr int kRounds = 6;
    constexpr int kRequestsPerRound = 300;

    MarketDataPublisher shm("obmd_resync_" + std::to_string(::getpid()), 1 << 16);
    assert(shm.start());
    MatchingEngine engine;
    std::vector<std::unique_ptr<RebuiltFeed>> feeds;
    std::vector<std::unique_ptr<MarketDataPublisher::MdListener>> shmFeeds;
    std::vector<MultiplexListener> both(kSymbols);
    for (SymbolId s = 0; s < kSymbols; ++s) {
        engine.addSymbol(s);
        feeds.push_back(std::make_unique<RebuiltFeed>());
        shmFeeds.push_back(shm.createListener(s));
        both[s].add(feeds.back().get());
        both[s].add(shmFeeds.back().get());
        engine.getOrderBook(s)->setEventListener(&both[s]);
    }
    TcpGateway gateway(engine);
    EventThreadHold thread;
    thread.install(gateway);
    gateway.enableExecutionReports(kTinyQueue);
    engine.startAsync(2);
    assert(gateway.start(0));

    std::mt19937 rng(20261207);
    std::vector<std::pair<SymbolId, OrderId>> live;
    OrderId next = 1;
    for (int round = 0; round < kRounds; ++round) {
        thread.stop();   // nothing leaves the queue: it overflows
        for (int i = 0; i < kRequestsPerRound; ++i) {
            if (!live.empty() && rng() % 4 == 0) {
                const size_t k = rng() % live.size();
                engine.cancelOrder(live[k].first, live[k].second);
                live[k] = live.back();
                live.pop_back();
                continue;
            }
            const SymbolId sym = static_cast<SymbolId>(rng() % kSymbols);
            const Side side = rng() % 2 ? Side::Buy : Side::Sell;
            // Buys 95..104, sells 100..109: they cross, so there are trades.
            const Price px = side == Side::Buy ? 95 + static_cast<Price>(rng() % 10)
                                               : 100 + static_cast<Price>(rng() % 10);
            restOne(engine, sym, next, side, px, 1 + static_cast<Quantity>(rng() % 20));
            live.emplace_back(sym, next++);
        }
        engine.waitForDrain();
        thread.go();
        thread.settle();
    }
    assert(gateway.reportsDropped() > 0 && "the queue never overflowed: this proves nothing");

    // Quiesce. No request reaches the books now; the expiry sweep's step end on
    // each worker is what resyncs a book whose snapshot could not be queued.
    for (int sweep = 0; sweep < 100 && gateway.booksAwaitingResync() != 0; ++sweep) {
        engine.expireOrdersFromClock();
        engine.waitForDrain();
        thread.settle();
    }
    thread.settle();

    int snapshots = 0;
    for (SymbolId s = 0; s < kSymbols; ++s) {
        {
            std::lock_guard<std::mutex> lock(feeds[s]->mu);
            snapshots += feeds[s]->snapshots;
        }
        if (!feeds[s]->matches(*engine.getOrderBook(s))) {
            std::printf("  symbol %u: the rebuilt book is not the engine's displayed book\n",
                        static_cast<unsigned>(s));
            assert(false && "the feed behind the gateway disagrees with the book after quiescing");
        }
    }
    assert(gateway.booksAwaitingResync() == 0 && "a book that lost events was never resynced");
    assert(gateway.snapshotsQueued() > 0);
    assert(snapshots > 0 && "no snapshot reached a feed");

    MarketDataSubscriber reader(shm.shmName().substr(1));
    ShmDepth depth;
    assert(reader.connect() && depth.drain(reader) && "the ring lapped its reader");
    for (SymbolId s = 0; s < kSymbols; ++s) {
        const OrderBook& book = *engine.getOrderBook(s);
        if (depth.bids[s] != displayedDepth(book, Side::Buy) ||
            depth.asks[s] != displayedDepth(book, Side::Sell)) {
            std::printf("  symbol %u: the shared-memory reader's depth is not the engine's\n",
                        static_cast<unsigned>(s));
            assert(false && "the shared-memory feed disagrees with the book after quiescing");
        }
    }
    assert(depth.snapshots > 0 && "the shared-memory feed republished no snapshot");
    std::printf("  %llu reports dropped, %llu snapshots queued, %d delivered (%d on shared "
                "memory); every book and every shared-memory depth matches\n",
                static_cast<unsigned long long>(gateway.reportsDropped()),
                static_cast<unsigned long long>(gateway.snapshotsQueued()), snapshots,
                depth.snapshots);
    gateway.stop();
    engine.stopAsync();
}

// ── 3. Nothing for a refused write, snapshot included ───────────────────────

enum Code : int { kOk = 0, kSetup = 90, kNoDrop, kStateShown, kSnapshotShown, kSnapshotTaken,
                  kNotPending };

int refusedWriteChild(const std::string& path) {
    constexpr int kWholeRecords = 2;   // the sequence lease, the resting order
    std::signal(SIGXFSZ, SIG_IGN);
    const rlim_t bytes = sizeof(JournalFileHeader) + kWholeRecords * sizeof(JournalEntry) +
                         sizeof(JournalEntry) / 2;
    struct rlimit rl{bytes, bytes};
    if (setrlimit(RLIMIT_FSIZE, &rl) != 0) return kSetup;

    // GroupCommit: a request's record joins the step's batch, the request is
    // applied, and the step end writes the batch. The halt's record is then
    // refused with the halt applied, as a batch is (Rule 2.7). Under Immediate
    // the record goes down before the request is applied, so a refused one
    // leaves nothing to show and nothing to resync.
    MatchingEngine engine;
    engine.addSymbol(0);
    if (!engine.enableJournal(path, Journal::SyncPolicy::GroupCommit)) return kSetup;
    RebuiltFeed feed;
    engine.getOrderBook(0)->setEventListener(&feed);
    TcpGateway gateway(engine);
    EventThreadHold thread;
    thread.install(gateway);
    gateway.enableExecutionReports(8);
    engine.startAsync(1);
    if (!gateway.start(0)) return kSetup;

    // The rest: its update, depth, book-visible and step end, delivered.
    if (!engine.submitOrder(0, 1, 1, Side::Sell, 100, 10, OrderType::Limit).isAccepted())
        return kSetup;
    engine.waitForDrain();
    thread.settle();
    thread.stop();
    // Four cancels of no order: an update and a step end each, unjournaled.
    // The 8 slots are full.
    for (OrderId id = 900; id < 904; ++id) engine.cancelOrder(0, id);
    engine.waitForDrain();
    // The halt is applied, its 'H' is dropped (the book needs a resync), and
    // its record is the write the disk refuses at the step end: the journal
    // halts.
    (void)engine.setTradingStateBatch({0}, TradingState::Halted);
    if (gateway.reportsDropped() == 0) return kNoDrop;
    thread.go();
    thread.settle();
    // Step ends on the worker from here on are not durable: no snapshot.
    for (int i = 0; i < 3; ++i) {
        engine.expireOrdersFromClock();
        engine.waitForDrain();
        thread.settle();
    }
    {
        std::lock_guard<std::mutex> lock(feed.mu);
        if (!feed.states.empty()) return kStateShown;
        if (feed.snapshots != 0) return kSnapshotShown;
    }
    if (gateway.snapshotsQueued() != 0) return kSnapshotTaken;
    if (gateway.booksAwaitingResync() != 1) return kNotPending;
    gateway.stop();
    engine.stopAsync();
    return kOk;
}

void refusedWriteShowsNothing() {
    const std::string path = uniqueTempPath("gateway_feed_resync_halt.wal");
    std::filesystem::remove(path);
    std::fflush(nullptr);
    const pid_t pid = fork();
    if (pid == 0) _exit(refusedWriteChild(path));
    int status = 0;
    waitpid(pid, &status, 0);
    std::filesystem::remove(path);
    const int rc = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    std::printf("  refused write: child exit %d\n", rc);
    assert(rc != kNoDrop && "the queue never overflowed: this proves nothing");
    assert(rc != kStateShown && "the feed heard a state change the journal refused");
    assert(rc != kSnapshotShown && "the feed got a snapshot after the journal refused a write");
    assert(rc != kSnapshotTaken && "a snapshot was taken at a step end that was not durable");
    assert(rc != kNotPending && "the book that lost its 'H' is not awaiting a resync");
    assert(rc == kOk);
    std::puts("  a refused write shows nothing, snapshot included");
}

}  // namespace

// An argument names one case, to run it alone.
int main(int argc, char** argv) {
    const std::string only = argc > 1 ? argv[1] : "";
    if (only.empty() || only == "state") stateChangesReachTheFeed();
    if (only.empty() || only == "loss") lossIsRepairedBySnapshot();
    if (only.empty() || only == "refused") refusedWriteShowsNothing();
    std::puts("GatewayFeedResyncTest passed");
    return 0;
}
