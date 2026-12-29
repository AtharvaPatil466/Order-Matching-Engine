// ItchSnapshotTest — a late joiner can get the book.
//
//   ItchBookMirrorTest: the feed-side mirror, built only from the feed's own
//     messages, holds what a subscriber that saw every message holds, in time
//     priority within each level ('A' joins the back, 'E'/'C'/'X' keep the
//     place, 'U' is a new order at the back, the resync marker and 'S' 'O'
//     clear), and remembers the next sequence after the last message applied.
//   ItchSnapshotServiceTest: a late joiner takes a snapshot over SoupBinTCP
//     while the feed keeps publishing, applies the live stream from the End of
//     Snapshot number, and holds a full-stream subscriber's books; a client
//     that stops reading is dropped while others are served and the publisher
//     never waits; concurrent clients, per-peer connects and login time are
//     bounded; another session is refused.
//   ItchVenueFeedSnapshotTest: the same through ItchVenueFeed (config, port,
//     counter), against the engine's book and a UDP full-stream subscriber; and
//     after a restart, a snapshot is the resumed start of day's book.
//
// The reference subscriber (RefBooks, ItchSnapshotSupport.h) is ItchBookReplay's
// rules kept in arrival order: a flat vector per locate, linear scans, strict
// about drift.

#include "ItchSnapshotSupport.h"

#include "ItchFeedClient.h"
#include "ItchVenueFeed.h"
#include "MatchingEngine.h"
#include "TempPath.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <iostream>
#include <map>
#include <string>
#include <thread>
#include <vector>

using namespace OrderMatcher;


// ── Item 1: the mirror ──────────────────────────────────────────────────────

TEST(ItchBookMirrorTest, KeepsTimePriorityThroughEveryMessageType) {
    ItchBookMirror mirror;
    RefBooks ref;
    uint64_t seq = 0;
    std::string lastState2;
    auto send = [&](const std::string& m) {
        mirror.apply(++seq, bytes(m), m.size());
        ref.apply(m);
    };
    send(sysEvent(0, ITCH_SE_START_OF_MESSAGES));
    send(directory(1));
    send(action(1, ITCH_TRADING_STATE_TRADING));
    send(add(1, 1, Side::Buy, 10, 100));
    send(add(1, 2, Side::Buy, 20, 100));
    send(add(1, 3, Side::Buy, 30, 100));
    send(add(1, 4, Side::Sell, 5, 105));
    send(executed(1, 1, 4));          // 1 keeps its place with 6
    send(cancel(1, 2, 5));            // 2 keeps its place with 15
    send(replace(1, 1, 11, 6, 100));  // 1 becomes 11, at the back
    send(executed(1, 3, 30));         // 3 fully executed ...
    send(del(1, 3));                  // ... and deleted
    send(executedPx(1, 4, 2));        // 4 keeps 3
    send(trade(1));                   // no book state
    send(directory(2));
    send(action(2, ITCH_TRADING_STATE_TRADING));
    send(add(2, 20, Side::Sell, 7, 200));
    send(add(2, 21, Side::Sell, 8, 200));
    send(sysEvent(2, ITCH_SE_RESYNC));  // locate 2 rebuilt from a snapshot ...
    send(del(2, 20));
    send(del(2, 21));
    lastState2 = action(2, ITCH_TRADING_STATE_HALTED);
    send(lastState2);
    send(add(2, 21, Side::Sell, 8, 200));  // ... whose priority is 21 then 20
    send(add(2, 20, Side::Sell, 7, 200));

    const ItchBookMirror::Image img = mirror.capture();
    EXPECT_EQ(img.nextSeq, seq + 1);
    ASSERT_EQ(img.locates.size(), 2u);
    EXPECT_EQ(img.locates[0].locate, 1);
    EXPECT_EQ(img.locates[0].directory, directory(1));
    EXPECT_EQ(img.locates[1].state, lastState2);
    const std::vector<RefOrder> want1 = {{2, 'B', 15, 100}, {4, 'S', 3, 105}, {11, 'B', 6, 100}};
    const std::vector<RefOrder> want2 = {{21, 'S', 8, 200}, {20, 'S', 7, 200}};
    EXPECT_EQ(imageOrders(img, 1), want1);
    EXPECT_EQ(imageOrders(img, 2), want2);
    expectSameBooks(ref, booksOf(img));

    // Start of messages: a new engine life, every locate cleared.
    send(sysEvent(0, ITCH_SE_START_OF_MESSAGES));
    send(directory(1));
    const ItchBookMirror::Image after = mirror.capture();
    ASSERT_EQ(after.locates.size(), 1u);
    EXPECT_TRUE(after.locates[0].orders.empty());
    EXPECT_EQ(after.nextSeq, seq + 1);

    // Where the day stands: the last venue-wide code, until the next 'O'.
    EXPECT_TRUE(after.day.empty());
    send(sysEvent(0, ITCH_SE_START_OF_SYSTEM));
    send(sysEvent(0, ITCH_SE_START_OF_MARKET));
    send(sysEvent(1, ITCH_SE_RESYNC));   // a symbol's, not the venue's
    EXPECT_EQ(mirror.capture().day, sysEvent(0, ITCH_SE_START_OF_MARKET));
    send(sysEvent(0, ITCH_SE_START_OF_MESSAGES));
    EXPECT_TRUE(mirror.capture().day.empty());
}

