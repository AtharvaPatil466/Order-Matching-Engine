// ReportRegenerationTest — a report a crash kept from the store is made again
// from the journal, once, with the number it had (lane reports; ReportRebuild.h).
//
// WHAT WAS WRONG. A report is stored after its record is synced and its request
// answered. A crash in between lost it: the client held an Ack for an order
// whose Accepted or fill never came, on any reconnect, and the next report took
// the lost one's number, so nothing showed that one was missing.
//
// WHAT IS PINNED
//   crash:      a venue process is killed (SIGKILL) while its store sync is held
//               on a latch, its records synced and its requests answered. The
//               restart stores the missing reports; what clients had been told
//               keeps its numbers; a session resuming from its last number gets
//               the rest, then live reports, with no gap and no duplicate.
//   everycut:   the store cut at every record, whole and torn, is brought back
//               to the same streams, and a second restart adds nothing.
//   strangers:  an old store, a journal replaced by an empty or a longer one,
//               another journal's reports and a new store beside a checkpoint are
//               each marked at the journal's end, and number on from what they
//               hold. Files from before journals had a number still belong together.
//   checkpoint: a checkpoint waits for the reports of the records it drops; one
//               whose store has failed is refused and the records stay.
//   stuckstore: the shutdown's checkpoint is refused, not waited for, when the
//               store's sync does not return.
//   gonestore:  so is one whose store's file was removed, with no flush since.
//   short/long: the same after a checkpoint of a few records, and of many.
//   handover:   a report handed over after the event thread's take goes out
//               before a later record's that it has taken.
//   leg:        a refused duplicate of a resting order's id leaves the order's
//               cumulative quantity alone, as does its id on another symbol.

#include "GatewayStreamClient.h"
#include "MatchingEngine.h"
#include "ParticipantAuth.h"
#include "ReportRebuild.h"
#include "ReportStore.h"
#include "StructuredLog.h"
#include "TempPath.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <sys/resource.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace OrderMatcher {
struct TcpGatewayTestAccess {
    static void setStoreSyncWindow(TcpGateway& g, std::function<void()> fn) {
        g.storeSyncWindow_ = std::move(fn);
    }
    static void setTakenWindow(TcpGateway& g, std::function<void()> fn) {
        g.takenWindow_ = std::move(fn);
    }
    static void setStopWait(TcpGateway& g, std::chrono::milliseconds wait) { g.stopWait_ = wait; }
};
}  // namespace OrderMatcher

using namespace OrderMatcher;
namespace fs = std::filesystem;

