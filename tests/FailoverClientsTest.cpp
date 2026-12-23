// FailoverClientsTest — what a client and a market-data subscriber go through
// when the primary is replaced (docs/HighAvailability.md §7 and §11, phase 3).
//
// Two engines and a witness, the shipped binary, killed and promoted as the
// Runbook does it. Both engines publish to one UDP port, as they would to one
// multicast group, and have the same --itch-session.
//
//   FailoverItchSessionTest        a subscriber follows the venue through three
//                                  primaries, one node leading twice: each time a
//                                  new session numbered from 1, and the book of
//                                  the node that trades. A late joiner gets it
//                                  from the new primary's snapshot service.
//   FailoverReportResumeTest       a client resumes on the new primary after its
//                                  last report: no gap, no repeat.
//   ClientResendAfterFailoverTest  of two orders given no answer, the one that was
//                                  committed is found by its report and the other,
//                                  which never will be, is sent again: each is in
//                                  the journal once.
//
// Ports 30480-30499, one case at a time (RESOURCE_LOCK in CMakeLists.txt).

#include "ItchFeedClient.h"
#include "TempPath.h"
#include "soak/SoakFlow.h"

#include <gtest/gtest.h>

using namespace OrderMatcher;
using OrderMatcher::testing::ItchFeedClient;
using soak::monoSec;

namespace {

constexpr ParticipantId kMaker = 100, kTaker = 101;
constexpr size_t kSymbols = 2;
constexpr double kPatience = 60;   // a sanitizer build is slow

template <typename F>
bool until(F&& done) {
    for (const double end = monoSec() + kPatience; monoSec() < end; soak::sleepSec(0.05))
        if (done()) return true;
    return false;
}

OrderRequest limit(ParticipantId who, OrderId id, Side side, Price px, Quantity qty) {
    OrderRequest r{};
    r.type = OrderRequest::Type::NewOrder;
    r.symbolId = 0;
    r.orderId = id;
    r.participantId = who;
    r.side = side;
    r.price = px;
    r.qty = qty;
    r.orderType = OrderType::Limit;
    r.tif = TimeInForce::GTC;
    return r;
}

// Nodes 0 and 1 are engines, 2 the witness.
class Cluster {
public:
    explicit Cluster(uint16_t feedPort) : feedPort_(feedPort) {
        dir_ = uniqueTempPath("failover_clients_") +
               ::testing::UnitTest::GetInstance()->current_test_info()->test_suite_name();
        std::filesystem::remove_all(dir_);
        for (int i = 0; i < 3; ++i) {
            std::filesystem::create_directories(file(i, ""));
            soak::writeVenue(file(i, ""), {kMaker, kTaker}, kSymbols, 50000, 150000, 1000);
            soak::Engine& e = nodes_[size_t(i)];
            e.bin = ORDER_ENGINE_BIN;
            e.logPath = file(i, "log");
            e.token = "failover-clients-token";
            e.gatewayPort = port(i, 0);
            e.adminPort = port(i, 1);
            e.env = {"OB_ADMIN_TOKEN=" + e.token, "OB_CLUSTER_ID=venue-1",
                     "OB_NODE_ID=node-" + std::to_string(i)};
            e.args = args(i);
        }
    }
    ~Cluster() {
        for (int i = 0; i < 3; ++i) kill(i);
        if (!::testing::Test::HasFailure()) std::filesystem::remove_all(dir_);
        else std::printf("the nodes' files: %s\n", dir_.c_str());
    }

    std::string file(int i, const std::string& name) const {
        return dir_ + "/node-" + std::to_string(i) + "/" + name;
    }
    uint16_t port(int i, int k) const { return uint16_t(30480 + 6 * i + k); }
    soak::Engine& node(int i) { return nodes_[size_t(i)]; }
    void kill(int i) { node(i).kill9(); }