TEST(ItchBookMirrorTest, MatchesAFullStreamSubscriberOnARandomStream) {
    ItchBookMirror mirror;
    mirror.reset(1000);  // a resumed sequence
    EXPECT_EQ(mirror.capture().nextSeq, 1000u);
    StreamGen gen(20261207, 3);
    uint64_t seq = 999;
    auto emit = [&](const std::string& m) { mirror.apply(++seq, bytes(m), m.size()); };
    gen.startOfDay(emit);
    for (int i = 1; i <= 20000; ++i) {
        gen.step(emit);
        if (i % 2500 == 0) {
            const ItchBookMirror::Image img = mirror.capture();
            ASSERT_EQ(img.nextSeq, seq + 1);
            expectSameBooks(gen.view(), booksOf(img));
        }
    }
}

// What the mirror costs the publishing thread with 10,000 resting orders: per
// message (apply, lock included) and per snapshot (capture: the copy the
// publisher can wait behind). Printed, not asserted; Release numbers go in
// the lane report.
TEST(ItchBookMirrorTest, CostAtTenThousandOrders) {
    using Clock = std::chrono::steady_clock;
    constexpr uint64_t kBook = 10000;
    constexpr int      kMessages = 200000;
    ItchBookMirror mirror;
    uint64_t seq = 0;
    std::vector<std::string> warm;
    warm.push_back(sysEvent(0, ITCH_SE_START_OF_MESSAGES));
    warm.push_back(directory(1));
    warm.push_back(action(1, ITCH_TRADING_STATE_TRADING));
    for (uint64_t r = 1; r <= kBook; ++r) warm.push_back(add(1, r, r % 2 ? Side::Buy : Side::Sell, 100, 100 + r % 20));
    for (const std::string& m : warm) mirror.apply(++seq, bytes(m), m.size());

    // Steady state at 10,000: add the newest, execute part of one, delete the oldest.
    std::vector<std::string> msgs;
    msgs.reserve(kMessages);
    uint64_t oldest = 1;
    uint64_t newest = kBook;
    for (int i = 0; msgs.size() < static_cast<size_t>(kMessages); ++i) {
        ++newest;
        msgs.push_back(add(1, newest, i % 2 ? Side::Buy : Side::Sell, 100, 100 + newest % 20));
        msgs.push_back(executed(1, newest - kBook / 2, 1));
        msgs.push_back(del(1, oldest++));
    }
    const auto t0 = Clock::now();
    for (const std::string& m : msgs) mirror.apply(++seq, bytes(m), m.size());
    const auto t1 = Clock::now();
    const double nsPerMessage =
        std::chrono::duration<double, std::nano>(t1 - t0).count() / static_cast<double>(msgs.size());

    std::vector<double> captureUs;
    size_t orders = 0;
    for (int i = 0; i < 51; ++i) {
        const auto c0 = Clock::now();
        const ItchBookMirror::Image img = mirror.capture();
        captureUs.push_back(std::chrono::duration<double, std::micro>(Clock::now() - c0).count());
        orders = img.locates.at(0).orders.size();
    }
    std::sort(captureUs.begin(), captureUs.end());
    EXPECT_EQ(orders, kBook);
    std::cout << "[ cost     ] apply " << nsPerMessage << " ns/message; capture of " << orders
              << " orders: median " << captureUs[25] << " us, max " << captureUs.back() << " us\n";
    RecordProperty("apply_ns_per_message", std::to_string(nsPerMessage));
    RecordProperty("capture_us_median", std::to_string(captureUs[25]));
}

