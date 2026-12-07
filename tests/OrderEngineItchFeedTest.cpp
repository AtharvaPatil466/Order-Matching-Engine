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
//   * With --session-schedule, each scheduled transition reaches the client as
//     an 'H' Trading Action.
//
// Ports 32300-32399: order entry 32300+slot, admin 32330+slot, retransmission
// 32360+slot; every case boots on its own slots so ctest -j can run them side
// by side.
//
// Usage: run by ctest; ORDER_ENGINE_BIN is the binary under test.

#include "GatewayProcess.h"
#include "GatewayTestClient.h"
#include "ItchFeedClient.h"
#include "TempPath.h"

#include <gtest/gtest.h>

#include <algorithm>

#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <vector>

using namespace OrderMatcher;
using OrderMatcher::testing::ItchFeedClient;

namespace {

constexpr const char*   kUser      = "firm-a";
constexpr const char*   kSecret    = "not-a-real-secret";
constexpr const char*   kSession   = "OBTEST";
constexpr ParticipantId kMaker     = 7;
constexpr ParticipantId kTaker     = 8;
constexpr SymbolId      kSymbols   = 2;
constexpr uint16_t      kFirstPort = 32300;   // order entry; admin +30, retransmission +60
constexpr int           kWaitMs    = 15000;   // a sanitizer run is slow

struct Ports {
    uint16_t gateway = 0;
    uint16_t admin = 0;
    uint16_t retransmit = 0;
};

// One engine process; killed if a check fails before it is stopped.
struct Engine {
    pid_t pid = -1;
    Ports ports;
    ~Engine() { kill9(); }
    void kill9() {
        if (pid <= 0) return;
        kill(pid, SIGKILL);
        waitpid(pid, nullptr, 0);
        pid = -1;
    }
    bool stop() {
        const bool clean = gwtest::stopCleanly(pid);
        pid = -1;
        return clean;
    }
};

// What every case's engine shares: credentials, a band per symbol, a journal
// and a sequence file, all owned by this process.
struct Files {
    std::string creds = uniqueTempPath("itch_e2e.creds");
    std::string config = uniqueTempPath("itch_e2e.conf");
    std::string journal = gwtest::tempJournalPath("itch_e2e");
    std::string seq = uniqueTempPath("itch_e2e.seq");

    explicit Files(const std::string& tag) {
        creds += tag;
        config += tag;
        journal += tag;
        seq += tag;
        for (const std::string* f : {&creds, &config, &journal, &seq}) std::remove(f->c_str());
        std::ofstream(creds) << kUser << ":" << kSecret << ":" << kMaker << "," << kTaker << "\n";
        std::ofstream conf(config);
        conf << "log_sink = null\n";
        for (SymbolId s = 0; s < kSymbols; ++s) {
            conf << "instrument." << s << ".min_price = 5000\n"
                 << "instrument." << s << ".max_price = 15000\n";
        }
    }
    ~Files() {
        for (const std::string* f : {&creds, &config, &journal, &seq}) std::remove(f->c_str());
    }
};

// A file's bytes, and whether it existed, so a failed boot can be undone.
struct Saved {
    bool        existed = false;
    std::string bytes;
};

Saved save(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return {};
    return {true, std::string(std::istreambuf_iterator<char>(in), {})};
}

void restore(const std::string& path, const Saved& s) {
    if (!s.existed) {
        std::remove(path.c_str());
        return;
    }
    std::ofstream(path, std::ios::binary | std::ios::trunc) << s.bytes;
}

// Boot on the first slot from `firstSlot` (five tries) whose ports are free.
// An attempt that a taken port refuses may already have started the feed,
// which reserves a sequence block in the seq file: the next slot must find the
// files as this boot did, or a first boot resumes as a restart (a resync per
// symbol, numbering past the reservation).
void boot(Engine& e, const Files& files, const ItchFeedClient& client, int firstSlot,
          const std::vector<std::string>& extra = {}) {
    const Saved seq = save(files.seq);
    const Saved journal = save(files.journal);
    for (int slot = firstSlot; slot < firstSlot + 5; ++slot) {
        restore(files.seq, seq);
        restore(files.journal, journal);
        const Ports p{static_cast<uint16_t>(kFirstPort + slot),
                      static_cast<uint16_t>(kFirstPort + 30 + slot),
                      static_cast<uint16_t>(kFirstPort + 60 + slot)};
        std::vector<std::string> args{
            "--config", files.config, "--journal", files.journal,
            "--port", std::to_string(p.admin), "--admin-no-auth",
            "--participant-credentials", files.creds,
            "--symbols", std::to_string(kSymbols), "--threads", "2",
            "--itch-dest", "127.0.0.1:" + std::to_string(client.port()),
            "--itch-session", kSession, "--itch-seq-file", files.seq,
            "--itch-retransmit-port", std::to_string(p.retransmit)};
        args.insert(args.end(), extra.begin(), extra.end());
        e.pid = gwtest::startEngine(ORDER_ENGINE_BIN, p.gateway, args);
        if (e.pid > 0) {
            e.ports = p;
            return;
        }
    }
    FAIL() << "OrderEngine did not boot with the ITCH flags (slots " << firstSlot << "+)";
}

// ── Order entry ────────────────────────────────────────────────────────────

class Trader {
public:
    explicit Trader(uint16_t port) {
        connected_ = c_.connect(port);
        if (!connected_) return;
        c_.setRecvTimeout(10);
        GatewayResponseV2 r{};
        connected_ = c_.sendLogin(kUser, kSecret) && c_.recvResponseV2(r) &&
                     r.response.type == GatewayResponse::Type::Ack;
    }
    bool ok() const { return connected_; }