namespace {

constexpr ParticipantId kMaker = 1, kTaker = 2;

std::string fresh(const char* name) {
    const std::string p = uniqueTempPath(name);
    fs::remove(p);
    return p;
}

OrderRequest order(ParticipantId p, OrderId id, Side side, Price price, Quantity qty,
                   SymbolId symbol = 0, OrderType type = OrderType::Limit) {
    OrderRequest r{};
    r.type = OrderRequest::Type::NewOrder;
    r.symbolId = symbol;
    r.orderId = id;
    r.participantId = p;
    r.side = side;
    r.price = price;
    r.qty = qty;
    r.orderType = type;
    r.tif = TimeInForce::GTC;
    return r;
}

void login(ParticipantAuth& auth) {
    auth.addCredential("maker", "m", {kMaker});
    auth.addCredential("taker", "t", {kTaker});
}

// One run of the binary's boot and order port, over given files.
struct Venue {
    MatchingEngine engine;
    ParticipantAuth auth;
    TcpGateway gateway{engine};
    uint64_t added{0};
    Venue(const std::string& journal, const std::string& storePath) {
        login(auth);
        engine.addSymbol(0);
        engine.addSymbol(1);
        std::string err;
        auto store = std::make_unique<ReportStore>();
        CHECK(store->open(storePath, err), err.c_str());
        ReportRebuild rebuild(*store);
        CHECK(engine.enableJournal(journal, Journal::SyncPolicy::GroupCommit), "journal");
        engine.setReplayListener(&rebuild);
        engine.replayJournal();
        engine.setReplayListener(nullptr);
        CHECK(rebuild.finish(err), err.c_str());
        added = rebuild.added();
        gateway.setParticipantAuth(&auth);
        gateway.enableExecutionReports();
        CHECK(gateway.adoptReportStore(std::move(store), err), err.c_str());
    }
    void start() {
        engine.startAsync(2);
        CHECK(gateway.start(0), "gateway start");
    }
    ~Venue() {
        gateway.stop();
        engine.stopAsync();
    }
};

// The journal alone, replayed into the store: how many reports it added.
uint64_t rebuildInto(const std::string& journal, const std::string& storePath) {
    return Venue(journal, storePath).added;
}

using Streams = std::vector<std::string>;
std::string show(const GatewayResponse& r) {
    return std::to_string(static_cast<int>(r.type)) + "/" + std::to_string(r.orderId) + "/" +
           std::to_string(static_cast<int>(r.orderUpdate.status)) + "/" +
           std::to_string(r.orderUpdate.filledQty) + "/" +
           std::to_string(r.orderUpdate.remainingQty) + "/" +
           std::to_string(static_cast<int>(r.rejectReason)) + "/" + std::to_string(r.sequenceId) +
           "/" + std::to_string(r.orderUpdate.timestamp);
}
Streams streamsOf(const std::string& storePath) {
    ReportStore s;
    std::string err;
    CHECK(s.open(storePath, err), err.c_str());
    Streams out;
    for (const ParticipantId p : {kMaker, kTaker})
        (void)s.read(p, 1, s.last(p), [&](const GatewayResponse& r, const GatewayReportStream& at) {
            out.push_back(std::to_string(p) + "#" + std::to_string(at.streamSeq) + " " + show(r));
        });
    CHECK(out.size() == s.reportsStored(), "a stored report does not read back");
    return out;
}

struct Hold {
    std::mutex mu;
    std::condition_variable cv;
    bool reached{false}, released{false};
    void arrive() {
        std::unique_lock<std::mutex> lock(mu);
        reached = true;
        cv.notify_all();
        cv.wait(lock, [&] { return released; });
    }
    void awaitArrival() {
        std::unique_lock<std::mutex> lock(mu);
        cv.wait(lock, [&] { return reached; });
    }
    void release() {
        std::lock_guard<std::mutex> lock(mu);
        released = true;
        cv.notify_all();
    }
};

// ── crash ──────────────────────────────────────────────────────────────────

// What the maker had been told when the venue died.
struct Told { uint64_t seq; char text[200]; };

[[noreturn]] void venueThatDies(const std::string& journal, const std::string& store, int out) {
    auto* v = new Venue(journal, store);
    auto* hold = new Hold;
    static std::atomic<bool> armed{false};
    TcpGatewayTestAccess::setStoreSyncWindow(v->gateway, [hold] {
        if (armed.load()) hold->arrive();
    });
    v->start();
    Session maker(v->gateway.port(), "maker", "m"), taker(v->gateway.port(), "taker", "t");
    CHECK(maker.resume(kMaker, 0).r.type == kAck, "resume");
    CHECK(maker.request(order(kMaker, 1, Side::Sell, 100, 10)).r.type == kAck, "resting sell");
    CHECK(taker.request(order(kTaker, 1, Side::Buy, 100, 4)).r.type == kAck, "first take");
    CHECK(maker.await([](const Frame& f) { return f.r.type == kTrade; }), "first fill");
    armed = true;   // from here no report reaches the disk, or anyone
    CHECK(taker.request(order(kTaker, 2, Side::Buy, 100, 3)).r.type == kAck, "second take");
    hold->awaitArrival();
    CHECK(maker.request(order(kMaker, 2, Side::Buy, 90, 5, 1)).r.type == kAck, "another book");
    CHECK(maker.request(order(kMaker, 3, Side::Buy, 100, 5, 0, OrderType::FOK)).r.type == kAck,
          "a FOK the worker refuses");
    CHECK(taker.request(order(kTaker, 3, Side::Buy, 100, 3)).r.type == kAck, "third take");
    for (const Frame& f : maker.reports) {
        Told t{f.stream.streamSeq, {}};
        std::snprintf(t.text, sizeof t.text, "%s", show(f.r).c_str());
        CHECK(::write(out, &t, sizeof t) == static_cast<ssize_t>(sizeof t), "pipe");
    }
    const Told end{0, {}};
    CHECK(::write(out, &end, sizeof end) == static_cast<ssize_t>(sizeof end), "pipe");
    for (;;) ::pause();
}

void aCrashBetweenTheSyncAndTheStore() {
    const std::string journal = fresh("regen_crash.wal"), store = fresh("regen_crash.reports");
    int fds[2];
    CHECK(::pipe(fds) == 0, "pipe");
    std::fflush(nullptr);
    const pid_t pid = ::fork();
    CHECK(pid >= 0, "fork");
    if (pid == 0) {
        ::close(fds[0]);
        venueThatDies(journal, store, fds[1]);
    }
    ::close(fds[1]);
    std::vector<Told> told;
    for (Told t{}; ::read(fds[0], &t, sizeof t) == static_cast<ssize_t>(sizeof t) && t.seq != 0;)
        told.push_back(t);
    ::close(fds[0]);
    ::kill(pid, SIGKILL);
    int status = 0;
    ::waitpid(pid, &status, 0);
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL, "the venue died before it was killed");
    CHECK(told.size() == 2, "the maker was told its Accepted and one fill");