// ── Item 2: the snapshot service ────────────────────────────────────────────

TEST(ItchSnapshotServiceTest, LateJoinerMatchesAFullStreamSubscriber) {
    ItchBookMirror mirror;
    ItchSnapshotService service(mirror, "VENUE");
    ASSERT_TRUE(service.start(0));

    std::vector<std::string> stream;  // stream[i] is sequence i + 1
    std::atomic<bool> warm{false};
    std::atomic<bool> snapped{false};
    std::thread publisher([&] {
        StreamGen gen(42, 3);
        auto emit = [&](const std::string& m) {
            stream.push_back(m);
            mirror.apply(stream.size(), bytes(m), m.size());
        };
        gen.startOfDay(emit);
        for (int i = 0; i < 5000; ++i) gen.step(emit);  // the book the joiner finds
        warm.store(true);
        for (int i = 0; i < 2000000 && !snapped.load(); ++i) gen.step(emit);  // publishing meanwhile
        for (int i = 0; i < 5000; ++i) gen.step(emit);  // and after
    });
    // No deadline of its own: the warm-up is fixed work (over 10 s under ASan),
    // and an ASSERT here would leave `publisher` joinable. ctest's TIMEOUT bounds it.
    while (!warm.load()) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    const SnapshotReply r = takeSnapshot(service.boundPort());
    snapped.store(true);
    publisher.join();

    ASSERT_EQ(r.first, SOUP_PT_LOGIN_ACCEPTED);
    ASSERT_TRUE(r.ended);
    expectSnapshotShape(r);
    // Taken mid-stream: after the warm-up, before the last 5000.
    EXPECT_GT(r.endOfSnapshot, 5000u);
    EXPECT_LE(r.endOfSnapshot + 5000, stream.size() + 1);
    RefBooks full;
    for (const std::string& m : stream) full.apply(m);
    expectSameBooks(full, lateJoiner(r, stream));
    EXPECT_TRUE(waitUntil([&] { return service.snapshotsServed() == 1; }));
}

// The cut can fall between an execution to zero and its 'D'.
TEST(ItchSnapshotServiceTest, AnOrderExecutedToZeroIsLeftOutAndItsDeleteIsHarmless) {
    ItchBookMirror mirror;
    ItchSnapshotService service(mirror, "VENUE");
    ASSERT_TRUE(service.start(0));
    std::vector<std::string> stream;
    auto emit = [&](const std::string& m) {
        stream.push_back(m);
        mirror.apply(stream.size(), bytes(m), m.size());
    };
    emit(sysEvent(0, ITCH_SE_START_OF_MESSAGES));
    emit(directory(1));
    emit(action(1, ITCH_TRADING_STATE_TRADING));
    emit(add(1, 1, Side::Buy, 10, 100));
    emit(add(1, 2, Side::Buy, 5, 100));
    emit(executed(1, 1, 10));
    const SnapshotReply r = takeSnapshot(service.boundPort());
    emit(del(1, 1));
    emit(add(1, 3, Side::Buy, 7, 100));

    ASSERT_TRUE(r.ended);
    EXPECT_EQ(r.endOfSnapshot, 7u);
    ASSERT_EQ(r.messages.size(), 5u);  // S O, R, H, A 2, G
    EXPECT_EQ(r.messages.back(), "G00000000000000000007");
    RefBooks full;
    for (const std::string& m : stream) full.apply(m);
    const RefBooks late = lateJoiner(r, stream);
    expectSameBooks(full, late);
    EXPECT_EQ(late.displayed(1), (std::vector<RefOrder>{{2, 'B', 5, 100}, {3, 'B', 7, 100}}));
}