    // Send and wait for the answer, skipping execution reports.
    bool acked(const OrderRequest& req) {
        GatewayResponseV2 r{};
        if (!c_.sendOrderV2(req, req.orderId) || !c_.recvResponseV2(r)) return false;
        while (r.response.type == GatewayResponse::Type::TradeNotification ||
               r.response.type == GatewayResponse::Type::OrderUpdateNotification) {
            if (!c_.recvResponseV2(r)) return false;
        }
        return r.response.type == GatewayResponse::Type::Ack;
    }

private:
    TestClient c_;
    bool connected_ = false;
};

OrderRequest limit(SymbolId s, OrderId id, ParticipantId who, Side side, Price px, Quantity qty) {
    OrderRequest r{};
    r.type = OrderRequest::Type::NewOrder;
    r.symbolId = s;
    r.orderId = id;
    r.participantId = who;
    r.side = side;
    r.price = px;
    r.qty = qty;
    r.orderType = OrderType::Limit;
    r.tif = TimeInForce::GTC;
    return r;
}

OrderRequest iceberg(SymbolId s, OrderId id, Side side, Price px, Quantity qty, Quantity shown) {
    OrderRequest r = limit(s, id, kMaker, side, px, qty);
    r.orderType = OrderType::Iceberg;
    r.displayQty = shown;
    return r;
}

OrderRequest cancel(SymbolId s, OrderId id) {
    OrderRequest r = limit(s, id, kMaker, Side::Buy, 0, 0);
    r.type = OrderRequest::Type::Cancel;
    return r;
}

// Rests on both sides, a partial fill, an iceberg slice consumed and refreshed,
// a cancel. Ids are distinct per symbol. Ten levels a side at most, the
// depth /book shows.
void tradeEverything(Trader& t, SymbolId s) {
    const OrderId b = 1000 * (s + 1);
    ASSERT_TRUE(t.acked(limit(s, b + 1, kMaker, Side::Buy, 10000, 100)));
    ASSERT_TRUE(t.acked(limit(s, b + 2, kMaker, Side::Buy, 9990, 50)));
    ASSERT_TRUE(t.acked(limit(s, b + 3, kMaker, Side::Sell, 10050, 80)));
    ASSERT_TRUE(t.acked(limit(s, b + 4, kTaker, Side::Sell, 10000, 30)));   // partial fill
    ASSERT_TRUE(t.acked(iceberg(s, b + 5, Side::Sell, 10040, 200, 20)));
    ASSERT_TRUE(t.acked(limit(s, b + 6, kTaker, Side::Buy, 10040, 30)));    // slice, refresh, 10
    ASSERT_TRUE(t.acked(cancel(s, b + 2)));
    ASSERT_TRUE(t.acked(limit(s, b + 7, kTaker, Side::Buy, 9980, 40)));
}

// ── /book, and the client's book against it ────────────────────────────────

struct BookSide {
    std::map<Price, Quantity> levels;
    long long orders = 0;
};

// One side of /book's JSON: [{"price":P,"qty":Q,"orders":N},...].
BookSide parseSide(const std::string& body, const std::string& side) {
    BookSide out;
    const size_t open = body.find("\"" + side + "\":[");
    if (open == std::string::npos) return out;
    const size_t close = body.find(']', open);
    for (size_t at = body.find("\"price\":", open); at != std::string::npos && at < close;
         at = body.find("\"price\":", at + 1)) {
        const Price px = std::strtoll(body.c_str() + at + 8, nullptr, 10);
        const size_t q = body.find("\"qty\":", at);
        const size_t n = body.find("\"orders\":", at);
        out.levels[px] = static_cast<Quantity>(std::strtoll(body.c_str() + q + 6, nullptr, 10));
        out.orders += std::strtoll(body.c_str() + n + 9, nullptr, 10);
    }
    return out;
}

// "" when the client's book of `s` equals /book, otherwise what differs.
std::string bookDiff(const ItchFeedClient& client, uint16_t admin, SymbolId s) {
    const std::string body = gwtest::httpGet(admin, "/book?symbolId=" + std::to_string(s));
    if (body.empty()) return "/book did not answer";
    const BookSide bids = parseSide(body, "bids");
    const BookSide asks = parseSide(body, "asks");
    std::string diff;
    if (client.depth(s, Side::Buy) != bids.levels) diff += " bids differ;";
    if (client.depth(s, Side::Sell) != asks.levels) diff += " asks differ;";
    if (static_cast<long long>(client.liveOrders(s)) != bids.orders + asks.orders)
        diff += " client holds " + std::to_string(client.liveOrders(s)) + " orders;";
    return diff.empty() ? diff : "symbol " + std::to_string(s) + ":" + diff + " /book " + body;
}

// Wait for every symbol's book to match /book; the last difference if not.
std::string converge(const ItchFeedClient& client, uint16_t admin) {
    std::string diff;
    ItchFeedClient::waitUntil([&] {
        diff.clear();
        for (SymbolId s = 0; s < kSymbols && diff.empty(); ++s) diff = bookDiff(client, admin, s);
        return diff.empty();
    }, kWaitMs);
    return diff;
}

// A counter from the admin /metrics JSON, or -1 when it is not there.
long long metric(uint16_t admin, const std::string& name) {
    const std::string body = gwtest::httpGet(admin, "/metrics");
    const size_t at = body.find("\"" + name + "\":");
    return at == std::string::npos ? -1
                                   : std::strtoll(body.c_str() + at + name.size() + 3, nullptr, 10);
}

bool sawEvent(const ItchFeedClient& client, char code, size_t times = 1) {
    return ItchFeedClient::waitUntil([&] {
        const std::vector<char> ev = client.systemEvents();
        return static_cast<size_t>(std::count(ev.begin(), ev.end(), code)) >= times;
    }, kWaitMs);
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