    Venue v(journal, store);
    std::printf("  %llu reports made again\n", static_cast<unsigned long long>(v.added));
    // Accepted of T2, T3, M2; the FOK's Accepted and refusal; two trades, twice.
    CHECK(v.added >= 9, "reports the crash lost were not made again");
    v.start();
    Session maker(v.gateway.port(), "maker", "m"), taker(v.gateway.port(), "taker", "t");
    CHECK(maker.resume(kMaker, 0).r.type == kAck, "resume, all of it");
    CHECK(taker.request(order(kTaker, 4, Side::Buy, 99, 1)).r.type == kAck, "a live order");
    CHECK(maker.request(order(kMaker, 4, Side::Sell, 99, 1)).r.type == kAck, "a live fill");
    const bool heard =
        maker.await([](const Frame& f) { return f.r.type == kTrade && f.r.orderId == 4; });
    if (!heard)
        for (const Frame& f : maker.reports)
            std::fprintf(stderr, "  %d#%llu %s\n", static_cast<int>(f.stream.participant),
                         static_cast<unsigned long long>(f.stream.streamSeq), show(f.r).c_str());
    CHECK(heard, "the live fill's report");
    uint64_t next = 1;
    Quantity filled = 0;
    int refusals = 0;
    for (const Frame& f : maker.reports) {
        CHECK(f.stream.streamSeq == next, "a gap or a duplicate in the maker's stream");
        if (next <= told.size())
            CHECK(show(f.r) == told[next - 1].text, "a number the maker had seen changed");
        if (f.r.type == kTrade && f.r.orderId == 1) filled = f.r.orderUpdate.filledQty;
        refusals += f.r.orderId == 3 && f.r.orderUpdate.status == OrderStatus::Rejected;
        ++next;
    }
    CHECK(filled == 10, "the maker's fills do not add up to its order");
    CHECK(refusals == 1, "the refused FOK is told once");
    fs::remove(journal);
    fs::remove(store);
    std::puts("aCrashBetweenTheSyncAndTheStore passed");
}

// ── everycut ───────────────────────────────────────────────────────────────

void someTrading(Venue& v, OrderId from, int rounds) {
    Session maker(v.gateway.port(), "maker", "m"), taker(v.gateway.port(), "taker", "t");
    for (int i = 0; i < rounds; ++i) {
        const OrderId id = from + static_cast<OrderId>(i);
        const SymbolId s = static_cast<SymbolId>(i % 2);
        CHECK(maker.request(order(kMaker, id, Side::Sell, 100, 5, s)).r.type == kAck, "maker");
        CHECK(taker.request(order(kTaker, id, Side::Buy, 100, 3, s)).r.type == kAck, "taker");
        CHECK(taker.request(order(kTaker, 500 + id, Side::Buy, 101, 90, s, OrderType::FOK)).r.type ==
                  kAck, "refused");
    }
}

void copyTo(const std::string& from, const std::string& to, uint64_t bytes) {
    fs::copy_file(from, to, fs::copy_options::overwrite_existing);
    fs::resize_file(to, bytes);
}

void everyCutOfTheStoreComesBack() {
    const std::string journal = fresh("regen_cut.wal"), store = fresh("regen_cut.reports");
    {
        Venue v(journal, store);
        v.start();
        someTrading(v, 1, 8);
    }
    const Streams whole = streamsOf(store);
    CHECK(whole.size() >= 40, "the flow gave reports");
    const std::string cut = fresh("regen_cut.cut");
    const uint64_t size = fs::file_size(store);
    // The first record is the mark a new store's boot leaves.
    int cuts = 0;
    for (uint64_t at = ReportStore::kHeaderBytes + ReportStore::kRecordBytes; at <= size;
         at += ReportStore::kRecordBytes)
        for (const uint64_t torn : {uint64_t{0}, uint64_t{ReportStore::kRecordBytes / 2}}) {
            if (at + torn > size) continue;
            copyTo(store, cut, at + torn);
            const uint64_t before = streamsOf(cut).size();
            CHECK(rebuildInto(journal, cut) == whole.size() - before, "it added another number");
            CHECK(streamsOf(cut) == whole, "a cut store came back with other streams");
            CHECK(rebuildInto(journal, cut) == 0, "a second restart added reports");
            ++cuts;
        }
    // And no store at all: a whole journal gives every report from the first.
    fs::remove(cut);
    CHECK(rebuildInto(journal, cut) == whole.size() && streamsOf(cut) == whole,
          "a new store beside a whole journal");
    for (const auto& f : {journal, store, cut}) fs::remove(f);
    std::printf("everyCutOfTheStoreComesBack passed: %d cuts, %zu reports\n", cuts, whole.size());
}

