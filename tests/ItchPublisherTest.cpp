// ItchPublisherTest — exercises the ITCH 5.0 binary market-data codec
// plus the EventListener-driven publisher that turns engine events
// into wire frames.
//
// Coverage:
//   Codec layer
//     1. 48-bit big-endian timestamp roundtrip (ITCH-specific encoding)
//     2. Add Order layout (byte-level field positions)
//     3. Order Executed layout
//     4. Order Delete layout
//     5. System Event layout
//
//   Publisher layer
//     6. A resting order emits 'A'; an order that never displays emits nothing
//     7. Resting order trade emits 'E' (the maker side)
//     8. Aggressor that fully filled on entry emits NO 'E' (was never on book)
//     9. Cancel emits 'D'
//    10. Full-fill emits 'E' followed by 'D'
//    11. MultiplexListener fan-out: ITCH and another listener on one book
//    12. System event manual emission

#include "ItchBookReplay.h"
#include "ItchProtocol.h"
#include "ItchPublisher.h"
#include "MatchingEngine.h"
#include "MultiplexListener.h"
#include "WireBytes.h"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <map>
#include <string>
#include <vector>

using namespace OrderMatcher;

static int tests_passed = 0;
static int tests_failed = 0;

#define TEST(name)                                                        \
    std::cout << "  " << #name << "... " << std::flush;                   \
    try
#define END                                                               \
    catch (const std::exception& e) {                                     \
        std::cout << "FAIL: " << e.what() << "\n";                        \
        ++tests_failed;                                                   \
        return;                                                           \
    }                                                                     \
    std::cout << "ok\n";                                                  \
    ++tests_passed;

#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            throw std::runtime_error("CHECK failed: " #cond);             \
        }                                                                 \
    } while (0)

// ─── Codec tests ────────────────────────────────────────────────────────────

void test_U48BERoundtrip() {
    TEST(U48BERoundtrip) {
        // 48-bit timestamps span up to 281 trillion ns ≈ 78 hours.
        // Pick values that exercise each byte position.
        uint8_t buf[6];
        writeU48BE(buf, 0x0102030405060708ULL);  // high 2 bytes discarded
        // Expected: low 6 bytes (0x03..0x08) in BE order.
        CHECK(buf[0] == 0x03);
        CHECK(buf[1] == 0x04);
        CHECK(buf[2] == 0x05);
        CHECK(buf[3] == 0x06);
        CHECK(buf[4] == 0x07);
        CHECK(buf[5] == 0x08);
        CHECK(readU48BE(buf) == 0x030405060708ULL);

        // Zero is the natural session start; pin its layout too.
        std::memset(buf, 0xAA, sizeof(buf));
        writeU48BE(buf, 0);
        for (int i = 0; i < 6; ++i) CHECK(buf[i] == 0);
    } END
}

void test_AddOrderLayout() {
    TEST(AddOrderLayout) {
        uint8_t buf[ITCH_SIZE_ADD_ORDER];
        size_t n = encodeAddOrder(buf, /*locate=*/7, /*tracking=*/42,
                                  /*ts=*/0x000010203040ULL,
                                  /*ref=*/0xDEADBEEFCAFEBABEULL,
                                  Side::Sell, /*shares=*/100,
                                  /*stock=*/42, /*price=*/2000000);
        CHECK(n == ITCH_SIZE_ADD_ORDER);
        CHECK(buf[0] == 'A');
        CHECK(readU16BE(buf + 1) == 7);
        CHECK(readU16BE(buf + 3) == 42);
        CHECK(readU48BE(buf + 5) == 0x000010203040ULL);
        CHECK(readU64BE(buf + 11) == 0xDEADBEEFCAFEBABEULL);
        CHECK(buf[19] == 'S');
        CHECK(readU32BE(buf + 20) == 100);
        // Stock slot is ASCII "42" left-justified.
        CHECK(buf[24] == '4' && buf[25] == '2' && buf[26] == ' ');
        CHECK(readU32BE(buf + 32) == 2000000);
    } END
}

void test_OrderExecutedLayout() {
    TEST(OrderExecutedLayout) {
        uint8_t buf[ITCH_SIZE_ORDER_EXECUTED];
        size_t n = encodeOrderExecuted(buf, 1, 2, 0x000000001234ULL,
                                       0xABCDEFULL, 50, 0x9999ULL);
        CHECK(n == ITCH_SIZE_ORDER_EXECUTED);
        CHECK(buf[0] == 'E');
        CHECK(readU16BE(buf + 1) == 1);
        CHECK(readU48BE(buf + 5) == 0x000000001234ULL);
        CHECK(readU64BE(buf + 11) == 0xABCDEFULL);
        CHECK(readU32BE(buf + 19) == 50);
        CHECK(readU64BE(buf + 23) == 0x9999ULL);
    } END
}

