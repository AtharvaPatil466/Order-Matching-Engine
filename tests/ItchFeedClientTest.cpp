// ItchFeedClientTest — the test-side ITCH subscriber (tests/ItchFeedClient.h)
// against the existing library, before any binary uses it.
//
// OrderEngineItchFeedTest trusts this client to say whether the binary's feed
// is right, so the client is checked first against what is already tested: an
// ItchMarketDataFeed on a live engine book, with and without lost datagrams
// recovered from an ItchRetransmissionService. The subscriber rules the
// library cannot be made to exercise on demand (the resync marker, start of
// messages, 'H', drift, a foreign session) are driven from hand-built frames
// on a real MoldUDP64 publisher.

#include "ItchFeedClient.h"

#include "ItchMarketDataFeed.h"
#include "ItchRetransmissionService.h"
#include "ItchUdpTransport.h"
#include "MatchingEngine.h"
#include "MoldPacketJournal.h"

#include <gtest/gtest.h>

#include <map>
#include <string>

using namespace OrderMatcher;
using OrderMatcher::testing::ItchFeedClient;

namespace {

constexpr int kWaitMs = 5000;

// The engine's displayed book as price -> shares, the shape the client keeps.
std::map<Price, Quantity> engineDepth(MatchingEngine& engine, SymbolId sym, Side side) {
    const MarketDataSnapshot snap = engine.getSnapshot(sym, MarketDataSnapshot::MAX_DEPTH);
    std::map<Price, Quantity> out;
    const PriceLevel* levels = side == Side::Buy ? snap.bids : snap.asks;
    const size_t count = side == Side::Buy ? snap.bidCount : snap.askCount;
    for (size_t i = 0; i < count; ++i) out[levels[i].price] = levels[i].totalQuantity;
    return out;
}

bool sameBook(const ItchFeedClient& client, MatchingEngine& engine, SymbolId sym) {
    return client.depth(sym, Side::Buy) == engineDepth(engine, sym, Side::Buy) &&
           client.depth(sym, Side::Sell) == engineDepth(engine, sym, Side::Sell);
}

// Rests, a partial fill, a full fill, a cancel and an iceberg whose slice is
// consumed and refreshed: every message type the client applies.
void trade(MatchingEngine& engine, SymbolId sym) {
    engine.submitOrder(sym, 1, 1, Side::Buy, 1000, 50, OrderType::Limit);
    engine.submitOrder(sym, 2, 1, Side::Buy, 999, 30, OrderType::Limit);
    engine.submitOrder(sym, 3, 1, Side::Sell, 1005, 40, OrderType::Limit);
    engine.submitOrder(sym, 4, 2, Side::Sell, 1000, 20, OrderType::Limit);   // partial fill of 1
    engine.submitOrder(sym, 5, 1, Side::Sell, 1004, 100, OrderType::Iceberg, 0, 10);
    engine.submitOrder(sym, 6, 2, Side::Buy, 1004, 15, OrderType::Limit);    // a slice, a refresh, 5 more
    engine.cancelOrder(sym, 2);
    engine.submitOrder(sym, 7, 2, Side::Buy, 998, 25, OrderType::Limit);
    engine.submitOrder(sym, 8, 2, Side::Sell, 1000, 30, OrderType::Limit);   // fills the rest of 1
}

// A MoldUDP64 publisher of hand-built ITCH frames, journaled like
// ItchMarketDataFeed journals, one message per datagram. A symbol's stock
// locate is its id + 1; the venue's own 'S' events carry locate 0.
class HandFeed {
public:
    HandFeed(const std::string& session, uint16_t port) : udp_(session) {
        started_ = udp_.start("127.0.0.1", port);
    }
    bool started() const { return started_; }