// ── strangers ──────────────────────────────────────────────────────────────

void aStoreAndAJournalThatDoNotBelongTogether() {
    const std::string journal = fresh("regen_str.wal"), store = fresh("regen_str.reports");
    const std::string other = fresh("regen_str.other"), copy = fresh("regen_str.copy");
    {
        Venue v(journal, store);
        v.start();
        someTrading(v, 1, 6);
    }
    const auto goesOn = [&](const std::string& j, const std::string& s, const char* what) {
        const Streams before = streamsOf(s);
        CHECK(rebuildInto(j, s) == 0, what);
        CHECK(streamsOf(s) == before, what);
        CHECK(rebuildInto(j, s) == 0, what);   // and it is marked: the next boot agrees
        {
            Venue v(j, s);
            v.start();
            someTrading(v, 300, 1);
        }
        const Streams after = streamsOf(s);
        CHECK(after.size() > before.size(), what);
    };
    // A store from before marks: the same reports, no mark.
    {
        ReportStore from, to;
        std::string err;
        CHECK(from.open(store, err) && to.open(copy, err), err.c_str());
        for (const ParticipantId p : {kMaker, kTaker})
            (void)from.read(p, 1, from.last(p),
                            [&](const GatewayResponse& r, const GatewayReportStream&) {
                                CHECK(to.append(p, r) != 0, "append");
                            });
        CHECK(to.flush() && !to.marked(), "an unmarked store");
    }
    fs::copy_file(journal, other);
    goesOn(other, copy, "an old store");
    // A journal that ends before the store's mark: replaced, or put back.
    fs::remove(other);
    fs::copy_file(store, copy, fs::copy_options::overwrite_existing);
    goesOn(other, copy, "an empty journal beside a full store");
    // Reports after the mark that this journal does not hold.
    {
        fs::copy_file(store, copy, fs::copy_options::overwrite_existing);
        fs::remove(other);
        fs::copy_file(journal, other);
        ReportStore s;
        std::string err;
        CHECK(s.open(copy, err), err.c_str());
        GatewayResponse r{};
        r.type = kUpdate;
        r.orderId = 4242;
        CHECK(s.append(kMaker, r) != 0 && s.flush(), "a stray report");
    }
    goesOn(other, copy, "a stray report after the mark");
    // Another journal, longer than the store's: its index alone would pass.
    fs::remove(other);
    fs::remove(copy);
    {
        Venue v(other, copy);
        v.start();
        someTrading(v, 1, 12);
    }
    fs::copy_file(store, copy, fs::copy_options::overwrite_existing);
    goesOn(other, copy, "another journal that is longer");
    // Files from before journals had a number: nothing to compare, so the reports
    // a crash kept from the store are made again as they were then.
    {
        const Streams whole = streamsOf(store);
        for (const bool journalToo : {true, false}) {
            fs::copy_file(journal, other, fs::copy_options::overwrite_existing);
            copyTo(store, copy, ReportStore::kHeaderBytes + 5 * ReportStore::kRecordBytes);
            if (journalToo) {
                std::fstream f(other, std::ios::in | std::ios::out | std::ios::binary);
                f.seekp(offsetof(JournalFileHeader, fileId));
                f.write("\0\0\0\0", 4);
                CHECK(f.good(), "a journal without a number");
            } else {   // and a store whose marks name none: cut at one, and say it so again
                for (uint64_t records = 5;; ++records) {
                    copyTo(store, copy, ReportStore::kHeaderBytes + records * ReportStore::kRecordBytes);
                    ReportStore s;
                    std::string err;
                    CHECK(s.open(copy, err), err.c_str());
                    if (s.reportsAfterMark() != 0) continue;
                    CHECK(s.mark(s.markedThrough()) && s.markedJournal() == 0, "a mark without a number");
                    break;
                }
            }
            const uint64_t had = streamsOf(copy).size();
            CHECK(had < whole.size() && rebuildInto(other, copy) == whole.size() - had &&
                      streamsOf(copy) == whole, "files without a number");
        }
    }
    // A new store beside a checkpointed journal.
    fs::remove(other);
    fs::copy_file(journal, other);
    fs::remove(copy);
    {
        MatchingEngine e;
        e.addSymbol(0);
        e.addSymbol(1);
        CHECK(e.enableJournal(other, Journal::SyncPolicy::GroupCommit), "journal");
        e.replayJournal();
        e.checkpoint();
    }
    goesOn(other, copy, "a new store beside a checkpoint");
    for (const auto& f : {journal, store, other, copy}) fs::remove(f);
    std::puts("aStoreAndAJournalThatDoNotBelongTogether passed");
}