void test_OrderDeleteLayout() {
    TEST(OrderDeleteLayout) {
        uint8_t buf[ITCH_SIZE_ORDER_DELETE];
        size_t n = encodeOrderDelete(buf, 5, 6, 0x000000007777ULL, 0x1111ULL);
        CHECK(n == ITCH_SIZE_ORDER_DELETE);
        CHECK(buf[0] == 'D');
        CHECK(readU64BE(buf + 11) == 0x1111ULL);
    } END
}

void test_SystemEventLayout() {
    TEST(SystemEventLayout) {
        uint8_t buf[ITCH_SIZE_SYSTEM_EVENT];
        size_t n = encodeSystemEvent(buf, 0, 0, 0x000000000001ULL,
                                     ITCH_SE_START_OF_MARKET);
        CHECK(n == ITCH_SIZE_SYSTEM_EVENT);
        CHECK(buf[0] == 'S');
        CHECK(buf[11] == 'Q');  // 'Q' = Start of Market
    } END
}

// ─── Publisher tests ────────────────────────────────────────────────────────

void test_PublisherEmitsAddOnResting() {
    TEST(PublisherEmitsAddOnResting) {
        MatchingEngine engine;
        engine.addSymbol(7);
        engine.start();

        auto* book = engine.getOrderBook(7);
        CHECK(book != nullptr);

        std::string sent;
        ItchPublisher pub(*book, [&](std::string_view b) { sent.append(b); });
        pub.setClock([] { return uint64_t{0x000000000005ULL}; });
        book->setEventListener(&pub);

        auto r = engine.submitOrder(7, /*id=*/100, /*pid=*/1,
                                    Side::Buy, /*price=*/1000,
                                    /*qty=*/50, OrderType::Limit);
        CHECK(r.isAccepted());

        CHECK(pub.addsEmitted() == 1);
        CHECK(pub.liveOrderCount() == 1);
        CHECK(sent.size() == ITCH_SIZE_ADD_ORDER);

        const auto* resp = reinterpret_cast<const uint8_t*>(sent.data());
        CHECK(resp[0] == ITCH_MT_ADD_ORDER);
        CHECK(readU48BE(resp + 5) == 0x5ULL);
        CHECK(readU64BE(resp + 11) == 100ULL);
        CHECK(resp[19] == 'B');
        CHECK(readU32BE(resp + 20) == 50);
        CHECK(readU32BE(resp + 32) == 1000);
    } END
}

void test_PublisherSuppressesNeverDisplayedIOC() {
    TEST(PublisherSuppressesNeverDisplayedIOC) {
        // An IOC that fully fills on entry never rests, so it is never
        // displayed and produces NOTHING on the order-level feed.
        //
        // This test previously asserted the opposite (A → E → D for the
        // transient aggressor), because the publisher drove 'A' off
        // onOrderUpdate(Accepted) — which fires before matching, for every
        // order, including hidden ones. That was the same defect that leaked
        // hidden orders and iceberg reserve size onto the public feed, so the
        // transient lifecycle went away with it. Publishing 'A' for an order
        // that never joined the displayed book also advertised its full
        // incoming size, which is exactly what a venue must not reveal.
        //
        // The trade itself is still reported to the market through the
        // resting maker's 'E'. What is gone is the fiction that the
        // aggressor was ever on the book.
        MatchingEngine engine;
        engine.addSymbol(7);
        engine.start();

        // Seed resting sell BEFORE the publisher is installed, so the
        // publisher doesn't see the maker's own 'A'. Use a DIFFERENT
        // participant for the IOC to avoid self-match prevention,
        // which would short-circuit matching and never fire onTrade.
        auto seed = engine.submitOrder(7, 200, /*pid=*/1, Side::Sell, 1000, 30,
                                        OrderType::Limit);
        CHECK(seed.isAccepted());

        auto* book = engine.getOrderBook(7);
        std::string sent;
        ItchPublisher pub(*book, [&](std::string_view b) { sent.append(b); });
        book->setEventListener(&pub);

        auto r = engine.submitOrder(7, 201, /*pid=*/2, Side::Buy, 1000, 30,
                                     OrderType::IOC);
        CHECK(r.isAccepted());

        // Aggressor 201 never rested, so it was never announced — and an
        // order the feed never announced generates no 'E' or 'D' either.
        CHECK(pub.addsEmitted() == 0
              && "an order that never displayed must not emit 'A'");
        CHECK(pub.executedEmitted() == 0
              && "no 'E' for an order the feed never announced");
        CHECK(pub.deletesEmitted() == 0
              && "no 'D' for an order the feed never announced");
        // The maker (200) was placed before the publisher attached, so the
        // publisher has no record of it either — hence total silence here.
        // With the maker announced, its 'E' would carry the trade; see
        // test_PublisherEmitsExecutedOnMakerFill.
        CHECK(sent.empty());
    } END
}