    void start(int i) {
        std::string err;
        ASSERT_TRUE(node(i).spawn(err)) << err;
        ASSERT_TRUE(until([&] { return view(i, "durableIndex") >= 0; })) << node(i).logTail(20);
    }
    long long view(int i, const std::string& field) {
        return soak::jsonNum(soak::httpGet(node(i).adminPort, "/replication", node(i).token), field);
    }
    // The term it leads, once its order port is open; 0 if it never does.
    uint64_t promote(int i) {
        std::string said;
        int code = 0;
        until([&] {
            said = soak::httpAsk("POST", node(i).adminPort, "/promote", node(i).token, "", &code);
            return code == 200;
        });
        EXPECT_EQ(code, 200) << said << "\n" << node(i).logTail(20);
        return code == 200 ? uint64_t(soak::jsonNum(said, "term")) : 0;
    }
    // Every record of `from` is on the disk of `to`.
    bool level(int from, int to) {
        return until([&] {
            const long long a = view(from, "durableIndex");
            return a > 0 && view(to, "durableIndex") == a;
        });
    }
    // The best ten levels of a side as node i has them.
    std::map<Price, Quantity> book(int i, SymbolId s, const char* side) {
        std::map<Price, Quantity> out;
        const std::string body = soak::httpGet(node(i).adminPort, "/book?symbolId=" + std::to_string(s),
                                               node(i).token);
        for (const auto& [price, qty, count] : soak::parseSide(body, side)) out[price] = qty;
        return out;
    }
    bool sameBook(const ItchFeedClient& c, int i) {
        return until([&] {
            for (SymbolId s = 0; s < kSymbols; ++s)
                if (c.depth(s, Side::Buy) != book(i, s, "bids") ||
                    c.depth(s, Side::Sell) != book(i, s, "asks"))
                    return false;
            return true;
        });
    }
    // How often node i's journal adds participant p's order.
    int added(int i, ParticipantId p, OrderId id) {
        int n = 0;
        std::filesystem::create_directories(dir_ + "/scratch");
        for (const JournalEntry& e : soak::logRecords(file(i, "journal.wal"), dir_ + "/scratch"))
            n += e.entryType == JournalEntry::Type::AddOrder && gatewayOrderOwner(e.orderId) == p &&
                 clientOrderId(e.orderId) == id;
        return n;
    }

private:
    std::vector<std::string> args(int i) const {
        const auto at = [&](int j, int k) { return "127.0.0.1:" + std::to_string(port(j, k)); };
        std::string peers;
        for (int j = 0; j < 3; ++j)
            if (j != i) peers += (peers.empty() ? "" : ",") + ("node-" + std::to_string(j)) + "=" + at(j, 2);
        std::vector<std::string> a = {
            "--threads", "2", "--symbols", std::to_string(kSymbols), "--port", std::to_string(port(i, 1)),
            "--gateway-port", std::to_string(port(i, 0)), "--config", file(i, "engine.conf"),
            "--journal", file(i, "journal.wal"), "--participant-credentials", file(i, "participants.conf"),
            "--replicate-listen", at(i, 2), "--peers", peers};
        if (i == 2) a.push_back("--journal-only");
        else a.insert(a.end(), {"--report-store", file(i, "reports.store"),
                                "--itch-dest", "127.0.0.1:" + std::to_string(feedPort_),
                                "--itch-session", "TST", "--itch-seq-file", file(i, "itch.seq"),
                                "--itch-store", file(i, "itch.store"),
                                "--itch-retransmit-port", std::to_string(port(i, 3)),
                                "--itch-snapshot-port", std::to_string(port(i, 4)),
                                "--itch-heartbeat-ms", "100"});
        return a;
    }

    const uint16_t feedPort_;
    std::string dir_;
    std::array<soak::Engine, 3> nodes_;
};

// A client as §7 has it: it logs in, resumes, and keeps every report's number.
struct Client {
    ParticipantId id;
    soak::Conn conn;
    uint64_t term{0};             // of the primary it is logged in to
    uint64_t last{0};             // the last report it processed
    std::vector<uint64_t> seqs;   // every report's number, in the order they came
    std::set<OrderId> named;      // orders the reports name
    uint64_t next{1};

    explicit Client(ParticipantId p) : id(p) {}