// ── checkpoint ─────────────────────────────────────────────────────────────

size_t snapshots(const std::string& journal) {
    Journal j(journal, Journal::SyncPolicy::GroupCommit, 64);
    size_t n = 0;
    for (const auto& e : j.readAll(true, true)) n += e.entryType == JournalEntry::Type::Snapshot;
    return n;
}

void aCheckpointWaitsForTheStore() {
    const std::string journal = fresh("regen_ckpt.wal"), store = fresh("regen_ckpt.reports");
    const std::string copy = fresh("regen_ckpt.copy");
    Streams whole;
    {
        Venue v(journal, store);
        Hold hold;
        std::atomic<bool> armed{true};
        TcpGatewayTestAccess::setStoreSyncWindow(v.gateway, [&] {
            if (armed.exchange(false)) hold.arrive();
        });
        v.start();
        Session maker(v.gateway.port(), "maker", "m");
        CHECK(maker.request(order(kMaker, 1, Side::Sell, 100, 5)).r.type == kAck, "order");
        hold.awaitArrival();
        std::atomic<bool> done{false};
        std::thread checkpoint([&] { v.engine.checkpoint(); done = true; });
        // Nothing here can fail for being slow: only a checkpoint that did not
        // wait can be done.
        for (int i = 0; i < 100; ++i) {
            CHECK(!done, "a checkpoint dropped a record whose report was not stored");
            CHECK(maker.request(order(kMaker, 100 + static_cast<OrderId>(i), Side::Sell, 101, 1))
                      .r.type == kAck, "the port answers meanwhile");
        }
        CHECK(!done, "a checkpoint dropped a record whose report was not stored");
        hold.release();
        checkpoint.join();
    }
    CHECK(snapshots(journal) >= 1, "the checkpoint was taken once the store had caught up");
    CHECK(streamsOf(store).size() == 101, "every order's Accepted is stored");
    // After stop(), with a DAY sweep only the gateway's queue has heard of.
    {
        Venue v(journal, store);
        v.start();
        {
            Session maker(v.gateway.port(), "maker", "m");
            OrderRequest day = order(kMaker, 900, Side::Sell, 102, 5);
            day.tif = TimeInForce::DAY;
            CHECK(maker.request(day).r.type == kAck, "a DAY order");
        }
        v.gateway.stop();
        CHECK(v.engine.gracefulShutdown(true).dayOrdersCancelled == 1, "the DAY sweep");
    }
    whole = streamsOf(store);
    CHECK(std::any_of(whole.begin(), whole.end(),
                      [](const std::string& s) { return s.find("/900/") != std::string::npos &&
                          s.find("/" + std::to_string(static_cast<int>(OrderStatus::Cancelled)) + "/")
                              != std::string::npos; }),
          "a DAY cancel after stop() was dropped with its record");
    for (const auto& f : {journal, store, copy}) fs::remove(f);
    std::puts("aCheckpointWaitsForTheStore passed");
}