void test_PublisherEmitsExecutedOnMakerFill() {
    TEST(PublisherEmitsExecutedOnMakerFill) {
        MatchingEngine engine;
        engine.addSymbol(7);
        engine.start();

        auto* book = engine.getOrderBook(7);
        std::string sent;
        ItchPublisher pub(*book, [&](std::string_view b) { sent.append(b); });
        book->setEventListener(&pub);

        // Resting sell via the engine — the publisher is installed,
        // so this fires 'A' and records the order as live.
        auto seed = engine.submitOrder(7, 300, 1, Side::Sell, 1000, 50,
                                        OrderType::Limit);
        CHECK(seed.isAccepted());
        CHECK(pub.addsEmitted() == 1);
        sent.clear();

        // Aggressive buy of 20 — matches the resting sell and fully fills on
        // entry, so it never displays. Only the maker (300), announced by its
        // earlier 'A', is on the feed: one 'E' against it, and no 'D' because
        // it still has 30 leaves. That single 'E' is how the market learns
        // the trade happened.
        auto agg = engine.submitOrder(7, 301, 2, Side::Buy, 1000, 20,
                                       OrderType::Limit);
        CHECK(agg.isAccepted());

        CHECK(pub.executedEmitted() == 1
              && "only the displayed maker (300) emits 'E'");
        CHECK(pub.deletesEmitted() == 0
              && "maker still has 30 leaves; aggressor was never announced");
        // Wire stream after the buy is exactly one 'E' for the maker.
        CHECK(sent.size() == ITCH_SIZE_ORDER_EXECUTED);
        const auto* p = reinterpret_cast<const uint8_t*>(sent.data());
        CHECK(p[0] == ITCH_MT_ORDER_EXECUTED);
        CHECK(readU64BE(p + 11) == 300ULL);
        CHECK(readU32BE(p + 19) == 20);
    } END
}

// MD-6 (price). An 'E' carries no price: a subscriber books the execution at
// the price the order was announced with. In a continuous match the maker
// trades at its own price, so that holds; at an auction uncross every order
// fills at the clearing price, and the feed announced each side's own limit.
// A fill away from the announced price must go out as 'C' with the price.
void test_PublisherReportsCrossExecutionPrice() {
    TEST(PublisherReportsCrossExecutionPrice) {
        MatchingEngine engine;
        engine.addSymbol(7);
        engine.start();
        auto* book = engine.getOrderBook(7);

        std::string sent;
        ItchPublisher pub(*book, [&](std::string_view b) { sent.append(b); });
        struct TradeTap : EventListener {
            EventListener* next;
            std::vector<Price> prices;
            explicit TradeTap(EventListener* n) : next(n) {}
            void onTrade(const Trade& t) override { prices.push_back(t.price); next->onTrade(t); }
            void onOrderUpdate(const OrderUpdate& u) override { next->onOrderUpdate(u); }
            void onBookVisible(const BookVisibleUpdate& u) override { next->onBookVisible(u); }
        } tap(&pub);
        book->setEventListener(&tap);

        book->setTradingState(TradingState::PreOpen);
        CHECK(engine.submitOrder(7, 500, 1, Side::Buy, 1010, 100, OrderType::Limit).isAccepted());
        CHECK(engine.submitOrder(7, 501, 2, Side::Sell, 990, 100, OrderType::Limit).isAccepted());
        book->uncross();
        CHECK(tap.prices.size() == 1);
        const Price clearing = tap.prices[0];

        std::map<uint64_t, Price> announced;
        int executions = 0;
        for (size_t off = 0; off < sent.size();) {
            const auto* m = reinterpret_cast<const uint8_t*>(sent.data()) + off;
            const size_t size = testing::itchMessageSize(m[0]);
            CHECK(size != 0);
            const uint64_t ref = readU64BE(m + 11);
            if (m[0] == ITCH_MT_ADD_ORDER) announced[ref] = static_cast<Price>(readU32BE(m + 32));
            if (m[0] == ITCH_MT_ORDER_EXECUTED || m[0] == ITCH_MT_ORDER_EXECUTED_PX) {
                ++executions;
                const Price px = (m[0] == ITCH_MT_ORDER_EXECUTED_PX)
                                     ? static_cast<Price>(readU32BE(m + 32))
                                     : announced.at(ref);
                if (px != clearing)
                    throw std::runtime_error("order " + std::to_string(ref) + " executed at " +
                                             std::to_string(px) + " on the feed; the cross printed at " +
                                             std::to_string(clearing));
            }
            off += size;
        }
        CHECK(executions == 2);
    } END
}