    void add(SymbolId sym, OrderId id, Side side, Quantity qty, Price px) {
        uint8_t b[ITCH_SIZE_ADD_ORDER];
        send(b, encodeAddOrder(b, loc(sym), 0, 0, id, side, qty, sym, px));
    }
    void executed(SymbolId sym, OrderId id, Quantity qty) {
        uint8_t b[ITCH_SIZE_ORDER_EXECUTED];
        send(b, encodeOrderExecuted(b, loc(sym), 0, 0, id, qty, 1));
    }
    void del(SymbolId sym, OrderId id) {
        uint8_t b[ITCH_SIZE_ORDER_DELETE];
        send(b, encodeOrderDelete(b, loc(sym), 0, 0, id));
    }
    void venue(char code) {
        uint8_t b[ITCH_SIZE_SYSTEM_EVENT];
        send(b, encodeSystemEvent(b, 0, 0, 0, code));
    }
    void resync(SymbolId sym) {
        uint8_t b[ITCH_SIZE_SYSTEM_EVENT];
        send(b, encodeSystemEvent(b, loc(sym), 0, 0, ITCH_SE_RESYNC));
    }
    void tradingAction(SymbolId sym, char state) {
        uint8_t b[ITCH_SIZE_TRADING_ACTION];
        send(b, encodeTradingAction(b, loc(sym), 0, 0, sym, state));
    }
    static uint16_t loc(SymbolId sym) { return static_cast<uint16_t>(sym + 1); }
    uint64_t next() const { return udp_.nextSequence(); }
    MoldPacketJournal& journal() { return journal_; }

private:
    void send(const uint8_t* b, size_t n) {
        const uint64_t seq = udp_.publish(b, static_cast<uint16_t>(n));
        journal_.record(seq, b, static_cast<uint16_t>(n));
        udp_.flush();
    }
    ItchUdpPublisher udp_;
    MoldPacketJournal journal_{4096};
    bool started_ = false;
};

bool caughtUp(const ItchFeedClient& client, uint64_t next) {
    return ItchFeedClient::waitUntil([&] { return client.nextExpected() == next; }, kWaitMs);
}

}  // namespace

TEST(ItchFeedClientTest, RebuildsTheLibraryFeedsBook) {
    ItchFeedClient client("LIB1");
    ASSERT_TRUE(client.start());

    MatchingEngine engine;
    engine.addSymbol(7);
    engine.start();
    ItchMarketDataFeed feed(*engine.getOrderBook(7), "LIB1");
    ASSERT_TRUE(feed.start("127.0.0.1", client.port()));
    engine.getOrderBook(7)->setEventListener(&feed);

    trade(engine, 7);

    ASSERT_TRUE(caughtUp(client, feed.framesJournaled() + 1));
    EXPECT_TRUE(sameBook(client, engine, 7));
    EXPECT_FALSE(client.depth(7, Side::Sell).empty());
    EXPECT_EQ(client.error(), "");
    engine.getOrderBook(7)->setEventListener(nullptr);
}

TEST(ItchFeedClientTest, RecoversDroppedDatagramsFromTheRetransmissionService) {
    ItchFeedClient client("LIB2");
    client.dropSequences({2, 3, 6});
    ASSERT_TRUE(client.start());

    MatchingEngine engine;
    engine.addSymbol(3);
    engine.start();
    ItchMarketDataFeed feed(*engine.getOrderBook(3), "LIB2");
    ASSERT_TRUE(feed.start("127.0.0.1", client.port()));
    engine.getOrderBook(3)->setEventListener(&feed);
    ItchRetransmissionService svc(feed.journal(), "LIB2");
    ASSERT_TRUE(svc.start(0));
    client.setRetransmitPort(svc.boundPort());

    trade(engine, 3);

    ASSERT_GT(feed.framesJournaled(), 6u);
    ASSERT_TRUE(caughtUp(client, feed.framesJournaled() + 1)) << client.error();
    EXPECT_TRUE(sameBook(client, engine, 3));
    EXPECT_EQ(client.dropped(), 3u);
    EXPECT_EQ(client.recoveredMessages(), 3u);
    EXPECT_EQ(client.error(), "");
    engine.getOrderBook(3)->setEventListener(nullptr);
}

TEST(ItchFeedClientTest, WithoutRetransmissionAHoleStaysOpenAndNothingPastItApplies) {
    ItchFeedClient client("HAND");
    client.dropSequences({2});
    ASSERT_TRUE(client.start());
    HandFeed feed("HAND", client.port());
    ASSERT_TRUE(feed.started());

    feed.add(1, 10, Side::Buy, 5, 100);
    feed.add(1, 11, Side::Buy, 5, 101);   // lost
    feed.executed(1, 11, 2);              // cannot apply before 11's 'A'

    ASSERT_TRUE(ItchFeedClient::waitUntil([&] { return client.datagramSequences().size() == 3; },
                                          kWaitMs));
    EXPECT_EQ(client.nextExpected(), 2u);
    EXPECT_EQ(client.liveOrders(1), 1u);
    EXPECT_EQ(client.error(), "");
}