// A checkpoint of few records can hold more of its own (counters, positions,
// orders), one of many (`rounds`) far fewer. What follows it must be placed
// after the store's mark either way.
void aCrashAfterACheckpoint(int rounds) {
    const std::string journal = fresh("regen_short.wal"), store = fresh("regen_short.reports");
    const std::string cut = fresh("regen_short.cut");
    uint64_t atCheckpoint = 0;
    {
        Venue v(journal, store);
        v.start();
        if (rounds != 0) someTrading(v, 100, rounds);
        Session maker(v.gateway.port(), "maker", "m"), taker(v.gateway.port(), "taker", "t");
        CHECK(maker.request(order(kMaker, 1, Side::Sell, 99, 10)).r.type == kAck, "resting");
        CHECK(taker.request(order(kTaker, 1, Side::Buy, 99, 4)).r.type == kAck, "take");
        const uint64_t before = v.engine.getJournal()->lastIndex();
        v.engine.checkpoint();
        if (v.engine.getJournal()->lastIndex() < before) {
            // Journal format v3: the index starts again at a checkpoint, and the
            // boot marks the store at the journal's end. v4 keeps it.
            std::puts("aCrashAfterACheckpoint SKIPPED: this journal's index does not outlive one");
            return;
        }
        atCheckpoint = fs::file_size(store);
        CHECK(taker.request(order(kTaker, 2, Side::Buy, 99, 3)).r.type == kAck, "take again");
        CHECK(maker.request(order(kMaker, 2, Side::Buy, 90, 5, 1)).r.type == kAck, "another");
    }
    CHECK(snapshots(journal) >= 1, "the checkpoint was taken");
    const Streams whole = streamsOf(store);
    copyTo(store, cut, atCheckpoint);
    const uint64_t missing = whole.size() - streamsOf(cut).size();
    CHECK(missing >= 4, "reports after the checkpoint");
    CHECK(rebuildInto(journal, cut) == missing, "each report after the checkpoint, once");
    CHECK(streamsOf(cut) == whole, "other streams after a checkpoint");
    CHECK(rebuildInto(journal, cut) == 0, "a second restart added reports");
    CHECK(rebuildInto(journal, store) == 0, "a whole store got more reports");
    for (const auto& f : {journal, store, cut}) fs::remove(f);
    std::puts("aCrashAfterACheckpoint passed");
}

enum FailedChild : int { kOk = 0, kSetup = 10, kNotFailed, kDropped };