// MD-6 (volume). A subscriber counts volume from printable executions plus
// trade and cross messages. Every uncross fill went out as a printable 'C' on
// BOTH sides, so a 100-share cross counted as 200 shares, and no 'Q' ever
// reported the cross. Now each cross execution is a non-printable 'C' at the
// cross price and the cross itself is exactly one 'Q' with its volume.
void test_UncrossVolumeCountedOnce() {
    TEST(UncrossVolumeCountedOnce) {
        MatchingEngine engine;
        engine.addSymbol(7);
        engine.start();
        auto* book = engine.getOrderBook(7);
        book->setCircuitBreakerThreshold(1e9);

        std::string sent;
        ItchPublisher pub(*book, [&](std::string_view b) { sent.append(b); });
        book->setEventListener(&pub);

        book->setTradingState(TradingState::PreOpen);
        CHECK(engine.submitOrder(7, 600, 1, Side::Buy, 1010, 100, OrderType::Limit).isAccepted());
        CHECK(engine.submitOrder(7, 601, 2, Side::Sell, 990, 60, OrderType::Limit).isAccepted());
        CHECK(engine.submitOrder(7, 602, 3, Side::Sell, 1000, 40, OrderType::Limit).isAccepted());
        book->setTradingState(TradingState::Continuous);  // the opening cross
        const Price clearing = book->getSnapshot().lastTradePrice;

        uint64_t volume = 0;
        int crosses = 0;
        for (size_t off = 0; off < sent.size();) {
            const auto* m = reinterpret_cast<const uint8_t*>(sent.data()) + off;
            const size_t size = testing::itchMessageSize(m[0]);
            CHECK(size != 0);
            switch (m[0]) {
            case ITCH_MT_ORDER_EXECUTED:
                volume += readU32BE(m + 19);
                break;
            case ITCH_MT_ORDER_EXECUTED_PX:
                CHECK(static_cast<Price>(readU32BE(m + 32)) == clearing);
                if (m[31] == 'Y') volume += readU32BE(m + 19);
                break;
            case ITCH_MT_TRADE:
                volume += readU32BE(m + 20);
                break;
            case ITCH_MT_CROSS_TRADE:
                ++crosses;
                volume += readU64BE(m + 11);
                CHECK(static_cast<Price>(readU32BE(m + 27)) == clearing);
                CHECK(m[39] == ITCH_CROSS_TYPE_OPENING);
                break;
            default:
                break;
            }
            off += size;
        }
        if (volume != 100)
            throw std::runtime_error("the feed counted " + std::to_string(volume) +
                                     " shares for a 100-share cross");
        CHECK(crosses == 1);
    } END
}

// MD-8. ITCH carries price and shares in 32 bits. A book that feeds ITCH must
// refuse at admission what the wire cannot carry: the encoder truncated a
// price of 2^32 + 1000 to 1000 and published an order that was not there.
void test_ItchBookRejectsFieldsTheWireCannotCarry() {
    TEST(ItchBookRejectsFieldsTheWireCannotCarry) {
        constexpr Price kWide = Price{1} << 32;
        MatchingEngine engine;
        engine.addSymbol(7);
        engine.addSymbol(8);
        engine.start();
        auto* book = engine.getOrderBook(7);
        book->setCircuitBreakerThreshold(1e9);
        std::string sent;
        ItchPublisher pub(*book, [&](std::string_view b) { sent.append(b); });
        book->setEventListener(&pub);

        auto r = engine.submitOrder(7, 700, 1, Side::Buy, kWide + 1000, 10, OrderType::Limit);
        if (r.isAccepted())
            throw std::runtime_error("a 2^32+1000 price was accepted and published as " +
                                     std::to_string(readU32BE(
                                         reinterpret_cast<const uint8_t*>(sent.data()) + 32)));
        CHECK(r.rejectReason == RejectReason::InvalidPrice);
        r = engine.submitOrder(7, 701, 1, Side::Buy, 1000, Quantity{1} << 32, OrderType::Limit);
        CHECK(!r.isAccepted() && r.rejectReason == RejectReason::InvalidQuantity);
        // A StopLimit rests at its limit price once elected.
        r = engine.submitOrder(7, 702, 1, Side::Buy, 1000, 10, OrderType::StopLimit,
                               /*stopPrice=*/1100, 0, TimeInForce::GTC, 0,
                               /*stopLimitPrice=*/kWide + 5);
        CHECK(!r.isAccepted() && r.rejectReason == RejectReason::InvalidPrice);
        CHECK(sent.empty() && "nothing reached the wire");

        // A replace is an admission too.
        CHECK(engine.submitOrder(7, 703, 1, Side::Buy, 1000, 10, OrderType::Limit).isAccepted());
        RejectReason why = RejectReason::None;
        CHECK(!book->cancelReplace(703, kWide + 1000, 10, why) && why == RejectReason::InvalidPrice);

        // A book with no ITCH publisher keeps its 64-bit range.
        CHECK(engine.submitOrder(8, 800, 1, Side::Buy, kWide + 1000, 10, OrderType::Limit).isAccepted());
    } END
}

