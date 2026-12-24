// OrderEngineItchFeedTest — the ITCH feed of the shipped binary, end to end.
//
// OrderEngine is booted the way OrderEngineGatewayTest boots it (credentials,
// a journal, price bands from a config file) with --itch-dest pointing at an
// ItchFeedClient on loopback UDP and a retransmission port the client recovers
// gaps from. Everything is observed from outside the process: the order port
// in, the feed and the admin /book view out.
//
//   * Orders, partial fills, cancels and an iceberg on two symbols: once the
//     order port has answered everything, the client's rebuilt book equals
//     /book for every symbol.
//   * A clean restart on the same journal and sequence file: the feed's
//     sequence continues from where it stopped (a reset to 1 would make every
//     subscriber drop the new messages as duplicates), and the start-of-day
//     snapshot rebuilds the replayed book.
//   * The client loses datagrams on purpose and still converges, through the
//     SoupBinTCP retransmission service.
//   * With --itch-dest-b, the same feed leaves on two lines: a client that
//     loses half of each, and has nowhere to re-request from, still holds the
//     right books.
//   * With --session-schedule, each scheduled transition reaches the client as
//     an 'H' Trading Action.
//
// Ports 32300-32399: order entry 32300+slot, admin 32330+slot, retransmission
// 32360+slot; every case boots on its own slots so ctest -j can run them side
// by side.
//
// Usage: run by ctest; ORDER_ENGINE_BIN is the binary under test.

#include "OrderEngineItchSupport.h"

#include <ctime>

namespace {

constexpr Layout kLayout{32300, 30, 5};   // order entry 32300+slot, admin +30, retransmission +60

void boot(Engine& e, const Files& files, const ItchFeedClient& client, int firstSlot,
          const std::vector<std::string>& extra = {}) {
    boot(e, files, client.port(), kLayout, firstSlot, kRetransmit, extra);
}

}  // namespace

TEST(OrderEngineItchFeed, TheRebuiltBookEqualsTheAdminViewForEverySymbol) {
    Files files("book");
    ItchFeedClient client(kSession);
    ASSERT_TRUE(client.start());
    Engine e;
    boot(e, files, client, 0);
    ASSERT_GT(e.pid, 0);
    client.setRetransmitPort(e.ports.retransmit);

    Trader t(e.ports.gateway);
    ASSERT_TRUE(t.ok()) << "could not log in";
    for (SymbolId s = 0; s < kSymbols; ++s) tradeEverything(t, s);

    EXPECT_EQ(converge(client, e.ports.admin), "");
    EXPECT_FALSE(client.depth(0, Side::Sell).empty()) << "the feed carried no book";
    EXPECT_EQ(client.error(), "");

    // /metrics carries the feed's counters and what the order port lost on
    // the way to it. A first boot numbers from 1. (How many messages share a
    // datagram is ItchVenueFeedBatchTest's to pin.)
    const uint16_t admin = e.ports.admin;
    EXPECT_TRUE(ItchFeedClient::waitUntil([&] {
        return metric(admin, "itchMessagesSent") ==
               static_cast<long long>(client.nextExpected() - 1);
    }, kWaitMs)) << gwtest::httpGet(admin, "/metrics");
    EXPECT_GT(metric(admin, "itchDatagramsSent"), 0);
    EXPECT_EQ(metric(admin, "itchHalted"), 0);
    EXPECT_EQ(metric(admin, "itchResyncs"), 0);
    EXPECT_GE(metric(admin, "itchSeqPersists"), 1);
    EXPECT_EQ(metric(admin, "gatewayReportsDropped"), 0);
    EXPECT_EQ(metric(admin, "gatewaySnapshotsQueued"), 0);
    EXPECT_EQ(metric(admin, "gatewayBooksAwaitingResync"), 0);
    // And on /prometheus, under the same names, for a scraper.
    EXPECT_EQ(prometheusMetric(admin, "itchMessagesSent"), metric(admin, "itchMessagesSent"))
        << gwtest::httpGet(admin, "/prometheus");
    EXPECT_EQ(prometheusMetric(admin, "itchHalted"), 0);
    EXPECT_EQ(prometheusMetric(admin, "gatewayReportsDropped"), 0);
    EXPECT_TRUE(e.stop()) << "OrderEngine did not exit cleanly on SIGTERM";
}

TEST(OrderEngineItchFeed, ARestartContinuesTheSequenceAndRebuildsTheBook) {
    Files files("restart");
    ItchFeedClient client(kSession);
    ASSERT_TRUE(client.start());
    uint64_t lastBefore = 0;
    {
        Engine e;
        boot(e, files, client, 5);
        ASSERT_GT(e.pid, 0);
        client.setRetransmitPort(e.ports.retransmit);
        Trader t(e.ports.gateway);
        ASSERT_TRUE(t.ok());
        for (SymbolId s = 0; s < kSymbols; ++s) tradeEverything(t, s);
        ASSERT_EQ(converge(client, e.ports.admin), "");
        ASSERT_TRUE(e.stop());
        EXPECT_TRUE(sawEvent(client, ITCH_SE_END_OF_MESSAGES)) << "no 'C' at a clean shutdown";
        const std::vector<uint64_t> seqs = client.datagramSequences();
        ASSERT_FALSE(seqs.empty());
        lastBefore = *std::max_element(seqs.begin(), seqs.end());
    }
    const size_t arrivedBefore = client.datagramSequences().size();

    Engine e;
    boot(e, files, client, 10);
    ASSERT_GT(e.pid, 0);
    client.setRetransmitPort(e.ports.retransmit);
    // The client never restarted: it applies the new life's messages only if
    // they continue the sequence. Its start of messages clears the books, and
    // the start-of-day snapshot that follows must rebuild the replayed ones.
    ASSERT_TRUE(sawEvent(client, ITCH_SE_START_OF_MESSAGES, 2))
        << "the restarted feed's messages were not applied (did the sequence restart at 1?)";
    const std::vector<uint64_t> seqs = client.datagramSequences();
    ASSERT_GT(seqs.size(), arrivedBefore);
    EXPECT_EQ(seqs[arrivedBefore], lastBefore + 1) << "the sequence did not continue";
    EXPECT_EQ(converge(client, e.ports.admin), "");
    EXPECT_FALSE(client.depth(0, Side::Buy).empty()) << "the snapshot carried no book";
    EXPECT_EQ(client.resyncs(), kSymbols) << "a resumed start of day opens each symbol with a resync";

    // And the live feed carries on from the snapshot.
    Trader t(e.ports.gateway);
    ASSERT_TRUE(t.ok());
    ASSERT_TRUE(t.acked(limit(0, 9001, kTaker, Side::Sell, 10030, 5)));
    EXPECT_EQ(converge(client, e.ports.admin), "");
    EXPECT_EQ(client.error(), "");
    EXPECT_TRUE(e.stop());
}

