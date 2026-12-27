// MarketNotionalTest — roadmap 1.9 I4, STP-12.
//
// A Market or stop order carries no limit, so every notional cap read its price
// as 0 and let it through at any size. It is now valued at the highest price it
// can trade at: a buy at the collar, a sell at the touch; a stop from its trigger;
// the reference price where there is no collar, or, for a buy, what the resting
// asks would charge for its size if that is more. An order with no price to be
// valued at is refused by a cap, not waved through.

#include "MatchingEngine.h"
#include "OrderBook.h"
#include "TempPath.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <functional>
#include <limits>
#include <variant>

using namespace OrderMatcher;

namespace {

constexpr SymbolId kSym = 1;
constexpr ParticipantId kTrader = 9;
constexpr ParticipantId kMaker = 1;
constexpr Price kPx = 1'000'000;   // 100.0000
constexpr Quantity kQty = 10;      // notional 1,000 at kPx, 1,050 at the 5% collar

struct Admission {
    OrderType type;
    Side side;
    Price price = 0;
    Price stopPrice = 0;
    Price stopLimitPrice = 0;
    Price trailAmount = 0;
};

AddOrderResult submit(OrderBook& b, OrderId id, const Admission& a) {
    return b.addOrder(id, kTrader, a.side, a.price, kQty, a.type, a.stopPrice, 0,
                      TimeInForce::GTC, 0, a.stopLimitPrice, PegType::None, 0, a.trailAmount);
}

// Passes at `value`, refused one below it.
void expectValuedAt(const char* what, __int128 value, const Admission& a,
                    bool collarOn = true, Side restSide = Side::Sell) {
    SCOPED_TRACE(what);
    for (const Price cap : {static_cast<Price>(value) - 1, static_cast<Price>(value)}) {
        OrderBook b(kSym);
        if (!collarOn) b.setMarketProtectionPct(0.0);
        ASSERT_TRUE(std::holds_alternative<OrderId>(
            b.addOrder(1, kMaker, restSide, kPx, 1000, OrderType::Limit)));
        RiskLimits limits;
        limits.maxOrderNotional = cap;
        b.setRiskLimits(kTrader, limits);

        const AddOrderResult r = submit(b, 2, a);
        if (cap < value) {
            ASSERT_TRUE(std::holds_alternative<RejectReason>(r)) << "cap " << cap;
            EXPECT_EQ(std::get<RejectReason>(r), RejectReason::RiskLimitBreached);
        } else {
            EXPECT_TRUE(std::holds_alternative<OrderId>(r)) << "cap " << cap;
        }
    }
}

TEST(BookNotional, MarketBuyAtTheCollar) {
    expectValuedAt("market buy", 1050, {OrderType::Market, Side::Buy});
}

TEST(BookNotional, MarketSellAtTheTouch) {
    expectValuedAt("market sell", 1000, {OrderType::Market, Side::Sell}, true, Side::Buy);
}

TEST(BookNotional, MarketWithoutACollarAtTheReferencePrice) {
    expectValuedAt("collar off", 1000, {OrderType::Market, Side::Buy}, /*collarOn=*/false);
    // Collar on but nothing opposite: the resting bid seeded the reference.
    expectValuedAt("empty side", 1000, {OrderType::Market, Side::Buy}, true, Side::Buy);
}

// ─── Collar off: a buy pays what the resting asks charge ────────────────────

// Low prices, so that asks 20% apart fit in one book.
constexpr Price kLow = 10'000;     // 1.0000
constexpr Quantity kLots = 1000;   // notional 1,000 at kLow

// 400 at 1.00, 300 hidden at 1.10, an iceberg of 1,000 showing 100 at 1.20. No
// print yet, so the best ask stands in for the reference and values a buy of
// 1,000 at 1,000; it pays 400 + 330 + 360 = 1,090.
void restLadder(OrderBook& b) {
    b.setMarketProtectionPct(0.0);
    (void)b.addOrder(1, kMaker, Side::Sell, kLow, 400, OrderType::Limit);
    (void)b.addOrder(2, kMaker, Side::Sell, 11'000, 300, OrderType::Hidden);
    (void)b.addOrder(3, kMaker, Side::Sell, 12'000, 1000, OrderType::Iceberg, 0, 100);
}

// A buy of kLots passes a cap of `value` and is refused one below it.
void expectLadderBuyCosts(Price value, OrderType type,
                          const std::function<void(OrderBook&)>& prepare) {
    for (const Price cap : {value - 1, value}) {
        OrderBook b(kSym);
        prepare(b);
        RiskLimits limits;
        limits.maxOrderNotional = cap;
        b.setRiskLimits(kTrader, limits);
        const AddOrderResult r = b.addOrder(9, kTrader, Side::Buy, 0, kLots, type);
        EXPECT_EQ(std::holds_alternative<OrderId>(r), cap == value) << "cap " << cap;
        if (const auto* why = std::get_if<RejectReason>(&r)) {
            EXPECT_EQ(*why, RejectReason::RiskLimitBreached);
        }
    }
}

TEST(BookNotional, UncollaredBuyPaysForEveryAskItReaches) {
    expectLadderBuyCosts(1090, OrderType::Market, restLadder);
}

TEST(BookNotional, UncollaredBuyIsNotPricedByItsOwnAsks) {
    // The trader's own 1,000 at 1.00 never fill it: under CancelResting the sweep
    // removes them and goes on to the asks behind.
    expectLadderBuyCosts(1090, OrderType::Market, [](OrderBook& b) {
        b.setMarketProtectionPct(0.0);
        b.setSTPMode(kTrader, STPMode::CancelResting);
        (void)b.addOrder(8, kTrader, Side::Sell, kLow, kLots, OrderType::Limit);
        restLadder(b);
    });
}

TEST(BookNotional, UncollaredBuyIsNotPricedByAnExpiredAsk) {
    uint64_t now = 100;
    expectLadderBuyCosts(1090, OrderType::Market, [&](OrderBook& b) {
        now = 100;
        b.setExpiryHooks([&now] { return now; }, {});
        (void)b.addOrder(8, kMaker, Side::Sell, kLow, kLots, OrderType::Limit, 0, 0,
                         TimeInForce::GTD, 200);
        restLadder(b);
        now = 200;   // past it, and no sweep has run: the buy will cancel it
    });
}

TEST(BookNotional, UncollaredBuyIsNeverValuedBelowTheReference) {
    // 400 asked at 0.50 under a reference of 1.00: the 1,000 are still worth 1,000.
    expectLadderBuyCosts(1000, OrderType::Market, [](OrderBook& b) {
        b.setMarketProtectionPct(0.0);
        b.setReferencePrice(kLow);
        (void)b.addOrder(1, kMaker, Side::Sell, kLow / 2, 400, OrderType::Limit);
    });
}

// A cross prints at one price, so the whole order would pay the deepest level's.
TEST(BookNotional, UncollaredBuyForACrossPaysOnePrice) {
    expectLadderBuyCosts(1200, OrderType::MOC, restLadder);
    expectLadderBuyCosts(1200, OrderType::Market, [](OrderBook& b) {
        restLadder(b);
        b.setTradingState(TradingState::AuctionOpen);
    });
}

TEST(BookNotional, MocIsValuedLikeAMarketOrder) {
    expectValuedAt("moc", 1050, {OrderType::MOC, Side::Buy});
}

TEST(BookNotional, StopAndMitFromTheirTrigger) {
    expectValuedAt("stop buy", 1050, {OrderType::Stop, Side::Buy, 0, kPx});
    expectValuedAt("stop sell", 1000, {OrderType::Stop, Side::Sell, 0, kPx});
    expectValuedAt("mit buy", 1050, {OrderType::MIT, Side::Buy, 0, kPx});
    expectValuedAt("mit sell", 1000, {OrderType::MIT, Side::Sell, 0, kPx});
    expectValuedAt("stop buy, collar off", 1000, {OrderType::Stop, Side::Buy, 0, kPx},
                   /*collarOn=*/false);
}

TEST(BookNotional, StopNearTheTopOfThePriceRangeDoesNotOverflow) {
    OrderBook b(kSym);
    RiskLimits limits;
    limits.maxOrderNotional = 1000;
    b.setRiskLimits(kTrader, limits);
    const AddOrderResult r = submit(b, 2, {OrderType::Stop, Side::Buy, 0,
                                           std::numeric_limits<Price>::max() - 1});
    EXPECT_EQ(std::get<RejectReason>(r), RejectReason::RiskLimitBreached);
}

TEST(BookNotional, StopLimitAtItsLimit) {
    expectValuedAt("stop limit", 1100, {OrderType::StopLimit, Side::Buy, 0, kPx, 1'100'000});
}

TEST(BookNotional, TrailingStopAtItsInitialTrigger) {
    expectValuedAt("trailing buy", 1010,
                   {OrderType::TrailingStop, Side::Buy, kPx, 0, 0, 10'000});
    expectValuedAt("trailing sell", 990,
                   {OrderType::TrailingStop, Side::Sell, kPx, 0, 0, 10'000});
}

TEST(BookNotional, LimitOrdersStillAtTheirLimit) {
    expectValuedAt("limit", 1000, {OrderType::Limit, Side::Buy, kPx});
}

TEST(BookNotional, NoPriceToValueItAtIsRefusedByACap) {
    OrderBook capped(kSym);
    RiskLimits limits;
    limits.maxOrderNotional = 1'000'000;
    capped.setRiskLimits(kTrader, limits);
    const AddOrderResult r = submit(capped, 2, {OrderType::Market, Side::Buy});
    ASSERT_TRUE(std::holds_alternative<RejectReason>(r));
    EXPECT_EQ(std::get<RejectReason>(r), RejectReason::RiskLimitBreached);

    // With no cap nothing is judged.
    OrderBook free(kSym);
    EXPECT_TRUE(std::holds_alternative<OrderId>(submit(free, 2, {OrderType::Market, Side::Buy})));
}

// ─── The engine's own caps, on both paths ───────────────────────────────────

class EngineNotional : public ::testing::TestWithParam<bool> {
protected:
    MatchingEngine engine;
    bool async() const { return GetParam(); }
    void SetUp() override {
        engine.addSymbol(kSym);
        if (async()) engine.startAsync(1); else engine.start();
    }
    void TearDown() override {
        if (async()) engine.stopAsync(); else engine.stop();
    }
    void restSell(OrderId id = 1) {  // notional 1,000: inside every cap below
        ASSERT_TRUE(engine.submitOrder(kSym, id, kMaker, Side::Sell, kPx, kQty, OrderType::Limit)
                        .isAccepted());
    }
    // Refused at submit on the sync path; the async path answers at enqueue and
    // the worker refuses it.
    void expectRefused(const SubmitResult& r, OrderId id, RejectReason reason) {
        if (!async()) {
            EXPECT_EQ(r.rejectReason, reason);
        }
        engine.waitForDrain();
        EXPECT_EQ(engine.getOrderBook(kSym)->getOrder(id), nullptr);
        EXPECT_EQ(engine.getOrderBook(kSym)->getOrder(1)->remainingQty, kQty) << "it traded";
    }
    void expectRefusedEmpty(const SubmitResult& r) {
        if (!async()) {
            EXPECT_EQ(r.rejectReason, RejectReason::FatFingerReject);
        }
        engine.waitForDrain();
    }
    SubmitResult marketBuy(OrderId id) {
        return engine.submitOrder(kSym, id, kTrader, Side::Buy, 0, kQty, OrderType::Market);
    }
    SubmitResult stopBuy(OrderId id) {
        return engine.submitOrder(kSym, id, kTrader, Side::Buy, 0, kQty, OrderType::Stop, kPx);
    }
};

TEST_P(EngineNotional, FatFingerCapValuesMarketAtTheCollar) {
    engine.setFatFingerLimits(kSym, 0, 0.0, 1049);
    restSell();
    expectRefused(marketBuy(2), 2, RejectReason::FatFingerReject);
    EXPECT_EQ(engine.getFatFingerRejectCount(), 1u);
}

TEST_P(EngineNotional, FatFingerCapValuesAStopFromItsTrigger) {
    engine.setFatFingerLimits(kSym, 0, 0.0, 1049);
    restSell();
    expectRefused(stopBuy(2), 2, RejectReason::FatFingerReject);
}

TEST_P(EngineNotional, FatFingerCapAdmitsWhatFits) {
    engine.setFatFingerLimits(kSym, 0, 0.0, 1050);
    restSell(1);
    restSell(4);
    EXPECT_TRUE(marketBuy(2).isAccepted());
    EXPECT_TRUE(stopBuy(3).isAccepted());
    engine.waitForDrain();
    EXPECT_EQ(engine.getOrderBook(kSym)->getOrder(1), nullptr) << "the market order traded";
    EXPECT_NE(engine.getOrderBook(kSym)->getOrder(3), nullptr) << "the stop parked";
    EXPECT_EQ(engine.getFatFingerRejectCount(), 0u);
}

TEST_P(EngineNotional, FatFingerCapFallsBackToTheEnginesReferencePrice) {
    engine.setFatFingerLimits(kSym, 0, 0.0, 999);
    engine.setReferencePrice(kSym, kPx);   // the book has no touch and no reference
    expectRefusedEmpty(marketBuy(2));
    engine.setFatFingerLimits(kSym, 0, 0.0, 1000);
    EXPECT_TRUE(marketBuy(3).isAccepted());
    engine.waitForDrain();
    EXPECT_EQ(engine.getFatFingerRejectCount(), 1u);
}

TEST_P(EngineNotional, FatFingerCapRefusesWhatItCannotValue) {
    engine.setFatFingerLimits(kSym, 0, 0.0, 1'000'000);
    const SubmitResult r = marketBuy(2);
    if (!async()) {
        EXPECT_EQ(r.rejectReason, RejectReason::FatFingerReject);
    }
    engine.waitForDrain();
    EXPECT_EQ(engine.getFatFingerRejectCount(), 1u);
}

TEST_P(EngineNotional, FatFingerCapCostsAnUncollaredBuyLevelByLevel) {
    engine.getOrderBook(kSym)->setMarketProtectionPct(0.0);
    engine.getOrderBook(kSym)->setCircuitBreakerThreshold(1e9);   // let it reach 2.00
    ASSERT_TRUE(engine.submitOrder(kSym, 1, kMaker, Side::Sell, kLow, kLots, OrderType::Limit)
                    .isAccepted());
    ASSERT_TRUE(engine.submitOrder(kSym, 4, kMaker, Side::Sell, 2 * kLow, kLots, OrderType::Limit)
                    .isAccepted());
    engine.waitForDrain();
    // 2,000 cost 1,000 + 2,000; at the reference they were 2,000.
    engine.setFatFingerLimits(kSym, 0, 0.0, 2999);
    const SubmitResult refused =
        engine.submitOrder(kSym, 2, kTrader, Side::Buy, 0, 2 * kLots, OrderType::Market);
    if (!async()) {
        EXPECT_EQ(refused.rejectReason, RejectReason::FatFingerReject);
    }
    engine.waitForDrain();
    ASSERT_NE(engine.getOrderBook(kSym)->getOrder(1), nullptr) << "it traded";
    engine.setFatFingerLimits(kSym, 0, 0.0, 3000);
    EXPECT_TRUE(engine.submitOrder(kSym, 3, kTrader, Side::Buy, 0, 2 * kLots, OrderType::Market)
                    .isAccepted());
    engine.waitForDrain();
    EXPECT_EQ(engine.getOrderBook(kSym)->getOrder(4), nullptr) << "it did not trade";
}

// Replay re-runs a participant's cap on every journaled order. An order an
// older build admitted at the reference price must not be refused by what it
// would be valued at now: that would stop the boot.
TEST(EngineNotionalReplay, AnOrderAdmittedAtTheReferencePriceReplays) {
    const std::string path = uniqueTempPath("market_notional_replay") + ".wal";
    const auto book = [](MatchingEngine& e) {
        e.addSymbol(kSym);
        e.getOrderBook(kSym)->setMarketProtectionPct(0.0);
        e.getOrderBook(kSym)->setCircuitBreakerThreshold(1e9);
    };
    {
        // No cap here, so the journal holds what the old valuation let through.
        MatchingEngine old;
        book(old);
        ASSERT_TRUE(old.enableJournal(path, Journal::SyncPolicy::GroupCommit));
        old.start();
        (void)old.submitOrder(kSym, 1, kMaker, Side::Sell, kLow, kLots, OrderType::Limit);
        (void)old.submitOrder(kSym, 2, kMaker, Side::Sell, 2 * kLow, kLots, OrderType::Limit);
        ASSERT_TRUE(old.submitOrder(kSym, 3, kTrader, Side::Buy, 0, 2 * kLots, OrderType::Market)
                        .isAccepted());
        old.stop();
    }
    MatchingEngine restarted;
    book(restarted);
    RiskLimits limits;
    limits.maxOrderNotional = 2000;   // the reference's value; the asks charge 3,000
    restarted.setRiskLimits(kSym, kTrader, limits);
    ASSERT_TRUE(restarted.enableJournal(path, Journal::SyncPolicy::GroupCommit));
    restarted.replayJournal();
    EXPECT_EQ(restarted.replayRefusals(), 0u);
    EXPECT_EQ(restarted.getOrderBook(kSym)->getOrder(1), nullptr);
    EXPECT_EQ(restarted.getOrderBook(kSym)->getOrder(2), nullptr) << "the buy did not replay";

    // Live again, the cap judges at what the asks charge.
    restarted.start();
    (void)restarted.submitOrder(kSym, 4, kMaker, Side::Sell, 3 * kLow, kLots, OrderType::Limit);
    EXPECT_EQ(restarted.submitOrder(kSym, 5, kTrader, Side::Buy, 0, kLots, OrderType::Market)
                  .rejectReason, RejectReason::RiskLimitBreached);
    restarted.stop();
    std::filesystem::remove(path);
}

// HierarchicalRiskManager's maxOrderNotional, on the path that calls it.
TEST(EngineNotionalHierarchy, AsyncWorkerValuesMarketAtTheCollar) {
    MatchingEngine engine;
    engine.addSymbol(kSym);
    TierLimits limits;
    limits.maxOrderNotional = 1049;
    engine.mapParticipant(kTrader, 1, 1, 1);
    engine.setRiskTierLimits(RiskTier::Trader, kTrader, limits);
    engine.startAsync(1);
    ASSERT_TRUE(engine.submitOrder(kSym, 1, kMaker, Side::Sell, kPx, 1000, OrderType::Limit)
                    .isAccepted());
    ASSERT_TRUE(engine.submitOrder(kSym, 2, kTrader, Side::Buy, 0, kQty, OrderType::Market)
                    .isAccepted());
    engine.waitForDrain();
    EXPECT_EQ(engine.getOrderBook(kSym)->getOrder(1)->remainingQty, 1000u) << "it traded";
    engine.stopAsync();
}

INSTANTIATE_TEST_SUITE_P(SyncAndAsync, EngineNotional, ::testing::Values(false, true));

}  // namespace