    // Log in and read to the end the resume names. After this, an order sent
    // under an earlier term either is in `named` or does not exist.
    ::testing::AssertionResult login(uint16_t port) {
        GatewayResponse r{};
        if (!until([&] { return conn.connect(port); })) return ::testing::AssertionFailure() << "connect";
        if (!ask(makeGatewayLogin("p" + std::to_string(id), soak::soakSecret(id), next), r))
            return ::testing::AssertionFailure() << "login: " << r.errorMessage;
        term = r.sequenceId;
        if (!ask(makeGatewayResume(id, last, next), r))
            return ::testing::AssertionFailure() << "resume after " << last << ": " << r.errorMessage;
        while (last < r.sequenceId)
            if (!read(int(kPatience * 1000))) return ::testing::AssertionFailure() << "the replay stopped at " << last;
        return ::testing::AssertionSuccess();
    }
    void send(const OrderRequest& q) {
        GatewayRequestV2 f{};
        f.header.clientRequestId = next++;
        f.request = q;
        ASSERT_TRUE(conn.send(f));
    }
    ::testing::AssertionResult acked(const OrderRequest& q) {
        GatewayRequestV2 f{};
        f.header.clientRequestId = next;
        f.request = q;
        GatewayResponse r{};
        if (ask(f, r)) return ::testing::AssertionSuccess();
        return ::testing::AssertionFailure() << "order " << q.orderId << ": " << r.errorMessage;
    }
    bool hears(OrderId order) {
        return until([&] { return named.count(order) != 0 || (read(50) && named.count(order) != 0); });
    }

private:
    template <typename F>
    bool ask(const F& frame, GatewayResponse& r) {
        const uint64_t want = next++;
        if (!conn.send(frame)) return false;
        soak::Frame f;
        for (const double end = monoSec() + kPatience; monoSec() < end;) {
            const int got = conn.next(f, 100);
            if (got < 0) return false;
            if (got == 0) continue;
            if (!f.isAnswer()) take(f);
            else if (f.header.clientRequestId == want) {
                r = f.r;
                return r.type == GatewayResponse::Type::Ack;
            }
        }
        return false;
    }
    bool read(int ms) {
        soak::Frame f;
        if (conn.next(f, ms) != 1) return false;
        if (!f.isAnswer()) take(f);
        return true;
    }
    void take(const soak::Frame& f) {
        if (!f.tagged) return;   // before its resume: the replay repeats it
        seqs.push_back(f.stream.streamSeq);
        last = f.stream.streamSeq;
        named.insert(f.r.orderId);
    }
};

std::vector<uint64_t> oneTo(uint64_t n) {
    std::vector<uint64_t> v;
    for (uint64_t i = 1; i <= n; ++i) v.push_back(i);
    return v;
}

}  // namespace

TEST(FailoverItchSessionTest, ASubscriberFollowsThreePrimariesOneOfThemTwice) {
    ItchFeedClient sub("TST");
    std::atomic<int> leader{0};
    Cluster* venue = nullptr;
    sub.followTerms([&](uint64_t) { return venue->port(leader, 3); });
    // The port is known only once it is bound, and nothing is sent before a promotion.
    ASSERT_TRUE(sub.start());
    Cluster c(sub.port());
    venue = &c;
    for (int i = 0; i < 3; ++i) ASSERT_NO_FATAL_FAILURE(c.start(i));

    uint64_t term = c.promote(0);
    Client maker(kMaker), taker(kTaker);
    ASSERT_TRUE(maker.login(c.port(0, 0)));
    ASSERT_TRUE(taker.login(c.port(0, 0)));
    for (OrderId id = 1; id <= 5; ++id) ASSERT_TRUE(maker.acked(limit(kMaker, id, Side::Buy, 99990 - Price(id), 10)));
    ASSERT_TRUE(taker.acked(limit(kTaker, 1, Side::Sell, 99989, 4)));
    ASSERT_TRUE(c.sameBook(sub, 0)) << sub.error();
    EXPECT_GT(sub.nextExpected(), 6u);

    std::set<std::string> sessions{sub.session()};
    OrderId id = 10;
    for (const int next : {1, 0}) {
        ++id;
        const int old = leader;
        ASSERT_TRUE(c.level(old, next));
        c.kill(old);
        leader = next;
        const uint64_t won = c.promote(next);
        ASSERT_GT(won, term);
        term = won;
        ASSERT_NO_FATAL_FAILURE(c.start(old));
        // A new session, from 1: the start of day alone is the replayed book.
        ASSERT_TRUE(until([&] { return sub.session() == "TST" + std::string(6 - std::to_string(term).size(), '0') +
                                                            std::to_string(term); }))
            << sub.session() << " in term " << term;
        EXPECT_TRUE(sessions.insert(sub.session()).second);
        ASSERT_TRUE(c.sameBook(sub, next)) << sub.error();
        EXPECT_EQ(sub.received(1).empty(), false) << "message 1 of the session was not received";
        EXPECT_EQ(sub.depth(0, Side::Buy).size(), size_t(5 + (next == 0 ? 1 : 0)));
        // And it goes on from there.
        ASSERT_TRUE(maker.login(c.port(next, 0)));
        ASSERT_TRUE(maker.acked(limit(kMaker, id, Side::Buy, 99900 - Price(id), 7)));
        ASSERT_TRUE(c.sameBook(sub, next)) << sub.error();
    }
    EXPECT_EQ(sub.sessionsTaken(), 3u);
    EXPECT_EQ(sub.lostMessages(), 0u);
    EXPECT_EQ(sub.error(), "");
    EXPECT_TRUE(std::filesystem::exists(c.file(0, "itch.seq." + *sessions.begin())));
    EXPECT_TRUE(std::filesystem::exists(c.file(0, "itch.store." + *sessions.rbegin())));

    ItchFeedClient late(sub.session());
    ASSERT_TRUE(late.start());
    EXPECT_EQ(late.joinFromSnapshot(c.port(0, 4)), sub.nextExpected());
    EXPECT_EQ(late.depth(0, Side::Buy), sub.depth(0, Side::Buy));
    EXPECT_EQ(late.error(), "");
}