TEST(ItchFeedClientTest, ResyncMarkerClearsOnlyThatSymbolsBook) {
    ItchFeedClient client("HAND");
    ASSERT_TRUE(client.start());
    HandFeed feed("HAND", client.port());
    ASSERT_TRUE(feed.started());

    feed.add(1, 10, Side::Buy, 5, 100);
    feed.add(1, 11, Side::Sell, 7, 105);
    feed.add(2, 20, Side::Buy, 9, 200);
    feed.resync(1);
    feed.del(1, 10);                      // the publisher's 'D' per announced order
    feed.add(1, 12, Side::Buy, 3, 99);    // then the displayed book

    ASSERT_TRUE(caughtUp(client, feed.next()));
    EXPECT_EQ(client.depth(1, Side::Buy), (std::map<Price, Quantity>{{99, 3}}));
    EXPECT_TRUE(client.depth(1, Side::Sell).empty());
    EXPECT_EQ(client.depth(2, Side::Buy), (std::map<Price, Quantity>{{200, 9}}));
    EXPECT_EQ(client.resyncs(), 1u);
    EXPECT_EQ(client.error(), "");
}

TEST(ItchFeedClientTest, StartOfMessagesClearsEveryBook) {
    ItchFeedClient client("HAND");
    ASSERT_TRUE(client.start());
    HandFeed feed("HAND", client.port());
    ASSERT_TRUE(feed.started());

    feed.add(1, 10, Side::Buy, 5, 100);
    feed.add(2, 20, Side::Buy, 9, 200);
    feed.venue(ITCH_SE_START_OF_MESSAGES);
    feed.add(2, 21, Side::Sell, 4, 210);

    ASSERT_TRUE(caughtUp(client, feed.next()));
    EXPECT_EQ(client.liveOrders(1), 0u);
    EXPECT_EQ(client.liveOrders(2), 1u);
    EXPECT_EQ(client.depth(2, Side::Sell), (std::map<Price, Quantity>{{210, 4}}));
    EXPECT_EQ(client.systemEvents(), (std::vector<char>{ITCH_SE_START_OF_MESSAGES}));
}

TEST(ItchFeedClientTest, TracksEachSymbolsTradingState) {
    ItchFeedClient client("HAND");
    ASSERT_TRUE(client.start());
    HandFeed feed("HAND", client.port());
    ASSERT_TRUE(feed.started());

    feed.tradingAction(1, ITCH_TRADING_STATE_HALTED);
    feed.tradingAction(2, ITCH_TRADING_STATE_QUOTATION_ONLY);
    feed.tradingAction(1, ITCH_TRADING_STATE_TRADING);

    ASSERT_TRUE(caughtUp(client, feed.next()));
    EXPECT_EQ(client.tradingStates(1),
              (std::vector<char>{ITCH_TRADING_STATE_HALTED, ITCH_TRADING_STATE_TRADING}));
    EXPECT_EQ(client.tradingStates(2), (std::vector<char>{ITCH_TRADING_STATE_QUOTATION_ONLY}));
}

TEST(ItchFeedClientTest, ReportsDriftRatherThanGuessing) {
    ItchFeedClient client("HAND");
    ASSERT_TRUE(client.start());
    HandFeed feed("HAND", client.port());
    ASSERT_TRUE(feed.started());

    feed.add(1, 10, Side::Buy, 5, 100);
    feed.executed(1, 10, 6);   // more than it displays

    ASSERT_TRUE(caughtUp(client, feed.next()));
    EXPECT_NE(client.error().find("exceeds displayed shares"), std::string::npos) << client.error();
}

TEST(ItchFeedClientTest, AnotherSessionIsNotApplied) {
    ItchFeedClient client("MINE");
    ASSERT_TRUE(client.start());
    HandFeed other("OTHER", client.port());
    ASSERT_TRUE(other.started());
    HandFeed mine("MINE", client.port());
    ASSERT_TRUE(mine.started());

    other.add(1, 10, Side::Buy, 5, 100);
    mine.add(1, 11, Side::Buy, 6, 101);

    ASSERT_TRUE(caughtUp(client, mine.next()));
    EXPECT_EQ(client.depth(1, Side::Buy), (std::map<Price, Quantity>{{101, 6}}));
    EXPECT_EQ(client.datagramSequences(), (std::vector<uint64_t>{1}));
}

