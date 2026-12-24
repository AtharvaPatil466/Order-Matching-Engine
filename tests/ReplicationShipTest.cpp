// ReplicationShipTest — the standby's journal is the primary's, record for
// record (docs/HighAvailability.md, phase 1), under a random flow, across
// checkpoints, and wherever the connection breaks; nothing is shipped before
// it is durable (JournalSink checks every append); and a standby that stops
// reading, or is behind a checkpoint, costs the primary nothing it must not.

#include "MatchingEngine.h"
#include "ReplicationTestNode.h"

#include <random>

using namespace repltest;

namespace {

void assertSameLog(const std::vector<JournalEntry>& primary, const std::vector<JournalEntry>& standby) {
    if (primary.size() != standby.size())
        std::printf("primary has %zu records, standby %zu\n", primary.size(), standby.size());
    assert(primary.size() == standby.size());
    for (size_t i = 0; i < primary.size(); ++i) {
        assert(primary[i].logIndex == i + 1);
        assert(sameRecord(primary[i], standby[i]) && "the standby's record differs");
    }
}

// Appends of every size of commit, checkpoints in between, both ends restarted.
// With `faults` (the fault-injection build), either journal's commits are cut
// short and their syncs skipped at random: written is then often not durable.
void randomFlow(uint32_t seed, bool faults = false) {
    auto& fi = FaultInjector::instance();
    fi.reset();
    fi.seed(seed);
    const auto arm = [&](bool on) {
        fi.arm("journal.commit.short_write", on && faults ? 0.1 : 0.0);
        fi.arm("journal.commit.fsync_fail", on && faults ? 0.3 : 0.0);
    };
    const std::string pPath = freshPath("flow_p"), sPath = freshPath("flow_s");
    std::mt19937 rng(seed);
    std::vector<JournalEntry> history;   // every record, those a checkpoint dropped too
    uint64_t id = 0;
    for (int life = 0; life < 3; ++life) {
        Journal primary(pPath);
        ReplicationShipper shipper(primary, node("a"));
        std::string err;
        assert(shipper.start(err));
        JournalSink sink(sPath, 1, &primary);
        ReplicationReceiver receiver(sink, node("b"), to(shipper.boundPort()));
        assert(receiver.start(err));
        until([&] { return shipper.status().connected; });
        const auto remember = [&] {
            // All of it on disk, for a checkpoint to drop: the sync of one more
            // record covers what a fault left written and not synced.
            arm(false);
            addOrder(primary, ++id);
            primary.flush();
            for (const auto& e : primary.readAll(true, true)) {
                if (e.logIndex > history.size()) history.push_back(e);
            }
        };
        arm(true);
        for (int step = 0; step < 400; ++step) {
            const int n = static_cast<int>(rng() % 20);
            for (int i = 0; i < n; ++i) {
                ++id;
                if (rng() % 3 == 0) primary.logCancelOrder(id / 2, 1);
                else addOrder(primary, id, 1 + rng() % 1000);
            }
            if (rng() % 4 == 0) primary.commitPending();
            if (rng() % 60 == 0) {
                remember();
                until([&] { return primary.rewriteAtomically(image); });   // waits for the standby
                arm(true);
            }
        }
        remember();
        until([&] { return shipper.status().ackedIndex == primary.lastIndex(); });
        const ReplicationStatus p = shipper.status(), s = receiver.status();
        assert(p.lagRecords == 0 && p.lagBytes == 0 && p.peer == "b" && p.secondsSinceAck >= 0);
        assert(s.connected && s.peer == "a" && s.term == 1);
        assert(primary.rewriteAtomically(image));   // as a clean stop does
        receiver.stop();
        shipper.stop();
        assert(!shipper.status().connected && !receiver.status().connected);
    }
    assertSameLog(history, logOf(sPath));
    removeJournal(pPath);
    removeJournal(sPath);
}

// Every order is taken: a full queue is waited for, however slow the build.
void submit(MatchingEngine& engine, SymbolId symbol, uint64_t id, ParticipantId who, Side side,
            Price price, Quantity qty) {
    while (!engine.submitOrder(symbol, id, who, side, price, qty, OrderType::Limit).isAccepted())
        std::this_thread::yield();
}

// The engine itself: workers journaling, its own checkpoints, their tail.
void engineFlowWithCheckpoints() {
    const std::string pPath = freshPath("engine_p"), sPath = freshPath("engine_s");
    {
        MatchingEngine engine;
        for (SymbolId s : {0, 1, 2}) engine.addSymbol(s);
        assert(engine.enableJournal(pPath));
        engine.startAsync(2);
        ReplicationShipperOptions options;
        options.syncJournal = [&] { engine.syncDurableIndex(); };
        ReplicationShipper shipper(*engine.getJournal(), node("a"), options);
        std::string err;
        assert(shipper.start(err));
        JournalSink sink(sPath, 1, engine.getJournal());
        ReplicationReceiver receiver(sink, node("b"), to(shipper.boundPort()));
        assert(receiver.start(err));
        until([&] { return shipper.status().connected; });
        std::atomic<uint64_t> submitted{0};
        std::thread flow([&] {
            std::mt19937 rng(7);
            for (uint64_t i = 1; i <= 20000; ++i) {
                submit(engine, static_cast<SymbolId>(i % 3), i, static_cast<ParticipantId>(1 + i % 5),
                       i % 2 ? Side::Buy : Side::Sell, 10000 + static_cast<Price>(rng() % 20),
                       1 + rng() % 50);
                submitted = i;
            }
        });
        // At set points of the flow: one after another without a pause, they stop
        // the flow they wait for, for minutes on a slow build.
        int checkpoints = 0;
        for (const uint64_t at : {4000u, 9000u, 14000u}) {
            until([&] { return submitted >= at; });
            engine.checkpoint();
            ++checkpoints;
        }
        flow.join();
        engine.waitForDrain();
        engine.syncDurableIndex();
        const uint64_t last = engine.getJournal()->durableIndex();
        until([&] { return shipper.status().ackedIndex == last; });
        std::printf("engine: %llu records, %d checkpoints\n", (unsigned long long)last, checkpoints);
        assert(shipper.status().lastRefusal.empty() && last >= 20000);
        receiver.stop();
        shipper.stop();
        engine.stopAsync();
    }
    // What the primary still has is what the standby has at those indexes.
    const auto standby = logOf(sPath), primary = logOf(pPath);
    for (size_t i = 0; i < standby.size(); ++i) assert(standby[i].logIndex == i + 1);
    for (const auto& e : primary) {
        if (e.logIndex <= standby.size()) assert(sameRecord(e, standby[e.logIndex - 1]));
    }
    removeJournal(pPath);
    removeJournal(sPath);
}

// The first connection breaks after every possible number of bytes, in each
// direction: at every frame boundary and everywhere inside every frame.
void cutEverywhere(bool down) {
    const std::string pPath = freshPath("cut_p"), sPath = freshPath("cut_s");
    Journal primary(pPath, Journal::SyncPolicy::Immediate);
    for (uint64_t i = 1; i <= 3; ++i) addOrder(primary, i);
    ReplicationShipper shipper(primary, node("a"));
    std::string err;
    assert(shipper.start(err));
    size_t cuts = 0;
    for (size_t at = 1;; ++at) {
        removeJournal(sPath);
        bool wasCut = false;
        {
            JournalSink sink(sPath, 1, &primary);
            CuttingProxy proxy(shipper.boundPort(), down ? at : CuttingProxy::kNoLimit,
                               down ? CuttingProxy::kNoLimit : at);
            ReplicationReceiver receiver(sink, node("b"), to(proxy.port()));
            assert(receiver.start(err));
            // Past the records and their ack, or cut and then past them.
            until([&] {
                return sink.lastIndex() == 3 && shipper.status().ackedIndex == 3 &&
                       (proxy.cut() || (down ? proxy.downBytes() : proxy.upBytes()) < at);
            });
            receiver.stop();
            wasCut = proxy.cut();
        }
        assertSameLog(logOf(pPath), logOf(sPath));
        if (!wasCut) break;   // `at` is more than the whole exchange
        ++cuts;
    }
    std::printf("cut %s after each of 1..%zu bytes\n", down ? "to the standby" : "to the primary", cuts);
    assert(cuts > (down ? 450u : 100u));
    shipper.stop();
    removeJournal(pPath);
    removeJournal(sPath);
}

// A standby that completes the handshake and never reads again. The engine
// takes the whole load; the shipper holds one frame and the socket buffers.
void stalledStandbySlowsNothing() {
    const std::string path = freshPath("stalled");
    MatchingEngine engine;
    engine.addSymbol(1);
    assert(engine.enableJournal(path));
    engine.startAsync(1);
    ReplicationShipperOptions options;
    options.peerTimeout = std::chrono::minutes(10);   // it stays connected throughout
    options.syncJournal = [&] { engine.syncDurableIndex(); };
    ReplicationShipper shipper(*engine.getJournal(), node("a"), options);
    std::string err;
    assert(shipper.start(err));
    RawPeer peer(dial(shipper.boundPort()));
    peer.send(repl::encode(repl::FrameType::Hello, hello(node("b"))));
    assert(peer.receive()->type == repl::FrameType::Welcome);

    constexpr uint64_t kOrders = 60000;   // 9 MB of records: more than any socket buffer here
    for (uint64_t i = 1; i <= kOrders; ++i)
        submit(engine, 1, i, 1 + i % 2, i % 2 ? Side::Buy : Side::Sell, 10000, 10);   // they trade away
    engine.waitForDrain();
    engine.syncDurableIndex();
    const ReplicationStatus s = shipper.status();
    std::printf("stalled: %llu durable, %llu shipped\n",
                (unsigned long long)engine.getJournal()->durableIndex(), (unsigned long long)s.shippedIndex);
    assert(engine.getJournal()->durableIndex() >= kOrders && "the load did not finish");
    assert(s.connected && s.ackedIndex == 0 && s.lagRecords >= kOrders);
    assert(s.shippedIndex < kOrders && "the peer was not stalled: nothing was tested");
    shipper.stop();   // while it is stalled: the shipper is not stuck in a send
    engine.stopAsync();
    removeJournal(path);
}

// A checkpoint waits for a connected standby, is skipped if it does not catch
// up, and goes ahead once the journal has reached the cap; the standby is then
// told it needs a copy.
void checkpointWaitsUpToTheCap() {
    const std::string pPath = freshPath("hold_p"), sPath = freshPath("hold_s");
    Journal primary(pPath, Journal::SyncPolicy::Immediate);
    ReplicationShipperOptions options;
    options.checkpointWait = std::chrono::milliseconds(50);
    options.checkpointHoldBytes = 40 * sizeof(JournalEntry);
    ReplicationShipper shipper(primary, node("a"), options);
    std::string err;
    assert(shipper.start(err));
    JournalSink sink(sPath, 1, &primary);
    ReplicationReceiver receiver(sink, node("b"), to(shipper.boundPort()));
    assert(receiver.start(err));
    addOrder(primary, 1);
    until([&] { return shipper.status().ackedIndex == 1; });

    // One record, held in the standby's hands: sent, not yet durable there. An
    // acknowledgement of it would let the checkpoint through.
    sink.hold();
    addOrder(primary, 2);
    sink.awaitHeld();
    assert(!primary.rewriteAtomically(image) && "acknowledged before it was durable there");
    assert(shipper.status().shippedIndex == 2 && shipper.status().ackedIndex == 1);
    for (uint64_t i = 3; i <= 10; ++i) addOrder(primary, i);
    assert(!primary.rewriteAtomically(image) && "a checkpoint dropped what the standby lacks");
    assert(primary.readAll(true, true).size() == 10);
    sink.release();
    // It catches up, and the checkpoint goes ahead: tried again meanwhile, as the
    // engine does, for a disk that takes longer than checkpointWait.
    until([&] { return primary.rewriteAtomically(image); });
    assert(shipper.status().ackedIndex == 10);

    sink.hold();
    for (uint64_t i = 11; i <= 60; ++i) addOrder(primary, i);
    sink.awaitHeld();
    assert(primary.rewriteAtomically(image) && "the primary's disk comes first");
    for (uint64_t i = 61; i <= 63; ++i) addOrder(primary, i);
    // The records already on their way arrive; what is missing cannot.
    sink.release();
    until([&] {
        return sink.lastIndex() == 63 ||
               receiver.status().lastRefusal.find("a copy of the primary's journal is needed") !=
                   std::string::npos;
    });
    receiver.stop();
    shipper.stop();
    const auto standby = logOf(sPath);
    for (size_t i = 0; i < standby.size(); ++i) assert(standby[i].logIndex == i + 1);
    removeJournal(pPath);
    removeJournal(sPath);
}

// A standby whose connection dropped a moment ago is waited for as if it were
// connected: it is back in milliseconds, and a checkpoint that passed it in
// between would leave it to be rebuilt by hand. One away for longer is not.
void aStandbyJustLostIsWaitedFor() {
    const std::string pPath = freshPath("blip_p"), sPath = freshPath("blip_s");
    Journal primary(pPath, Journal::SyncPolicy::Immediate);
    ReplicationShipperOptions options;
    options.checkpointWait = std::chrono::seconds(30);   // for a slow build; it ends when the standby is back
    ReplicationShipper shipper(primary, node("a"), options);
    std::string err;
    assert(shipper.start(err));
    JournalSink sink(sPath, 1, &primary);
    ReplicationReceiver receiver(sink, node("b"), to(shipper.boundPort()));
    assert(receiver.start(err));
    addOrder(primary, 1);
    until([&] { return shipper.status().ackedIndex == 1; });
    receiver.stop();
    until([&] { return !shipper.status().connected; });
    addOrder(primary, 2);
    std::thread back([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        assert(receiver.start(err));
    });
    assert(primary.rewriteAtomically(image));
    back.join();
    assert(shipper.status().ackedIndex == 2 && "the checkpoint passed a standby on its way back");
    assert(receiver.status().lastRefusal.empty());
    receiver.stop();
    shipper.stop();

    options.checkpointWait = std::chrono::milliseconds(100);
    ReplicationShipper brief(primary, node("a"), options);
    assert(brief.start(err));
    ReplicationReceiver gone(sink, node("b"), to(brief.boundPort()));
    assert(gone.start(err));
    until([&] { return brief.status().connected; });
    gone.stop();
    until([&] { return !brief.status().connected; });
    addOrder(primary, 3);
    assert(primary.rewriteAtomically(image) && "a standby that is away held the checkpoint up");
    brief.stop();
    removeJournal(pPath);
    removeJournal(sPath);
}

void behindTheCheckpointNeedsACopy() {
    const std::string pPath = freshPath("behind_p"), sPath = freshPath("behind_s");
    Journal primary(pPath, Journal::SyncPolicy::Immediate);
    for (uint64_t i = 1; i <= 5; ++i) addOrder(primary, i);
    assert(primary.rewriteAtomically(image));
    addOrder(primary, 6);
    ReplicationShipper shipper(primary, node("a"));
    std::string err;
    assert(shipper.start(err));
    JournalSink sink(sPath);
    ReplicationReceiver receiver(sink, node("b"), to(shipper.boundPort()));
    assert(receiver.start(err));
    until([&] { return !receiver.status().lastRefusal.empty(); });
    for (const auto& text : {receiver.status().lastRefusal, shipper.status().lastRefusal}) {
        assert(text.find("a copy of the primary's journal is needed") != std::string::npos);
        assert(text.find("continues from 5") != std::string::npos &&
               text.find("standby's last is 0") != std::string::npos);
    }
    assert(sink.appends() == 0 && !receiver.status().connected);
    receiver.stop();
    shipper.stop();
    removeJournal(pPath);
    removeJournal(sPath);
}

// A primary that dies with records on the wire: the standby keeps all of them.
void keepsWhatADeadPrimarySent() {
    const std::string pPath = freshPath("dead_p"), sPath = freshPath("dead_s");
    constexpr uint64_t kRecords = 20 * repl::kMaxBatchRecords;   // more than one append's worth
    {
        Journal j(pPath);
        for (uint64_t i = 1; i <= kRecords; ++i) addOrder(j, i);
    }
    const auto records = logOf(pPath);
    uint16_t port = 0;
    const int listener = listenOn(port);
    JournalSink sink(sPath);
    ReplicationReceiver receiver(sink, node("b"), to(port));
    std::string err;
    assert(receiver.start(err));
    {
        RawPeer primary(::accept(listener, nullptr, nullptr));
        assert(primary.receive()->type == repl::FrameType::Hello);
        sink.hold();   // its answers would otherwise be read here, or not, by timing
        primary.send(repl::encode(repl::FrameType::Welcome, hello(node("a"))));
        LogPosition at{};
        std::thread standbyGoesOn([&] { sink.awaitHeld(); sink.release(); });
        for (size_t i = 0; i < records.size(); i += repl::kMaxBatchRecords) {
            repl::Batch b{1, at, kRecords, {}};
            b.records.assign(records.begin() + static_cast<std::ptrdiff_t>(i),
                             records.begin() + static_cast<std::ptrdiff_t>(i + repl::kMaxBatchRecords));
            at = {b.records.back().logIndex, 1};
            primary.send(repl::encode(b));
        }
        standbyGoesOn.join();
        primary.finish();   // no more, with most of it still unread over there
        ::close(listener);
        until([&] { return !receiver.status().connected; });
    }
    receiver.stop();
    if (sink.lastIndex() != kRecords)
        std::printf("kept %llu of %llu\n", (unsigned long long)sink.lastIndex(), (unsigned long long)kRecords);
    assert(sink.lastIndex() == kRecords);
    assertSameLog(records, logOf(sPath));
    removeJournal(pPath);
    removeJournal(sPath);
}

// The primary is killed while the standby is writing: its answer cannot be
// sent, and the record that arrived meanwhile is still read and kept.
void keepsWhatArrivedBeforeAReset() {
    const std::string pPath = freshPath("reset_p"), sPath = freshPath("reset_s");
    {
        Journal j(pPath, Journal::SyncPolicy::Immediate);
        for (uint64_t i = 1; i <= 3; ++i) addOrder(j, i);
    }
    const auto records = logOf(pPath);
    uint16_t port = 0;
    const int listener = listenOn(port);
    JournalSink sink(sPath);
    ReplicationReceiver receiver(sink, node("b"), to(port));
    std::string err;
    assert(receiver.start(err));
    {
        RawPeer primary(::accept(listener, nullptr, nullptr));
        ::close(listener);
        assert(primary.receive()->type == repl::FrameType::Hello);
        primary.send(repl::encode(repl::FrameType::Welcome, hello(node("a"))));
        sink.hold();
        primary.send(repl::encode(repl::Batch{1, {0, 0}, 3, {records[0]}}));
        sink.awaitHeld();
        primary.send(repl::encode(repl::Batch{1, {1, 1}, 3, {records[1]}}));
        primary.send(repl::encode(repl::Batch{1, {2, 1}, 3, {records[2]}}));
        primary.resetOnClose();
    }
    sink.release();
    until([&] { return !receiver.status().connected; });
    receiver.stop();
    assert(sink.lastIndex() == 3 && "records that had arrived were dropped");
    removeJournal(pPath);
    removeJournal(sPath);
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IOLBF, 0);   // a test that hangs says after what
    keepsWhatArrivedBeforeAReset();
    for (uint32_t seed : {1u, 2u, 3u}) randomFlow(seed);
#ifdef OB_ENABLE_FAULT_INJECTION
    for (uint32_t seed : {4u, 5u, 6u}) randomFlow(seed, /*faults=*/true);
    assert(FaultInjector::instance().activations("journal.commit.fsync_fail") > 0);
#endif
    std::puts("random flow ok");
    engineFlowWithCheckpoints();
    std::puts("engine flow ok");
    cutEverywhere(/*down=*/true);
    cutEverywhere(/*down=*/false);
    stalledStandbySlowsNothing();
    std::puts("stalled ok");
    checkpointWaitsUpToTheCap();
    aStandbyJustLostIsWaitedFor();
    behindTheCheckpointNeedsACopy();
    keepsWhatADeadPrimarySent();
    std::puts("ReplicationShipTest passed");
    return 0;
}