// MD-16. ITCH timestamps are nanoseconds since midnight. Without an injected
// clock the publisher stamped steady_clock — time since boot — truncated to 48
// bits, which is no time of day at all.
void test_PublisherDefaultTimestampIsTimeSinceMidnight() {
    TEST(PublisherDefaultTimestampIsTimeSinceMidnight) {
        constexpr uint64_t kDayNs = 86'400'000'000'000ULL;
        MatchingEngine engine;
        engine.addSymbol(7);
        auto* book = engine.getOrderBook(7);
        std::string sent;
        ItchPublisher pub(*book, [&](std::string_view b) { sent.append(b); });

        pub.publishSystemEvent('O');
        const auto wallNs = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());
        const uint64_t stamped = readU48BE(reinterpret_cast<const uint8_t*>(sent.data()) + 5);
        const uint64_t sinceMidnight = wallNs % kDayNs;
        const uint64_t apart = (sinceMidnight + kDayNs - stamped) % kDayNs;  // wraps at midnight
        std::cout << "(stamped " << stamped / 1'000'000'000ULL << " s, UTC time of day "
                  << sinceMidnight / 1'000'000'000ULL << " s) ";
        CHECK(stamped < kDayNs);
        CHECK(apart < 60'000'000'000ULL && "the default timestamp is not the time of day");
    } END
}

void test_PublisherEmitsDeleteOnCancel() {
    TEST(PublisherEmitsDeleteOnCancel) {
        MatchingEngine engine;
        engine.addSymbol(7);
        engine.start();

        auto* book = engine.getOrderBook(7);
        std::string sent;
        ItchPublisher pub(*book, [&](std::string_view b) { sent.append(b); });
        book->setEventListener(&pub);

        auto r = engine.submitOrder(7, 400, 1, Side::Buy, 1000, 25,
                                     OrderType::Limit);
        CHECK(r.isAccepted());
        sent.clear();

        auto c = engine.submitCancel(7, 400);
        CHECK(c.isAccepted());

        CHECK(pub.deletesEmitted() == 1);
        CHECK(pub.liveOrderCount() == 0
              && "publisher's live table must be empty after delete");
        CHECK(sent.size() == ITCH_SIZE_ORDER_DELETE);
        const auto* resp = reinterpret_cast<const uint8_t*>(sent.data());
        CHECK(resp[0] == ITCH_MT_ORDER_DELETE);
        CHECK(readU64BE(resp + 11) == 400ULL);
    } END
}

void test_PublisherEmitsExecutedThenDeleteOnFullFill() {
    TEST(PublisherEmitsExecutedThenDeleteOnFullFill) {
        MatchingEngine engine;
        engine.addSymbol(7);
        engine.start();

        auto* book = engine.getOrderBook(7);
        std::string sent;
        ItchPublisher pub(*book, [&](std::string_view b) { sent.append(b); });
        book->setEventListener(&pub);

        // Resting sell 25 @ 1000.
        engine.submitOrder(7, 500, 1, Side::Sell, 1000, 25, OrderType::Limit);
        CHECK(pub.addsEmitted() == 1);
        sent.clear();

        // Aggressive buy of exactly 25 — fully consumes the maker and fully
        // fills itself, so the aggressor never displays. Only the maker
        // (500) is on the feed: 'E' for its fill, then 'D' as it leaves the
        // book with zero leaves.
        engine.submitOrder(7, 501, 2, Side::Buy, 1000, 25, OrderType::Limit);

        CHECK(pub.executedEmitted() == 1
              && "only the displayed maker emits 'E'");
        CHECK(pub.deletesEmitted() == 1
              && "only the displayed maker emits 'D'");
        CHECK(pub.liveOrderCount() == 0);

        // Wire stream after the aggressor: 'E' (500 fill) then 'D' (500
        // off the book). The E→D order IS pinned — a subscriber that sees
        // the delete first would drop the execution and lose the trade.
        CHECK(sent.size() == ITCH_SIZE_ORDER_EXECUTED + ITCH_SIZE_ORDER_DELETE);
        const auto* p = reinterpret_cast<const uint8_t*>(sent.data());
        CHECK(p[0] == ITCH_MT_ORDER_EXECUTED);
        CHECK(p[ITCH_SIZE_ORDER_EXECUTED] == ITCH_MT_ORDER_DELETE);
    } END
}

