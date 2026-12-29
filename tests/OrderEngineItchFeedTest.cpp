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
//     an 'H' Trading Action (OrderEngineFixedClock: the same main.cpp, its
//     session clock fixed on a weekday, which the shipped binary cannot be told).
//   * When the sequence file cannot be written, the feed halts at the number it
//     could not reserve, stderr and itchHalted say so, and orders still trade.
//
// Ports 32300-32399: order entry 32300+slot, admin 32330+slot, retransmission
// 32360+slot, and from 32390 up the same three, three slots each, for the halt;
// every case boots on its own slots so ctest -j can run them side by side.
//
// Usage: run by ctest; ORDER_ENGINE_BIN is the binary under test.

#include "OrderEngineItchSupport.h"

#include <fcntl.h>
#include <sys/stat.h>

namespace {

constexpr Layout kLayout{32300, 30, 5};   // order entry 32300+slot, admin +30, retransmission +60

void boot(Engine& e, const Files& files, const ItchFeedClient& client, int firstSlot,
          const std::vector<std::string>& extra = {}) {
    boot(e, files, client.port(), kLayout, firstSlot, kRetransmit, extra);
}

// While it lives, what this process starts writes its stderr to `path`.
class StderrTo {
public:
    explicit StderrTo(const std::string& path) : saved_(::dup(STDERR_FILENO)) {
        const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0600);
        if (fd < 0) return;
        ::dup2(fd, STDERR_FILENO);
        ::close(fd);
    }
    ~StderrTo() {
        ::dup2(saved_, STDERR_FILENO);
        ::close(saved_);
    }
    StderrTo(const StderrTo&)            = delete;
    StderrTo& operator=(const StderrTo&) = delete;

private:
    int saved_;
};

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
    // closing auction (quotation only), close (halted). The scheduler runs
    // Monday to Friday, so this boots the same main.cpp with its session clock
    // fixed at noon on a Wednesday.
    const std::vector<char> expected{ITCH_TRADING_STATE_QUOTATION_ONLY, ITCH_TRADING_STATE_TRADING,
                                     ITCH_TRADING_STATE_QUOTATION_ONLY, ITCH_TRADING_STATE_HALTED};
    const size_t due = expected.size();

    Files files("session");
    ItchFeedClient client(kSession);
    ASSERT_TRUE(client.start());
    Engine e;
    e.binary = ORDER_ENGINE_FIXED_CLOCK_BIN;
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
    // And the venue's own codes for the same day (Rule 13.14).
    EXPECT_TRUE(sawEvent(client, ITCH_SE_END_OF_SYSTEM));
    EXPECT_EQ(client.systemEvents(),
              (std::vector<char>{ITCH_SE_START_OF_MESSAGES, ITCH_SE_START_OF_SYSTEM,
                                 ITCH_SE_START_OF_MARKET, ITCH_SE_END_OF_MARKET,
                                 ITCH_SE_END_OF_SYSTEM}));
    EXPECT_EQ(client.error(), "");
    EXPECT_TRUE(e.stop());
}

TEST(OrderEngineItchFeed, TheShippedBinaryHasNoFixedSessionClock) {
    const auto saysTestBuild = [](const char* binary) {
        std::ifstream in(binary, std::ios::binary);
        const std::string bytes(std::istreambuf_iterator<char>(in), {});
        return bytes.find("TEST BUILD, NOT FOR TRADING") != std::string::npos;
    };
    EXPECT_TRUE(saysTestBuild(ORDER_ENGINE_FIXED_CLOCK_BIN)) << "the check looks for the wrong text";
    EXPECT_FALSE(saysTestBuild(ORDER_ENGINE_BIN)) << "OrderEngine was built with a fixed session clock";
}

TEST(OrderEngineItchFeed, AFeedThatCannotWriteItsSequenceFileHaltsAndOrdersStillTrade) {
    // The binary reserves this many numbers per write, the first block at boot
    // (Rule 13.6), so the write that fails is the one for the number after it.
    constexpr long long kReserved = 65536;
    Files files("halt");
    const std::string log = uniqueTempPath("itch_e2e_halt.log");
    std::remove(log.c_str());
    ItchFeedClient client(kSession);
    ASSERT_TRUE(client.start());
    Engine e;
    {
        const StderrTo capture(log);
        boot(e, files, client.port(), Layout{32390, 3, 3}, 0, kRetransmit);
    }
    ASSERT_GT(e.pid, 0);
    const uint16_t admin = e.ports.admin;
    EXPECT_EQ(metric(admin, "itchHalted"), 0);

    // A directory where the file was: the new file cannot be renamed over it,
    // for root either (permissions would not stop root).
    ASSERT_EQ(std::remove(files.seq.c_str()), 0);
    ASSERT_EQ(::mkdir(files.seq.c_str(), 0700), 0);

    // An iceberg showing one share, bought whole, is an execution and a new
    // displayed order per share: many feed messages for two requests. An
    // iceberg has at most 100 slices.
    Trader t(e.ports.gateway);
    ASSERT_TRUE(t.ok());
    constexpr Quantity kShares = 100;
    OrderId id = 1;
    for (int round = 0; round < 1000 && metric(admin, "itchHalted") == 0; ++round, id += 2) {
        ASSERT_TRUE(t.acked(iceberg(0, id, Side::Sell, 10000, kShares, 1)));
        ASSERT_TRUE(t.acked(limit(0, id + 1, kTaker, Side::Buy, 10000, kShares)));
    }
    EXPECT_EQ(metric(admin, "itchHalted"), 1) << gwtest::httpGet(admin, "/metrics");
    EXPECT_EQ(prometheusMetric(admin, "itchHalted"), 1);
    // Every number it had reserved went out, and none above.
    EXPECT_EQ(metric(admin, "itchMessagesSent"), kReserved);

    const auto haltLines = [&] {
        std::ifstream in(log);
        const std::string text(std::istreambuf_iterator<char>(in), {});
        size_t n = 0;
        for (size_t at = text.find("[ITCH] HALTED: the sequence file " + files.seq);
             at != std::string::npos; at = text.find("[ITCH] HALTED", at + 1))
            ++n;
        return n;
    };
    EXPECT_TRUE(ItchFeedClient::waitUntil([&] { return haltLines() > 0; }, kWaitMs));

    // Orders still trade: a rest, a fill against it, and /book shows what is left.
    ASSERT_TRUE(t.acked(limit(1, id, kMaker, Side::Buy, 9000, 10)));
    ASSERT_TRUE(t.acked(limit(1, id + 1, kTaker, Side::Sell, 9000, 4)));
    const std::map<Price, Quantity> left{{9000, 6}};
    EXPECT_EQ(parseSide(gwtest::httpGet(admin, "/book?symbolId=1"), "bids").levels, left);
    // The feed says nothing of them, nor at the stop.
    EXPECT_EQ(metric(admin, "itchMessagesSent"), kReserved);
    EXPECT_TRUE(e.stop());
    const std::vector<char> events = client.systemEvents();
    EXPECT_EQ(std::count(events.begin(), events.end(), ITCH_SE_END_OF_MESSAGES), 0);
    EXPECT_EQ(haltLines(), 1u);
    std::remove(log.c_str());
    std::remove((files.seq + ".tmp").c_str());   // what the failed rename left
}