TEST(FailoverReportResumeTest, AClientGoesOnAfterItsLastReport) {
    Cluster c(9);   // the discard port: nobody listens to the feed
    for (int i = 0; i < 3; ++i) ASSERT_NO_FATAL_FAILURE(c.start(i));
    const uint64_t term = c.promote(0);
    Client maker(kMaker), taker(kTaker);
    ASSERT_TRUE(maker.login(c.port(0, 0)));
    ASSERT_TRUE(taker.login(c.port(0, 0)));
    EXPECT_EQ(maker.term, term) << "a login's Ack names the primary's term";
    for (OrderId id = 1; id <= 4; ++id) ASSERT_TRUE(maker.acked(limit(kMaker, id, Side::Buy, 99990, 10)));
    ASSERT_TRUE(maker.hears(4));
    // It is away while three of its orders fill.
    maker.conn.close();
    const uint64_t before = maker.last;
    ASSERT_TRUE(taker.acked(limit(kTaker, 1, Side::Sell, 99990, 30)));
    ASSERT_TRUE(c.level(0, 1));
    c.kill(0);
    ASSERT_GT(c.promote(1), term);
    ASSERT_TRUE(maker.login(c.port(1, 0)));
    EXPECT_GT(maker.term, term);
    EXPECT_EQ(maker.last, before + 6) << "of three orders, the fill and the status it missed";
    ASSERT_TRUE(maker.acked(limit(kMaker, 9, Side::Buy, 99980, 1)));
    ASSERT_TRUE(maker.hears(9));
    EXPECT_EQ(maker.seqs, oneTo(maker.last)) << "a gap or a repeat";
}

TEST(ClientResendAfterFailoverTest, AnUnansweredOrderIsFoundOrSentAgainNeverBoth) {
    Cluster c(9);
    for (int i = 0; i < 3; ++i) ASSERT_NO_FATAL_FAILURE(c.start(i));
    const uint64_t term = c.promote(0);
    Client client(kMaker);
    ASSERT_TRUE(client.login(c.port(0, 0)));
    ASSERT_TRUE(client.acked(limit(kMaker, 1, Side::Buy, 99990, 10)));
    ASSERT_TRUE(client.hears(1));
    ASSERT_TRUE(c.level(0, 1) && c.level(0, 2));

    // Order 2 is committed; its answer never reaches the client.
    const long long had = c.view(1, "durableIndex");
    client.send(limit(kMaker, 2, Side::Buy, 99980, 10));
    ASSERT_TRUE(until([&] { return c.view(1, "durableIndex") > had; }));
    ASSERT_TRUE(c.level(0, 1));
    client.conn.close();

    // Order 3 reaches the primary alone.
    c.kill(1);
    c.kill(2);
    Client again(kMaker);
    again.last = client.last;
    again.named = client.named;
    ASSERT_TRUE(again.login(c.port(0, 0)));
    EXPECT_EQ(again.term, term) << "the same primary: what it does not name may yet come";
    const long long alone = c.view(0, "durableIndex");
    again.send(limit(kMaker, 3, Side::Buy, 99970, 10));
    ASSERT_TRUE(until([&] { return c.view(0, "durableIndex") > alone; }));
    EXPECT_EQ(c.added(0, kMaker, 3), 1) << "the old primary has it, and nobody else";
    c.kill(0);
    again.conn.close();

    ASSERT_NO_FATAL_FAILURE(c.start(1));
    ASSERT_NO_FATAL_FAILURE(c.start(2));
    ASSERT_GT(c.promote(1), term);
    ASSERT_TRUE(again.login(c.port(1, 0)));
    ASSERT_GT(again.term, term);
    EXPECT_TRUE(again.named.count(2)) << "committed, so its report says so";
    ASSERT_FALSE(again.named.count(3)) << "never committed, so nothing names it";
    ASSERT_TRUE(again.acked(limit(kMaker, 3, Side::Buy, 99970, 10)));
    ASSERT_TRUE(again.hears(3));

    // The old primary comes back and must give up its own order 3.
    ASSERT_NO_FATAL_FAILURE(c.start(0));
    ASSERT_TRUE(c.level(1, 0));
    for (const int i : {0, 1}) {
        c.kill(i);
        for (const OrderId id : {1, 2, 3}) EXPECT_EQ(c.added(i, kMaker, id), 1) << "node " << i << ", order " << id;
    }
    EXPECT_EQ(again.last, 3u);
}