// Rule 13.12, the subscriber's half.
TEST(ItchFeedClientTest, ALaterTermsSessionReplacesTheBookAndAnEarlierOneIsIgnored) {
    ItchFeedClient client("V");
    std::vector<uint64_t> terms;   // written before start() or under the client's lock
    client.followTerms([&](uint64_t term) { terms.push_back(term); return uint16_t{0}; });
    ASSERT_TRUE(client.start());
    HandFeed first("V000009", client.port()), second("V000010", client.port());
    ASSERT_TRUE(first.started() && second.started());
    first.add(0, 1, Side::Buy, 10, 1000);
    first.add(0, 2, Side::Buy, 10, 1001);
    ASSERT_TRUE(ItchFeedClient::waitUntil([&] { return client.liveOrders(0) == 2; }, kWaitMs));
    second.add(0, 3, Side::Buy, 5, 990);
    ASSERT_TRUE(ItchFeedClient::waitUntil([&] { return client.session() == "V000010"; }, kWaitMs));
    // The replaced primary's next message is one the new session would take as its own.
    first.add(0, 4, Side::Buy, 10, 1002);
    second.add(0, 5, Side::Buy, 5, 991);
    ASSERT_TRUE(ItchFeedClient::waitUntil([&] { return client.nextExpected() == 3; }, kWaitMs));
    EXPECT_EQ(client.depth(0, Side::Buy), (std::map<Price, Quantity>{{990, 5}, {991, 5}}));
    EXPECT_EQ(client.sessionsTaken(), 2u);
    EXPECT_EQ(client.error(), "");
    client.stop();
    EXPECT_EQ(terms, (std::vector<uint64_t>{9, 10}));
}

TEST(ItchFeedClientTest, ALostRangeLeavesEveryBookStaleUntilItsResync) {
    ItchFeedClient client("HAND");
    client.dropSequences({3});
    ASSERT_TRUE(client.start());
    HandFeed feed("HAND", client.port());
    ASSERT_TRUE(feed.started());
    // The service holds the journal from sequence 4 on: 3 is gone (Rule 13.7:
    // the held part of a range, then End of Session).
    MoldPacketJournal later(16);
    ItchRetransmissionService svc(later, "HAND");
    ASSERT_TRUE(svc.start(0));
    client.setRetransmitPort(svc.boundPort());

    feed.add(1, 10, Side::Buy, 5, 100);    // 1
    feed.add(2, 20, Side::Buy, 9, 200);    // 2
    feed.add(1, 11, Side::Buy, 4, 101);    // 3: lost for good
    uint8_t b[ITCH_SIZE_ORDER_EXECUTED];
    later.record(4, b, static_cast<uint16_t>(encodeOrderExecuted(b, 2, 0, 0, 11, 1, 1)));
    feed.executed(1, 11, 1);               // 4: about an order this client never saw

    // The client steps over 3 and applies nothing to a book until its resync.
    ASSERT_TRUE(caughtUp(client, feed.next()));
    EXPECT_EQ(client.lostMessages(), 1u);
    EXPECT_NE(client.error().find("no resync since for symbol(s) 1 2"), std::string::npos)
        << client.error();

    feed.resync(1);                        // symbol 1's book, as it now stands
    feed.add(1, 10, Side::Buy, 5, 100);
    feed.add(1, 11, Side::Buy, 3, 101);
    ASSERT_TRUE(caughtUp(client, feed.next()));
    EXPECT_EQ(client.depth(1, Side::Buy), (std::map<Price, Quantity>{{100, 5}, {101, 3}}));
    EXPECT_NE(client.error().find("symbol(s) 2"), std::string::npos) << client.error();

    feed.venue(ITCH_SE_START_OF_MESSAGES); // a new engine life supersedes every loss
    ASSERT_TRUE(caughtUp(client, feed.next()));
    EXPECT_EQ(client.error(), "");
}

TEST(ItchFeedClientTest, ABookMessageAtTheVenueLocateIsAnError) {
    ItchFeedClient client("HAND");
    ASSERT_TRUE(client.start());
    HandFeed feed("HAND", client.port());
    ASSERT_TRUE(feed.started());
    uint8_t b[ITCH_SIZE_ADD_ORDER];
    // Bypass HandFeed's locate mapping: an 'A' at locate 0.
    ItchUdpPublisher raw("HAND");
    ASSERT_TRUE(raw.start("127.0.0.1", client.port()));
    raw.publish(b, static_cast<uint16_t>(encodeAddOrder(b, 0, 0, 0, 1, Side::Buy, 1, 0, 1)));
    raw.flush();

    ASSERT_TRUE(ItchFeedClient::waitUntil([&] { return !client.error().empty(); }, kWaitMs));
    EXPECT_NE(client.error().find("stock locate 0"), std::string::npos) << client.error();
}