TEST(ItchSnapshotServiceTest, AClientThatStopsReadingIsDroppedWhileOthersAreServed) {
    ItchBookMirror mirror;
    uint64_t seq = 0;
    auto emit = [&](const std::string& m) { mirror.apply(++seq, bytes(m), m.size()); };
    emit(sysEvent(0, ITCH_SE_START_OF_MESSAGES));
    emit(directory(1));
    emit(action(1, ITCH_TRADING_STATE_TRADING));
    constexpr uint64_t kOrders = 50000;  // ~2 MB of snapshot: far more than the socket buffers
    for (uint64_t i = 1; i <= kOrders; ++i) emit(add(1, i, Side::Buy, 10, 100 + i % 7));
    ItchSnapshotService service(mirror, "VENUE");
    ItchSnapshotLimits limits;
    limits.sendTimeoutMs = 3000;
    service.setLimits(limits);
    ASSERT_TRUE(service.start(0));

    // Logs in, reads the Login Accepted, then never reads again.
    const int stalled = connectTo(service.boundPort(), 4096);
    ASSERT_GE(stalled, 0);
    const auto loginSent = std::chrono::steady_clock::now();  // the service's send clock starts later
    ASSERT_TRUE(sendLogin(stalled));
    uint8_t accepted[3 + SOUP_SIZE_LOGIN_ACCEPTED_PAYLOAD];
    ASSERT_EQ(::recv(stalled, accepted, sizeof accepted, MSG_WAITALL), static_cast<ssize_t>(sizeof accepted));
    EXPECT_EQ(accepted[2], SOUP_PT_LOGIN_ACCEPTED);

    // Meanwhile another subscriber gets the whole book and the publisher goes on.
    const SnapshotReply r = takeSnapshot(service.boundPort());
    ASSERT_TRUE(r.ended);
    EXPECT_EQ(r.messages.size(), kOrders + 4);
    for (uint64_t i = 1; i <= 1000; ++i) emit(del(1, i));
    EXPECT_EQ(mirror.nextSequence(), seq + 1);
    // Only while the send time cannot have run out: under ASan the other
    // client's 50,000-order snapshot alone takes longer than 3 s.
    const uint64_t droppedSoFar = service.clientsDropped();
    if (std::chrono::steady_clock::now() - loginSent < std::chrono::milliseconds(limits.sendTimeoutMs)) {
        EXPECT_EQ(droppedSoFar, 0u) << "the stalled client is still within its send time";
    }

    EXPECT_TRUE(waitUntil([&] { return service.clientsDropped() == 1; }));
    EXPECT_TRUE(waitUntil([&] { return service.snapshotsServed() == 1; }));
    ::close(stalled);
}