TEST(OrderEngineItchFeed, LostDatagramsAreRecoveredFromTheRetransmissionService) {
    Files files("drops");
    ItchFeedClient client(kSession);
    // Two from the start-of-day messages and a run from the trading.
    client.dropSequences({3, 4, 9, 10, 11});
    ASSERT_TRUE(client.start());
    Engine e;
    boot(e, files, client, 15);
    ASSERT_GT(e.pid, 0);
    client.setRetransmitPort(e.ports.retransmit);

    Trader t(e.ports.gateway);
    ASSERT_TRUE(t.ok());
    for (SymbolId s = 0; s < kSymbols; ++s) tradeEverything(t, s);

    EXPECT_EQ(converge(client, e.ports.admin), "");
    EXPECT_GE(client.dropped(), 1u);   // the datagrams carrying those numbers
    EXPECT_GE(client.recoveredMessages(), 5u);
    EXPECT_EQ(client.error(), "");
    EXPECT_TRUE(e.stop());
}

TEST(OrderEngineItchFeed, EitherLineCoversWhatTheOtherLoses) {
    Files files("lines");
    ItchFeedClient client(kSession);
    client.loseAlternately();
    ASSERT_TRUE(client.startLineB() && client.start());
    Engine e;
    boot(e, files, client, 25, {"--itch-dest-b", "127.0.0.1:" + std::to_string(client.portB())});
    ASSERT_GT(e.pid, 0);

    Trader t(e.ports.gateway);
    ASSERT_TRUE(t.ok());
    for (SymbolId s = 0; s < kSymbols; ++s) tradeEverything(t, s);

    EXPECT_EQ(converge(client, e.ports.admin), "");
    EXPECT_EQ(client.error(), "");
    EXPECT_GE(client.dropped(), 4u) << "too little was lost to show anything";
    EXPECT_EQ(client.recoveredMessages(), 0u);
    const uint16_t admin = e.ports.admin;
    EXPECT_GT(metric(admin, "itchDatagramsSentB"), 0);
    EXPECT_EQ(metric(admin, "itchSendFailures"), 0);
    EXPECT_EQ(metric(admin, "itchSendFailuresB"), 0);
    EXPECT_TRUE(e.stop());
}

TEST(OrderEngineItchFeed, ScheduledSessionTransitionsReachTheFeedAsH) {
    // A late start fires every boundary already past, in order, in the
    // scheduler's first tick: pre-open (quotation only), open (trading),
    // closing auction (quotation only), close (halted). The scheduler reads
    // the real UTC clock and runs Monday to Friday only, and OrderEngine has
    // no clock seam, so there is nothing to assert on a UTC weekend, and in
    // the first minutes of a day the boundaries are not all past yet.
    const std::time_t now = std::time(nullptr);
    std::tm utc{};
    gmtime_r(&now, &utc);
    if (utc.tm_wday == 0 || utc.tm_wday == 6 || (utc.tm_hour == 0 && utc.tm_min < 5)) {
        GTEST_SKIP() << "UTC weekend or 00:00-00:05";  // skip-ok: the scheduler fires nothing on a UTC weekend and OrderEngine has no clock seam; TestSessionScheduler covers the timetable with a manual clock
    }
    const std::vector<char> expected{ITCH_TRADING_STATE_QUOTATION_ONLY, ITCH_TRADING_STATE_TRADING,
                                     ITCH_TRADING_STATE_QUOTATION_ONLY, ITCH_TRADING_STATE_HALTED};
    const size_t due = expected.size();

    Files files("session");
    ItchFeedClient client(kSession);
    ASSERT_TRUE(client.start());
    Engine e;
    boot(e, files, client, 20, {"--session-schedule", "00:00,00:01,00:02,00:03"});
    ASSERT_GT(e.pid, 0);
    ASSERT_TRUE(sawEvent(client, ITCH_SE_START_OF_MESSAGES)) << "no feed from the engine";

    for (SymbolId s = 0; s < kSymbols; ++s) {
        // The start-of-day snapshot's 'H', then one per transition.
        ItchFeedClient::waitUntil([&] { return client.tradingStates(s).size() >= 1 + due; },
                                  kWaitMs);
        const std::vector<char> states = client.tradingStates(s);
        ASSERT_EQ(states.size(), 1 + due) << "symbol " << s;
        EXPECT_EQ(std::vector<char>(states.begin() + 1, states.end()), expected) << "symbol " << s;
    }
    EXPECT_EQ(client.error(), "");
    EXPECT_TRUE(e.stop());
}
