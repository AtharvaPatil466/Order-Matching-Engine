// OrderEngineItchTier2Test — tier 2 of the shipped binary's ITCH feed, end to
// end. OrderEngine is booted as OrderEngineItchFeedTest boots it, with the
// tier-2 flags, and everything is observed from outside the process: the order
// port in, the feed, its services and the admin views out.
//
//   * A late joiner: it hears nothing of the first trading, starts buffering
//     the live feed, takes a snapshot from --itch-snapshot-port while trading
//     goes on, applies the live messages from the End of Snapshot number on,
//     and its books equal /book for every symbol (Rule 13.11).
//   * The store across a restart: what a subscriber received before a clean
//     restart on the same journal, sequence file and --itch-store comes back
//     byte for byte from the restarted engine's retransmission service
//     (Rule 13.7).
//   * The standard UDP re-request: a subscriber that loses datagrams on
//     purpose recovers through --itch-request-port alone, with no SoupBinTCP
//     service running (Rule 13.8).
//   * A burst shares datagrams (Rule 13.9); an idle feed heartbeats at
//     --itch-heartbeat-ms, and a clean stop sends 'C' and then MoldUDP64 End of
//     Session (Rule 13.10).
//
// /metrics and /prometheus carry each service's counters.
//
// Ports 32700-32759: order entry 32700+slot, admin 32715+slot, retransmission
// (TCP) and re-request (UDP) 32730+slot, snapshots 32745+slot, slots 0-14,
// three tries per boot. (OrderEngineItchFlagsTest has 32760-32765.)
//
// Usage: run by ctest; ORDER_ENGINE_BIN is the binary under test.

#include "OrderEngineItchSupport.h"

#include <thread>

namespace {

constexpr Layout kLayout{32700, 15, 3};

// Orders after the snapshot or between phases: new ids, prices inside the
// levels tradeEverything uses, so /book's ten levels a side still hold it all.
void tradeMore(Trader& t, SymbolId s, OrderId base) {
    ASSERT_TRUE(t.acked(limit(s, base + 1, kMaker, Side::Buy, 9995, 15)));
    ASSERT_TRUE(t.acked(limit(s, base + 2, kTaker, Side::Sell, 9995, 5)));    // partial fill
    ASSERT_TRUE(t.acked(limit(s, base + 3, kMaker, Side::Sell, 10045, 25)));
    ASSERT_TRUE(t.acked(cancel(s, base + 3)));
}

// Both counts on /metrics and /prometheus; -1 when either is missing or they differ.
long long onBoth(uint16_t admin, const std::string& name) {
    const long long json = metric(admin, name);
    return json == prometheusMetric(admin, name) ? json : -1;
}

}  // namespace

TEST(OrderEngineItchTier2, ALateJoinerFromASnapshotHoldsWhatTheAdminViewHolds) {
    Files files("late");
    ItchFeedClient late(kSession);
    late.setListening(false);   // not in the group yet
    ASSERT_TRUE(late.start());
    Engine e;
    boot(e, files, late.port(), kLayout, 0, kSnapshot);
    ASSERT_GT(e.pid, 0);
    Trader t(e.ports.gateway);
    ASSERT_TRUE(t.ok());
    for (SymbolId s = 0; s < kSymbols; ++s) tradeEverything(t, s);   // it hears none of this

    late.setListening(true);    // joins: buffers the live feed from here
    std::thread during([&] {    // trading goes on while it takes the snapshot
        for (SymbolId s = 0; s < kSymbols; ++s) tradeMore(t, s, 5000 + 100 * s);
    });
    const uint64_t endOfSnapshot = late.joinFromSnapshot(e.ports.snapshot);
    during.join();
    ASSERT_GT(endOfSnapshot, 1u) << late.error();
    EXPECT_TRUE(late.received(1).empty()) << "the late joiner heard the start of day";

    for (SymbolId s = 0; s < kSymbols; ++s) tradeMore(t, s, 6000 + 100 * s);   // after it
    EXPECT_EQ(converge(late, e.ports.admin), "");
    EXPECT_FALSE(late.depth(0, Side::Buy).empty()) << "the snapshot carried no book";
    EXPECT_EQ(late.error(), "");
    EXPECT_EQ(onBoth(e.ports.admin, "itchSnapshotsServed"), 1)
        << gwtest::httpGet(e.ports.admin, "/prometheus");
    EXPECT_TRUE(e.stop());
}