int failedStoreChild(const std::string& journal, const std::string& store) {
    ::signal(SIGXFSZ, SIG_IGN);
    Venue v(journal, store);
    v.start();
    Session maker(v.gateway.port(), "maker", "m");
    if (maker.request(order(kMaker, 1, Side::Sell, 100, 5)).r.type != kAck) return kSetup;
    // Room for the journal, a third of a record's size, and not for the store.
    const rlim_t cap = fs::file_size(store) + 8 * ReportStore::kRecordBytes;
    const struct rlimit rl{cap, cap};
    if (::setrlimit(RLIMIT_FSIZE, &rl) != 0) return kSetup;
    for (OrderId id = 2; id < 40 && !v.gateway.reportStoreFailed(); ++id)
        if (maker.request(order(kMaker, id, Side::Sell, 100, 5)).r.type != kAck) break;
    for (int i = 0; i < 2000 && !v.gateway.reportStoreFailed(); ++i) ::usleep(5'000);
    if (!v.gateway.reportStoreFailed()) return kNotFailed;
    v.engine.checkpoint();
    return snapshots(journal) == 0 ? kOk : kDropped;
}

void aFailedStoreRefusesTheCheckpoint() {
    const std::string journal = fresh("regen_fail.wal"), store = fresh("regen_fail.reports");
    std::fflush(nullptr);
    const pid_t pid = ::fork();
    if (pid == 0) ::_exit(failedStoreChild(journal, store));
    int status = 0;
    ::waitpid(pid, &status, 0);
    const int rc = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    std::printf("  store write refused, then a checkpoint: child exit %d\n", rc);
    CHECK(rc != kDropped, "a checkpoint dropped the records a failed store still needs");
    CHECK(rc == kOk, "the failed-store child failed");
    // Restarted with room, the store catches up on all of it.
    CHECK(rebuildInto(journal, store) != 0, "nothing was made again after the store failed");
    const std::string again = fresh("regen_fail.again");
    (void)rebuildInto(journal, again);
    CHECK(streamsOf(store) == streamsOf(again), "the failed store's streams came back whole");
    for (const auto& f : {journal, store, again}) fs::remove(f);
    std::puts("aFailedStoreRefusesTheCheckpoint passed");
}

// The shutdown's checkpoint needs the reports of a sweep that ran after stop(),
// and the store's sync does not return: no checkpoint, and stop() says so.
void aStoreSyncThatDoesNotReturnRefusesTheLastCheckpoint() {
    const std::string journal = fresh("regen_stuck.wal"), store = fresh("regen_stuck.reports");
    {
        Venue v(journal, store);
        Hold hold;
        std::atomic<bool> armed{false};
        TcpGatewayTestAccess::setStoreSyncWindow(v.gateway, [&] {
            if (armed.exchange(false)) hold.arrive();
        });
        v.start();
        {
            Session maker(v.gateway.port(), "maker", "m");
            OrderRequest day = order(kMaker, 1, Side::Sell, 102, 5);
            day.tif = TimeInForce::DAY;
            CHECK(maker.request(day).r.type == kAck, "a DAY order");
        }
        CHECK(v.gateway.stop(), "nothing holds the first stop");
        TcpGatewayTestAccess::setStopWait(v.gateway, std::chrono::milliseconds(50));
        armed = true;
        (void)v.engine.gracefulShutdown(true);
        const bool stopped = v.gateway.stop();
        TcpGatewayTestAccess::setStopWait(v.gateway, std::chrono::minutes(5));
        hold.release();
        CHECK(snapshots(journal) == 0, "a checkpoint dropped a record whose report was not stored");
        CHECK(!stopped, "and the caller hears that the store did not finish");
        CHECK(v.gateway.stop(), "once the sync is back it does");
    }
    CHECK(rebuildInto(journal, store) == 0, "the store has every report");
    CHECK(streamsOf(store).size() == 2, "the order's Accepted and its cancel");
    for (const auto& f : {journal, store}) fs::remove(f);
    std::puts("aStoreSyncThatDoesNotReturnRefusesTheLastCheckpoint passed");
}

// The store's file taken away from a running venue. A checkpoint would drop the
// only records its reports can be made from, although each was stored; and with
// no report since, no flush has found out.
void aStoreWhoseFileIsGoneRefusesTheCheckpoint() {
    const std::string journal = fresh("regen_gone.wal"), store = fresh("regen_gone.reports");
    const std::string aside = fresh("regen_gone.aside"), again = fresh("regen_gone.again");
    {
        Venue v(journal, store);
        v.start();
        Session maker(v.gateway.port(), "maker", "m");
        CHECK(maker.request(order(kMaker, 1, Side::Sell, 100, 5)).r.type == kAck, "order");
        CHECK(maker.await([](const Frame& f) { return f.r.type == kUpdate; }), "stored and told");
        fs::rename(store, aside);
        v.engine.checkpoint();
        CHECK(snapshots(journal) == 0, "a checkpoint dropped the records a lost store needs");
        CHECK(v.gateway.reportStoreFailed(), "and the operator is told");
        CHECK(maker.request(order(kMaker, 2, Side::Sell, 100, 5)).r.type == kError,
              "an order was taken whose reports nobody could be sent");
    }
    CHECK(snapshots(journal) == 0, "nor does the shutdown's");
    // Lost for good, beside a journal no checkpoint has shortened: made again.
    CHECK(rebuildInto(journal, again) == 1, "a new store gets every report");
    fs::rename(aside, store);
    (void)rebuildInto(journal, store);
    CHECK(streamsOf(store) == streamsOf(again), "and the old one, put back, holds the same");
    for (const auto& f : {journal, store, again}) fs::remove(f);
    std::puts("aStoreWhoseFileIsGoneRefusesTheCheckpoint passed");
}

// ── handover ───────────────────────────────────────────────────────────────

// Holds the worker that accepts `watched`, once: its Accepted is handed over,
// its trade is not matched yet.
struct HoldAccepted : StructuredSink {
    OrderId watched{0};
    std::atomic<bool> armed{false};
    Hold hold;
    void log(const LogEvent& e) override {
        if (!armed || e.name != events::kOrderAccepted) return;
        for (const auto& [key, value] : e.fields)
            if (key == "order_id" && value == std::to_string(watched) && armed.exchange(false))
                hold.arrive();
    }
};

// Symbol 0's worker is held inside its record, after its first report; symbol
// 1's, a later record, is done. The event thread has taken all of that and is
// held; the first worker hands over its trade and closes its step. The event
// thread must still not release the later record: what it has not taken comes
// first.
void whatWasHandedOverAfterTheTakeStillComesFirst() {
    const std::string journal = fresh("regen_hand.wal"), store = fresh("regen_hand.reports");
    HoldAccepted sink;
    sink.watched = gatewayOrderId(kTaker, 1);
    setObSink(&sink);
    {
        Hold taken;   // both outlive v, whose stop still takes reports
        std::atomic<bool> takenArmed{false};
        Venue v(journal, store);
        TcpGatewayTestAccess::setTakenWindow(v.gateway, [&] {
            if (takenArmed.exchange(false)) taken.arrive();
        });
        v.start();
        const size_t first = v.engine.workerOf(0);
        CHECK(first != v.engine.workerOf(1), "the two symbols share a worker");
        Session maker(v.gateway.port(), "maker", "m"), taker(v.gateway.port(), "taker", "t");
        CHECK(maker.resume(kMaker, 0).r.type == kAck, "resume");
        CHECK(maker.request(order(kMaker, 1, Side::Sell, 100, 10)).r.type == kAck, "resting");
        sink.armed = true;
        CHECK(taker.c.sendOrderV2(order(kTaker, 1, Side::Buy, 100, 4), taker.nextRequestId++), "send");
        sink.hold.awaitArrival();
        // Answered while the other worker is held: its record is durable, and
        // the event thread has taken its reports.
        CHECK(maker.request(order(kMaker, 2, Side::Buy, 90, 5, 1)).r.type == kAck, "a later record");
        takenArmed = true;
        CHECK(maker.c.sendOrderV2(order(kMaker, 3, Side::Buy, 90, 5, 1), maker.nextRequestId++),
              "send, for a pass");
        taken.awaitArrival();
        sink.hold.release();
        while (v.engine.openRecord(first) != 0) std::this_thread::yield();
        taken.release();
        CHECK(maker.answer().r.type == kAck, "the third order");
        CHECK(taker.answer().r.type == kAck, "the held order");
        CHECK(maker.await([](const Frame& f) { return f.r.orderId == 3; }), "the last report");
        std::vector<OrderId> ids;
        for (const Frame& f : maker.reports) ids.push_back(f.r.orderId);
        CHECK((ids == std::vector<OrderId>{1, 1, 2, 3}),
              "a later record's report was numbered before one still being handed over");
    }
    setObSink(nullptr);
    fs::remove(journal);
    fs::remove(store);
    std::puts("whatWasHandedOverAfterTheTakeStillComesFirst passed");
}

// ── leg ────────────────────────────────────────────────────────────────────

void aRefusedDuplicateKeepsTheCumulative() {
    const std::string journal = fresh("regen_leg.wal"), store = fresh("regen_leg.reports");
    {
        Venue v(journal, store);
        v.start();
        Session maker(v.gateway.port(), "maker", "m"), taker(v.gateway.port(), "taker", "t");
        CHECK(maker.resume(kMaker, 0).r.type == kAck, "resume");
        CHECK(maker.request(order(kMaker, 1, Side::Sell, 100, 10)).r.type == kAck, "resting");
        CHECK(taker.request(order(kTaker, 1, Side::Buy, 100, 4)).r.type == kAck, "take 4");
        CHECK(maker.request(order(kMaker, 1, Side::Sell, 100, 50, 1)).r.type == kAck,
              "the same id on another symbol");
        (void)maker.request(order(kMaker, 1, Side::Sell, 105, 7));   // the same id again
        CHECK(taker.request(order(kTaker, 2, Side::Buy, 100, 3)).r.type == kAck, "take 3");
        CHECK(maker.await([](const Frame& f) {
                  return f.r.type == kTrade && f.r.orderUpdate.filledQty == 7 &&
                         f.r.orderUpdate.remainingQty == 3; }),
              "a refused duplicate reset the resting order's cumulative");
    }
    fs::remove(journal);
    fs::remove(store);
    std::puts("aRefusedDuplicateKeepsTheCumulative passed");
}

}  // namespace

// An argument names one case, to run it alone.
int main(int argc, char** argv) {
    const std::string only = argc > 1 ? argv[1] : "";
    if (only.empty() || only == "crash") aCrashBetweenTheSyncAndTheStore();
    if (only.empty() || only == "everycut") everyCutOfTheStoreComesBack();
    if (only.empty() || only == "strangers") aStoreAndAJournalThatDoNotBelongTogether();
    if (only.empty() || only == "checkpoint") aCheckpointWaitsForTheStore();
    if (only.empty() || only == "short") aCrashAfterACheckpoint(0);
    if (only.empty() || only == "long") aCrashAfterACheckpoint(30);
    if (only.empty() || only == "failedstore") aFailedStoreRefusesTheCheckpoint();
    if (only.empty() || only == "stuckstore") aStoreSyncThatDoesNotReturnRefusesTheLastCheckpoint();
    if (only.empty() || only == "gonestore") aStoreWhoseFileIsGoneRefusesTheCheckpoint();
    if (only.empty() || only == "handover") whatWasHandedOverAfterTheTakeStillComesFirst();
    if (only.empty() || only == "leg") aRefusedDuplicateKeepsTheCumulative();
    std::puts("ReportRegenerationTest passed");
    return 0;
}