TEST(ItchSnapshotServiceTest, BoundsClientsPeerConnectRateAndLoginTime) {
    ItchBookMirror mirror;
    ItchSnapshotService service(mirror, "VENUE");
    ItchSnapshotLimits limits;
    limits.maxClients     = 2;
    limits.connectsPerSec = 1;
    limits.connectBurst   = 3;
    limits.loginTimeoutMs = 300;
    service.setLimits(limits);
    ASSERT_TRUE(service.start(0));
    const uint16_t port = service.boundPort();

    const int a = connectTo(port);  // neither logs in
    const int b = connectTo(port);
    ASSERT_TRUE(waitUntil([&] { return service.activeConnections() == 2; }));
    const int c = connectTo(port);  // over maxClients: closed at once
    ASSERT_TRUE(waitUntil([&] { return service.connectionsRejected() == 1; }));
    const int d = connectTo(port);  // the peer's fourth connect in its burst of 3: closed at once
    ASSERT_TRUE(waitUntil([&] { return service.connectionsThrottled() == 1; }));
    char byte;
    EXPECT_EQ(::recv(c, &byte, 1, 0), 0);
    EXPECT_EQ(::recv(d, &byte, 1, 0), 0);

    // No Login Request within loginTimeoutMs: dropped, the slots come back.
    EXPECT_TRUE(waitUntil([&] { return service.clientsDropped() == 2; }));
    EXPECT_TRUE(waitUntil([&] { return service.activeConnections() == 0; }));
    EXPECT_EQ(::recv(a, &byte, 1, 0), 0);
    for (const int fd : {a, b, c, d}) ::close(fd);
}

TEST(ItchSnapshotServiceTest, RefusesAnotherSession) {
    ItchBookMirror mirror;
    ItchSnapshotService service(mirror, "VENUE");
    ASSERT_TRUE(service.start(0));
    const SnapshotReply r = takeSnapshot(service.boundPort(), "OTHER");
    EXPECT_EQ(r.first, SOUP_PT_LOGIN_REJECTED);
    EXPECT_TRUE(r.messages.empty());
    EXPECT_EQ(service.snapshotsServed(), 0u);
}

// ── Item 3: through ItchVenueFeed ───────────────────────────────────────────

namespace {

using OrderMatcher::testing::ItchFeedClient;

// Where a feed whose datagrams nobody reads sends them: this lane's range.
constexpr uint16_t kNoListenerPort = 32600;

ItchVenueFeedConfig snapshotFeed(uint16_t destPort) {
    ItchVenueFeedConfig cfg;
    cfg.session  = "VENUE";
    cfg.destIp   = "127.0.0.1";
    cfg.destPort = destPort;
    cfg.snapshot = true;
    return cfg;
}

// Every message the feed's journal holds from `from` on.
std::vector<std::string> journalFrom(ItchVenueFeed& feed, uint64_t from) {
    std::vector<std::string> out;
    feed.journal().replayRange(from, 0, [&](uint64_t, const uint8_t* d, size_t n) {
        out.emplace_back(reinterpret_cast<const char*>(d), n);
    });
    return out;
}

std::map<Price, Quantity> depthOf(const RefBooks& b, SymbolId sym, Side side) {
    std::map<Price, Quantity> out;
    for (const RefOrder& o : b.displayed(static_cast<uint16_t>(sym + 1)))
        if (o.side == (side == Side::Buy ? 'B' : 'S')) out[o.price] += o.shares;
    return out;
}

std::map<Price, Quantity> engineDepth(MatchingEngine& engine, SymbolId sym, Side side) {
    const MarketDataSnapshot snap = engine.getSnapshot(sym, MarketDataSnapshot::MAX_DEPTH);
    std::map<Price, Quantity> out;
    const PriceLevel* levels = side == Side::Buy ? snap.bids : snap.asks;
    const size_t count = side == Side::Buy ? snap.bidCount : snap.askCount;
    for (size_t i = 0; i < count; ++i) out[levels[i].price] = levels[i].totalQuantity;
    return out;
}

// Rests, a partial and a full fill, a cancel, an iceberg slice consumed and
// refreshed (ItchFeedClientTest's mix), with ids from base + 1.
void trade(MatchingEngine& engine, SymbolId sym, OrderId base) {
    engine.submitOrder(sym, base + 1, 1, Side::Buy, 1000, 50, OrderType::Limit);
    engine.submitOrder(sym, base + 2, 1, Side::Buy, 999, 30, OrderType::Limit);
    engine.submitOrder(sym, base + 3, 1, Side::Sell, 1005, 40, OrderType::Limit);
    engine.submitOrder(sym, base + 4, 2, Side::Sell, 1000, 20, OrderType::Limit);
    engine.submitOrder(sym, base + 5, 1, Side::Sell, 1004, 100, OrderType::Iceberg, 0, 10);
    engine.submitOrder(sym, base + 6, 2, Side::Buy, 1004, 15, OrderType::Limit);
    engine.cancelOrder(sym, base + 2);
    engine.submitOrder(sym, base + 7, 2, Side::Buy, 998, 25, OrderType::Limit);
    engine.submitOrder(sym, base + 8, 2, Side::Sell, 1000, 30, OrderType::Limit);
}

}  // namespace