TEST(OrderEngineItchTier2, TheStoreServesWhatWasSentBeforeARestart) {
    Files files("store");
    ItchFeedClient client(kSession);
    ASSERT_TRUE(client.start());
    const std::vector<std::string> store{"--itch-store", files.store};
    uint64_t lastBefore = 0;
    {
        Engine e;
        boot(e, files, client.port(), kLayout, 3, kRetransmit, store);
        ASSERT_GT(e.pid, 0);
        client.setRetransmitPort(e.ports.retransmit);
        Trader t(e.ports.gateway);
        ASSERT_TRUE(t.ok());
        for (SymbolId s = 0; s < kSymbols; ++s) tradeEverything(t, s);
        ASSERT_EQ(converge(client, e.ports.admin), "");
        EXPECT_EQ(onBoth(e.ports.admin, "itchStoreFailed"), 0);
        ASSERT_TRUE(e.stop());
        ASSERT_TRUE(ItchFeedClient::waitUntil([&] { return client.endOfSession(); }, kWaitMs));
        lastBefore = client.nextExpected() - 1;   // everything through 'C'
    }
    ASSERT_GT(lastBefore, 20u);
    ASSERT_LE(lastBefore, ITCH_RETRANSMIT_MAX_REPLAY);

    Engine e;
    boot(e, files, client.port(), kLayout, 6, kRetransmit, store);
    ASSERT_GT(e.pid, 0);
    ASSERT_TRUE(sawEvent(client, ITCH_SE_START_OF_MESSAGES, 2)) << "the restarted feed is silent";

    // The whole first life, from the second one's service.
    const ItchFeedClient::Fetched f =
        ItchFeedClient::fetchRange(e.ports.retransmit, 1, static_cast<uint16_t>(lastBefore));
    ASSERT_TRUE(f.connected);
    EXPECT_FALSE(f.ended) << "the restarted engine no longer holds [1, " << lastBefore << "]";
    ASSERT_EQ(f.messages.size(), lastBefore);
    for (uint64_t seq = 1; seq <= lastBefore; ++seq)
        EXPECT_EQ(f.messages[seq - 1], client.received(seq)) << "message " << seq;
    EXPECT_EQ(onBoth(e.ports.admin, "itchStoreFailed"), 0);
    EXPECT_EQ(client.error(), "");
    EXPECT_TRUE(e.stop());
}

TEST(OrderEngineItchTier2, DroppedDatagramsAreRecoveredOverUdpAlone) {
    Files files("udp");
    ItchFeedClient client(kSession);
    // Two from the start of day, a run from the trading, one near the end.
    const std::set<uint64_t> lost{3, 4, 9, 10, 11, 25};
    client.dropSequences(lost);
    ASSERT_TRUE(client.start());
    Engine e;
    boot(e, files, client.port(), kLayout, 9, kRequest);   // no --itch-retransmit-port
    ASSERT_GT(e.pid, 0);
    client.setRequestPort(e.ports.request);

    Trader t(e.ports.gateway);
    ASSERT_TRUE(t.ok());
    for (SymbolId s = 0; s < kSymbols; ++s) tradeEverything(t, s);

    EXPECT_EQ(converge(client, e.ports.admin), "");
    EXPECT_GE(client.dropped(), 1u);
    EXPECT_GE(client.recoveredMessages(), lost.size());
    EXPECT_EQ(client.error(), "");
    const uint16_t admin = e.ports.admin;
    EXPECT_GE(onBoth(admin, "itchRequestsServed"), 1) << gwtest::httpGet(admin, "/metrics");
    EXPECT_GE(onBoth(admin, "itchRequestMessagesResent"), static_cast<long long>(lost.size()));
    EXPECT_EQ(onBoth(admin, "itchRequestsIgnored"), 0);
    EXPECT_GE(onBoth(admin, "itchRequestsThrottled"), 0);
    EXPECT_EQ(onBoth(admin, "itchRequestSendFailures"), 0);
    EXPECT_TRUE(e.stop());
}