void test_StockDirectoryLayout() {
    TEST(StockDirectoryLayout) {
        uint8_t buf[ITCH_SIZE_STOCK_DIRECTORY];
        size_t n = encodeStockDirectory(buf, /*locate=*/7, /*tracking=*/0,
                                         /*ts=*/0x000000001234ULL,
                                         /*stock=*/42, 'Q', 'N', 100,
                                         'N', 'C');
        CHECK(n == ITCH_SIZE_STOCK_DIRECTORY);
        CHECK(buf[0] == 'R');
        CHECK(readU16BE(buf + 1) == 7);
        // Stock at offset 11 — ASCII "42" left-justified.
        CHECK(buf[11] == '4' && buf[12] == '2' && buf[13] == ' ');
        CHECK(buf[19] == 'Q');         // market category
        CHECK(buf[20] == 'N');         // financial status
        CHECK(readU32BE(buf + 21) == 100);  // round lot size
    } END
}

void test_TradingActionLayout() {
    TEST(TradingActionLayout) {
        uint8_t buf[ITCH_SIZE_TRADING_ACTION];
        size_t n = encodeTradingAction(buf, /*locate=*/7, /*tracking=*/0,
                                        /*ts=*/0x010203040506ULL,
                                        /*stock=*/42, 'H', "T1  ");
        CHECK(n == ITCH_SIZE_TRADING_ACTION);
        CHECK(buf[0] == 'H');
        CHECK(buf[19] == 'H');     // trading state = Halted
        CHECK(buf[21] == 'T' && buf[22] == '1');  // reason "T1"
    } END
}

void test_CrossTradeLayout() {
    TEST(CrossTradeLayout) {
        uint8_t buf[ITCH_SIZE_CROSS_TRADE];
        size_t n = encodeCrossTrade(buf, /*locate=*/7, /*tracking=*/0,
                                     /*ts=*/0x000000000001ULL,
                                     /*shares=*/100000ULL, /*stock=*/42,
                                     /*price=*/1500, /*matchNumber=*/0xABCDULL,
                                     ITCH_CROSS_TYPE_OPENING);
        CHECK(n == ITCH_SIZE_CROSS_TRADE);
        CHECK(buf[0] == 'Q');
        CHECK(readU64BE(buf + 11) == 100000ULL);
        CHECK(readU32BE(buf + 27) == 1500);
        CHECK(buf[39] == 'O');  // crossType = opening
    } END
}

void test_PublisherTradingActionReflectsEngineState() {
    TEST(PublisherTradingActionReflectsEngineState) {
        MatchingEngine engine;
        engine.addSymbol(7);
        engine.start();
        auto* book = engine.getOrderBook(7);
        CHECK(book != nullptr);

        std::string sent;
        ItchPublisher pub(*book, [&](std::string_view b) { sent.append(b); });

        // Continuous → emits 'T' (Trading).
        pub.publishTradingAction("    ");
        const auto* p = reinterpret_cast<const uint8_t*>(sent.data());
        CHECK(sent.size() == ITCH_SIZE_TRADING_ACTION);
        CHECK(p[0] == ITCH_MT_TRADING_ACTION);
        CHECK(p[19] == ITCH_TRADING_STATE_TRADING);
        sent.clear();

        // Now halt the book and emit again — should wire 'H'.
        book->setTradingState(TradingState::Halted);
        pub.publishTradingAction("T1  ");
        p = reinterpret_cast<const uint8_t*>(sent.data());
        CHECK(sent.size() == ITCH_SIZE_TRADING_ACTION);
        CHECK(p[19] == ITCH_TRADING_STATE_HALTED);
        CHECK(p[21] == 'T' && p[22] == '1');

        CHECK(pub.tradingActionsEmitted() == 2);
    } END
}