TEST(ItchVenueFeedSnapshotTest, ALateJoinerHoldsWhatTheEngineAndAFullStreamSubscriberHold) {
    ItchFeedClient client("VENUE");
    ASSERT_TRUE(client.start());
    MatchingEngine engine;
    engine.addSymbol(0);
    engine.addSymbol(2);
    engine.start();
    ItchVenueFeed feed(snapshotFeed(client.port()));
    feed.addBook(*engine.getOrderBook(0));
    feed.addBook(*engine.getOrderBook(2));
    std::string err;
    ASSERT_TRUE(feed.start(err)) << err;
    ASSERT_NE(feed.snapshotPort(), 0);
    engine.getOrderBook(0)->setEventListener(&feed.listener(0));
    engine.getOrderBook(2)->setEventListener(&feed.listener(2));
    BookSnapshotEvent s0;
    s0.symbolId = 0;
    BookSnapshotEvent s2;
    s2.symbolId = 2;
    s2.state    = TradingState::PreOpen;
    ASSERT_TRUE(feed.publishStartOfDay({s0, s2}, err)) << err;

    trade(engine, 0, 100);
    trade(engine, 2, 200);
    const SnapshotReply r = takeSnapshot(feed.snapshotPort());
    trade(engine, 0, 300);  // the live feed goes on after the cut
    trade(engine, 2, 400);

    ASSERT_TRUE(r.ended);
    expectSnapshotShape(r);
    EXPECT_GT(r.endOfSnapshot, 1u);
    EXPECT_LT(r.endOfSnapshot, feed.nextSequence());
    const std::vector<std::string> all = journalFrom(feed, 1);
    ASSERT_EQ(all.size() + 1, feed.nextSequence());
    RefBooks full;
    for (const std::string& m : all) full.apply(m);
    const RefBooks late = lateJoiner(r, all);
    expectSameBooks(full, late);
    feed.tick();  // send the open datagram, as the binary's event loop does every pass
    ASSERT_TRUE(ItchFeedClient::waitUntil([&] { return client.nextExpected() == feed.nextSequence(); }, kWaitMs));
    EXPECT_EQ(client.error(), "");
    for (const SymbolId sym : {SymbolId{0}, SymbolId{2}}) {
        for (const Side side : {Side::Buy, Side::Sell}) {
            EXPECT_EQ(depthOf(late, sym, side), engineDepth(engine, sym, side)) << "symbol " << sym;
            EXPECT_EQ(depthOf(late, sym, side), client.depth(sym, side)) << "symbol " << sym;
        }
    }
    EXPECT_TRUE(waitUntil([&] { return feed.snapshotsServed() == 1; }));

    engine.getOrderBook(0)->setEventListener(nullptr);
    engine.getOrderBook(2)->setEventListener(nullptr);
    feed.stop();
    EXPECT_EQ(feed.snapshotPort(), 0) << "stopped";
    client.stop();
}

TEST(ItchVenueFeedSnapshotTest, OffUnlessConfigured) {
    ItchVenueFeedConfig cfg = snapshotFeed(kNoListenerPort);
    cfg.snapshot = false;
    ItchVenueFeed feed(cfg);
    std::string err;
    ASSERT_TRUE(feed.start(err)) << err;
    EXPECT_EQ(feed.snapshotPort(), 0);
    EXPECT_EQ(feed.snapshotsServed(), 0u);
    feed.stop();
}