TEST(OrderEngineItchTier2, ABurstSharesDatagramsAnIdleFeedHeartbeatsAndAStopEndsTheSession) {
    Files files("burst");
    ItchFeedClient client(kSession);
    ASSERT_TRUE(client.start());
    Engine e;
    boot(e, files, client.port(), kLayout, 12, 0, {"--itch-heartbeat-ms", "50"});
    ASSERT_GT(e.pid, 0);
    ASSERT_TRUE(sawEvent(client, ITCH_SE_START_OF_MESSAGES)) << "no feed from the engine";
    const uint16_t admin = e.ports.admin;
    // Datagrams that carry messages: heartbeats are datagrams too.
    const auto dataDatagrams = [&] {
        return metric(admin, "itchDatagramsSent") - metric(admin, "itchHeartbeatsSent");
    };

    // A burst: every order sent before any answer is read. Five bid and five
    // ask levels on symbol 0, and every fourth order a seller crossing the bids.
    std::vector<OrderRequest> burst;
    for (OrderId k = 0; k < 400; ++k) {
        const Price off = static_cast<Price>(k % 5);
        if (k % 4 == 3)
            burst.push_back(limit(0, 10000 + k, kTaker, Side::Sell, 9900, 5));
        else if (k % 2 == 0)
            burst.push_back(limit(0, 10000 + k, kMaker, Side::Buy, 9900 + off, 10));
        else
            burst.push_back(limit(0, 10000 + k, kMaker, Side::Sell, 10100 + off, 10));
    }
    const long long messagesBefore = metric(admin, "itchMessagesSent");
    const long long datagramsBefore = dataDatagrams();
    Trader t(e.ports.gateway);
    ASSERT_TRUE(t.ok());
    ASSERT_TRUE(t.burst(burst));
    ASSERT_EQ(converge(client, admin), "");
    const long long messages = metric(admin, "itchMessagesSent") - messagesBefore;
    const long long datagrams = dataDatagrams() - datagramsBefore;
    std::printf("burst of %zu orders: %lld messages in %lld datagrams (%.1f a datagram)\n",
                burst.size(), messages, datagrams,
                datagrams > 0 ? static_cast<double>(messages) / static_cast<double>(datagrams) : 0.0);
    EXPECT_GE(messages, static_cast<long long>(burst.size()));
    EXPECT_LT(datagrams * 4, messages) << "messages did not share datagrams";

    // Idle: heartbeats, each carrying the next number.
    const uint64_t heard = client.heartbeats();
    EXPECT_TRUE(ItchFeedClient::waitUntil([&] { return client.heartbeats() >= heard + 3; }, kWaitMs))
        << "no heartbeats from an idle feed";
    EXPECT_GE(onBoth(admin, "itchHeartbeatsSent"), 3);

    // A clean stop: 'C', then End of Session.
    ASSERT_TRUE(e.stop());
    ASSERT_TRUE(ItchFeedClient::waitUntil([&] { return client.endOfSession(); }, kWaitMs))
        << "no MoldUDP64 End of Session at a clean stop";
    EXPECT_EQ(client.lastEventAtEndOfSession(), ITCH_SE_END_OF_MESSAGES);
    EXPECT_EQ(client.error(), "");
}