// Behind the gateway the live book can be ahead of what has been delivered, so
// a resync must come from the delivered snapshot, never the book. The snapshot
// here is built by hand and deliberately differs from the live book: the wire
// must match the snapshot.
void test_ResyncFromDeliveredSnapshot() {
    TEST(ResyncFromDeliveredSnapshot) {
        MatchingEngine engine;
        engine.addSymbol(7);
        engine.start();
        auto* book = engine.getOrderBook(7);
        CHECK(book != nullptr);

        std::vector<std::string> frames;
        testing::ItchBookReplay replay;
        ItchPublisher pub(*book, [&](std::string_view b) {
            frames.emplace_back(b);
            replay.feed(b);
        });
        book->setEventListener(&pub);

        CHECK(engine.submitOrder(7, 100, 1, Side::Buy,  1000, 50, OrderType::Limit).isAccepted());
        CHECK(engine.submitOrder(7, 101, 1, Side::Buy,   999, 30, OrderType::Limit).isAccepted());
        CHECK(engine.submitOrder(7, 102, 2, Side::Sell, 1010, 20, OrderType::Limit).isAccepted());
        CHECK(frames.size() == 3);
        frames.clear();

        // Not the live book: 100 and 102 gone, 101 smaller, two orders the
        // book never saw, and a state the book is not in.
        BookSnapshotEvent snap;
        snap.symbolId = 7;
        snap.state    = TradingState::Halted;
        snap.orders   = {{200, Side::Buy, 1001, 40},
                         {101, Side::Buy,  999, 25},
                         {201, Side::Sell, 1012, 15}};
        pub.onBookSnapshot(snap);

        // 'S' resync, a 'D' per announced order, 'H' with the snapshot's
        // state, then an 'A' per entry in the snapshot's order.
        CHECK(frames.size() == 1 + 3 + 1 + 3);
        auto at = [&](size_t i) { return reinterpret_cast<const uint8_t*>(frames[i].data()); };
        CHECK(at(0)[0] == ITCH_MT_SYSTEM_EVENT && at(0)[11] == ITCH_SE_RESYNC);
        CHECK(at(4)[0] == ITCH_MT_TRADING_ACTION && at(4)[19] == ITCH_TRADING_STATE_HALTED);
        std::vector<uint64_t> deleted;
        for (size_t i = 1; i < 4; ++i) {
            CHECK(at(i)[0] == ITCH_MT_ORDER_DELETE);
            deleted.push_back(readU64BE(at(i) + 11));
        }
        std::sort(deleted.begin(), deleted.end());
        CHECK((deleted == std::vector<uint64_t>{100, 101, 102}));
        for (size_t k = 0; k < snap.orders.size(); ++k) {
            const uint8_t* a = at(5 + k);
            const auto& e = snap.orders[k];
            CHECK(a[0] == ITCH_MT_ADD_ORDER);
            CHECK(readU64BE(a + 11) == e.orderId);
            CHECK(a[19] == (e.side == Side::Buy ? 'B' : 'S'));
            CHECK(readU32BE(a + 20) == e.displayed);
            CHECK(readU32BE(a + 32) == static_cast<uint32_t>(e.price));
        }

        // A subscriber that applied everything holds the snapshot's book.
        CHECK(replay.liveCount() == 3);
        CHECK((replay.depth(Side::Buy) == std::map<Price, Quantity>{{999, 25}, {1001, 40}}));
        CHECK((replay.depth(Side::Sell) == std::map<Price, Quantity>{{1012, 15}}));
        CHECK(pub.liveOrderCount() == 3);
        CHECK(pub.resyncsEmitted() == 1);
    } END
}

// 'H' carries the state the event names, not the book's state at publish
// time (behind the gateway the book may already be in a later state).
void test_TradingStateEventPublishesH() {
    TEST(TradingStateEventPublishesH) {
        MatchingEngine engine;
        engine.addSymbol(7);
        engine.start();
        auto* book = engine.getOrderBook(7);
        CHECK(book != nullptr);
        CHECK(book->getTradingState() == TradingState::Continuous);

        std::vector<std::string> frames;
        ItchPublisher pub(*book, [&](std::string_view b) { frames.emplace_back(b); });

        pub.onTradingState({7, TradingState::Continuous, TradingState::Halted, 0});
        pub.onTradingState({7, TradingState::Halted, TradingState::AuctionOpen, 0});
        CHECK(frames.size() == 2);
        const auto* h0 = reinterpret_cast<const uint8_t*>(frames[0].data());
        const auto* h1 = reinterpret_cast<const uint8_t*>(frames[1].data());
        CHECK(h0[0] == ITCH_MT_TRADING_ACTION && h0[19] == ITCH_TRADING_STATE_HALTED);
        CHECK(h1[0] == ITCH_MT_TRADING_ACTION && h1[19] == ITCH_TRADING_STATE_QUOTATION_ONLY);
        CHECK(readU16BE(h0 + 1) == 8);  // stock locate = symbol id + 1 (0 is system-wide)
        CHECK(pub.tradingActionsEmitted() == 2);
    } END
}