TEST(ItchVenueFeedSnapshotTest, AnUnusableSnapshotBindRefusesStart) {
    ItchVenueFeedConfig cfg = snapshotFeed(kNoListenerPort);
    cfg.snapshotBind = "not-an-address";
    ItchVenueFeed feed(cfg);
    std::string err;
    EXPECT_FALSE(feed.start(err));
    EXPECT_NE(err.find("snapshot"), std::string::npos) << err;
}

// After a restart the mirror is rebuilt from the resumed start of day (its
// resync marker per symbol), and a snapshot taken then is that book.
TEST(ItchVenueFeedSnapshotTest, AfterARestartTheSnapshotIsTheResumedStartOfDay) {
    ItchVenueFeedConfig cfg = snapshotFeed(kNoListenerPort);
    cfg.seqFile = uniqueTempPath("itch_snapshot_seq");
    std::remove(cfg.seqFile.c_str());
    BookSnapshotEvent s1;
    s1.symbolId = 1;
    s1.orders   = {{50, Side::Buy, 990, 10}};
    std::string err;
    uint64_t resumeAt = 0;
    {
        MatchingEngine engine;
        engine.addSymbol(1);
        engine.start();
        ItchVenueFeed feed(cfg);
        feed.addBook(*engine.getOrderBook(1));
        ASSERT_TRUE(feed.start(err)) << err;
        engine.getOrderBook(1)->setEventListener(&feed.listener(1));
        ASSERT_TRUE(feed.publishStartOfDay({s1}, err)) << err;
        trade(engine, 1, 100);
        EXPECT_TRUE(takeSnapshot(feed.snapshotPort()).ended);
        engine.getOrderBook(1)->setEventListener(nullptr);
        feed.stop();
        resumeAt = feed.nextSequence();
    }

    MatchingEngine engine;
    engine.addSymbol(1);
    engine.start();
    ItchVenueFeed feed(cfg);
    feed.addBook(*engine.getOrderBook(1));
    ASSERT_TRUE(feed.start(err)) << err;
    ASSERT_EQ(feed.nextSequence(), resumeAt);
    s1.state  = TradingState::Halted;
    s1.orders = {{50, Side::Buy, 990, 10}, {51, Side::Sell, 1010, 3}, {52, Side::Buy, 990, 4}};
    ASSERT_TRUE(feed.publishStartOfDay({s1}, err)) << err;  // S O, R, S resync, H, A x3

    const SnapshotReply r = takeSnapshot(feed.snapshotPort());
    ASSERT_TRUE(r.ended);
    expectSnapshotShape(r);
    EXPECT_EQ(r.endOfSnapshot, resumeAt + 7);
    EXPECT_EQ(r.endOfSnapshot, feed.nextSequence());
    EXPECT_EQ(r.messages.size(), 7u);  // S O, R, H, A x3, G
    const RefBooks fromSnapshot = lateJoiner(r, {});
    EXPECT_EQ(fromSnapshot.displayed(2),
              (std::vector<RefOrder>{{50, 'B', 10, 990}, {51, 'S', 3, 1010}, {52, 'B', 4, 990}}));
    EXPECT_EQ(fromSnapshot.state.at(2), ITCH_TRADING_STATE_HALTED);

    // And the live feed from there.
    engine.getOrderBook(1)->setEventListener(&feed.listener(1));
    trade(engine, 1, 200);
    engine.getOrderBook(1)->setEventListener(nullptr);
    const std::vector<std::string> since = journalFrom(feed, resumeAt);
    ASSERT_EQ(resumeAt + since.size(), feed.nextSequence());
    RefBooks full;
    for (const std::string& m : since) full.apply(m);
    expectSameBooks(full, lateJoiner(r, since, resumeAt));
    feed.stop();
    std::remove(cfg.seqFile.c_str());
}