void test_PublisherStockDirectoryUsesBookSymbol() {
    TEST(PublisherStockDirectoryUsesBookSymbol) {
        MatchingEngine engine;
        engine.addSymbol(123);
        engine.start();
        auto* book = engine.getOrderBook(123);

        std::string sent;
        ItchPublisher pub(*book, [&](std::string_view b) { sent.append(b); });
        pub.publishStockDirectory();

        CHECK(pub.directoriesEmitted() == 1);
        CHECK(sent.size() == ITCH_SIZE_STOCK_DIRECTORY);
        const auto* p = reinterpret_cast<const uint8_t*>(sent.data());
        CHECK(p[0] == ITCH_MT_STOCK_DIRECTORY);
        // Locate code = symbol + 1.
        CHECK(readU16BE(p + 1) == 124);   // locate = symbol + 1; 0 is system-wide
        // Stock ASCII at offset 11 = "123"
        CHECK(p[11] == '1' && p[12] == '2' && p[13] == '3');
    } END
}

void test_PublisherSystemEventManualEmit() {
    TEST(PublisherSystemEventManualEmit) {
        MatchingEngine engine;
        engine.addSymbol(7);
        engine.start();
        auto* book = engine.getOrderBook(7);

        std::string sent;
        ItchPublisher pub(*book, [&](std::string_view b) { sent.append(b); });
        pub.publishSystemEvent(ITCH_SE_START_OF_MARKET);

        CHECK(pub.messagesEmitted() == 1);
        CHECK(sent.size() == ITCH_SIZE_SYSTEM_EVENT);
        const auto* resp = reinterpret_cast<const uint8_t*>(sent.data());
        CHECK(resp[0] == 'S');
        CHECK(resp[11] == 'Q');
    } END
}

// ─── MultiplexListener fan-out test ─────────────────────────────────────────

void test_MultiplexListenerFansOut() {
    TEST(MultiplexListenerFansOut) {
        // An ITCH publisher and a second listener on the same book via the
        // fan-out adapter: one trade reaches both, and the 'A' rides the
        // onBookVisible channel through the mux.
        MatchingEngine engine;
        engine.addSymbol(7);
        engine.start();

        auto* book = engine.getOrderBook(7);

        struct TradeCounter : EventListener {
            int trades = 0;
            void onTrade(const Trade&) override { ++trades; }
        } counter;

        std::string itchSent;
        ItchPublisher itch(*book, [&](std::string_view b) { itchSent.append(b); });

        MultiplexListener mux;
        mux.add(&counter);
        mux.add(&itch);
        book->setEventListener(&mux);
        CHECK(mux.size() == 2);

        // A resting buy: ITCH emits 'A' from onBookVisible.
        engine.submitOrder(7, 600, 1, Side::Buy, 1000, 50, OrderType::Limit);
        CHECK(itch.addsEmitted() == 1
              && "ITCH must see the Accepted event through the mux");

        // A fill against it. ITCH announced only 600 — the aggressor 601
        // fully filled on entry and never displayed — so one 'E' against
        // 600 and no 'D' (600 still has 30 leaves).
        itchSent.clear();
        engine.submitOrder(7, 601, 2, Side::Sell, 1000, 20, OrderType::Limit);
        CHECK(counter.trades == 1
              && "the second listener sees the trade through the mux");
        CHECK(itch.executedEmitted() == 1
              && "ITCH publishes 'E' for the displayed maker through the mux");
        CHECK(itch.deletesEmitted() == 0
              && "maker 600 retains 30 leaves; aggressor was never announced");
    } END
}

int main() {
    std::cout << "Running ItchPublisherTest\n";

    test_U48BERoundtrip();
    test_AddOrderLayout();
    test_OrderExecutedLayout();
    test_OrderDeleteLayout();
    test_SystemEventLayout();

    test_PublisherEmitsAddOnResting();
    test_PublisherSuppressesNeverDisplayedIOC();
    test_PublisherEmitsExecutedOnMakerFill();
    test_PublisherReportsCrossExecutionPrice();
    test_UncrossVolumeCountedOnce();
    test_ItchBookRejectsFieldsTheWireCannotCarry();
    test_PublisherDefaultTimestampIsTimeSinceMidnight();
    test_PublisherEmitsDeleteOnCancel();
    test_PublisherEmitsExecutedThenDeleteOnFullFill();
    test_StockDirectoryLayout();
    test_TradingActionLayout();
    test_CrossTradeLayout();
    test_PublisherTradingActionReflectsEngineState();
    test_PublisherStockDirectoryUsesBookSymbol();
    test_ResyncFromDeliveredSnapshot();
    test_TradingStateEventPublishesH();

    test_PublisherSystemEventManualEmit();

    test_MultiplexListenerFansOut();

    std::cout << "\n" << tests_passed << " passed, "
              << tests_failed << " failed\n";
    return tests_failed > 0 ? 1 : 0;
}
