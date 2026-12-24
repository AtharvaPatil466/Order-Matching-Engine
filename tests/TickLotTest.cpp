// TickLotTest — each symbol's tick and lot size (MatchingEngine::setIncrements).
//
// WHAT IS PINNED. A new order, a modify or a replace that is off its symbol's
// tick, or not a whole number of its lots, is refused at submit with a reason
// of its own, and reserves nothing. A symbol with no setting takes what it
// always took. The check is on requests only: orders accepted under other
// settings come back whole from a journal replay and from a checkpoint, and
// keep trading (docs/MatchingRules.md Rule 1.5).

#include "MatchingEngine.h"
#include "OrderBook.h"
#include "TempPath.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace OrderMatcher;

namespace {

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);          \
            std::exit(1);                                                        \
        }                                                                        \
    } while (0)

constexpr Price kTick = 100;
constexpr Quantity kLot = 10;
constexpr RejectReason kOk = RejectReason::None;
constexpr RejectReason kOffTick = RejectReason::InvalidTickSize;
constexpr RejectReason kOffLot = RejectReason::InvalidLotSize;

struct Req {
    OrderType type = OrderType::Limit;
    Price price = 10000;
    Quantity qty = 100;
    Price stop = 0;
    Quantity display = 0;
    Price stopLimit = 0;
    PegType peg = PegType::None;
    Price pegOffset = 0;
    Price trail = 0;
    Quantity minQty = 0;
    Side side = Side::Buy;
};

SubmitResult submit(MatchingEngine& e, OrderId id, const Req& r, ParticipantId who = 1,
                    SymbolId symbol = 0) {
    return e.submitOrder(symbol, id, who, r.side, r.price, r.qty, r.type, r.stop, r.display,
                         TimeInForce::GTC, 0, r.stopLimit, r.peg, r.pegOffset, r.trail, r.minQty);
}

// Symbol 0 trades in 0.01 and lots of 10; symbol 1 has no setting.
void configure(MatchingEngine& e, Price tick = kTick, Quantity lot = kLot) {
    e.addSymbol(0);
    e.addSymbol(1);
    e.setIncrements(0, tick, lot);
}

void newOrders() {
    using T = OrderType;
    const struct { const char* what; Req req; RejectReason want; } cases[] = {
        {"limit", {}, kOk},
        {"limit off tick", {.price = 10050}, kOffTick},
        {"limit one unit off", {.price = 10001}, kOffTick},
        {"limit off lot", {.qty = 105}, kOffLot},
        {"limit below one lot", {.qty = 5}, kOffLot},
        {"IOC off tick", {.type = T::IOC, .price = 10050}, kOffTick},
        {"FOK off tick", {.type = T::FOK, .price = 10050}, kOffTick},
        {"post-only off tick", {.type = T::PostOnly, .price = 10050}, kOffTick},
        {"hidden off tick", {.type = T::Hidden, .price = 10050}, kOffTick},
        {"LOC off tick", {.type = T::LOC, .price = 10050}, kOffTick},
        {"MOC, price ignored", {.type = T::MOC, .price = 7}, kOk},
        {"MOC off lot", {.type = T::MOC, .price = 0, .qty = 7}, kOffLot},
        {"market off lot", {.type = T::Market, .price = 0, .qty = 7}, kOffLot},
        {"iceberg", {.type = T::Iceberg, .display = 20}, kOk},
        {"iceberg display off lot", {.type = T::Iceberg, .display = 25}, kOffLot},
        {"display on a limit, ignored", {.display = 25}, kOk},
        {"minimum", {.type = T::IOC, .minQty = 20}, kOk},
        {"minimum off lot", {.type = T::IOC, .minQty = 25}, kOffLot},
        {"stop, price ignored", {.type = T::Stop, .price = 7, .stop = 20000}, kOk},
        {"stop off tick", {.type = T::Stop, .price = 0, .stop = 20050}, kOffTick},
        {"MIT off tick", {.type = T::MIT, .price = 0, .stop = 5050}, kOffTick},
        {"stop-limit", {.type = T::StopLimit, .price = 0, .stop = 20000, .stopLimit = 20100}, kOk},
        {"stop-limit trigger off tick",
         {.type = T::StopLimit, .price = 0, .stop = 20050, .stopLimit = 20100}, kOffTick},
        {"stop-limit limit off tick",
         {.type = T::StopLimit, .price = 0, .stop = 20000, .stopLimit = 20150}, kOffTick},
        {"trailing stop", {.type = T::TrailingStop, .trail = 300}, kOk},
        {"trailing stop off tick", {.type = T::TrailingStop, .trail = 350}, kOffTick},
        {"trailing stop, start off tick",
         {.type = T::TrailingStop, .price = 10050, .trail = 300}, kOffTick},
        {"peg", {.type = T::Pegged, .peg = PegType::PrimaryPeg, .pegOffset = -200}, kOk},
        {"peg offset off tick",
         {.type = T::Pegged, .peg = PegType::PrimaryPeg, .pegOffset = -250}, kOffTick},
        {"peg start off tick",
         {.type = T::Pegged, .price = 10050, .peg = PegType::PrimaryPeg}, kOffTick},
        // What was refused before keeps its reason.
        {"zero quantity", {.qty = 0}, RejectReason::InvalidQuantity},
        {"zero price", {.price = 0}, RejectReason::InvalidPrice},
        {"negative price", {.price = -50}, RejectReason::InvalidPrice},
    };
    for (const auto& c : cases) {
        MatchingEngine e;
        configure(e);
        e.setPositionLimit(1, 100);   // one order's worth: a refusal must reserve nothing
        e.start();
        const RejectReason got = submit(e, 1, c.req).rejectReason;
        if (got != c.want) {
            std::printf("FAIL %s: reason %d, want %d\n", c.what, static_cast<int>(got),
                        static_cast<int>(c.want));
            std::exit(1);
        }
        if (got != kOk) CHECK(e.getWorkingQty(1, Side::Buy) == 0);
        // Symbol 1 has no setting: neither reason is ever given there.
        const RejectReason other = submit(e, 2, c.req, 2, 1).rejectReason;
        CHECK(other != kOffTick && other != kOffLot);
    }
    std::puts("PASS new orders");
}

void amendments() {
    MatchingEngine e;
    configure(e);
    e.start();
    CHECK(submit(e, 1, {}).isAccepted());
    CHECK(e.submitModify(0, 1, 85).rejectReason == kOffLot);
    CHECK(e.submitModify(0, 1, 0).rejectReason == RejectReason::InvalidQuantity);
    CHECK(e.submitCancelReplace(0, 1, 10050, 100).rejectReason == kOffTick);
    CHECK(e.submitCancelReplace(0, 1, 10100, 95).rejectReason == kOffLot);
    const Order* o = e.getOrderBook(0)->getOrder(1);
    CHECK(o && o->price == 10000 && o->remainingQty == 100);   // untouched
    CHECK(e.submitModify(0, 1, 80).isAccepted());
    CHECK(e.submitCancelReplace(0, 1, 10100, 120).isAccepted());
    o = e.getOrderBook(0)->getOrder(1);
    CHECK(o && o->price == 10100 && o->remainingQty == 120);

    CHECK(submit(e, 2, {.price = 10001, .qty = 7}, 1, 1).isAccepted());
    CHECK(e.submitModify(1, 2, 3).isAccepted());
    CHECK(e.submitCancelReplace(1, 2, 10003, 11).isAccepted());
    std::puts("PASS amendments");
}

// With workers the refusal is the answer to the request, not a later report.
void refusedAtSubmitWithWorkers() {
    MatchingEngine e;
    configure(e);
    e.startAsync(1);
    CHECK(submit(e, 1, {.price = 10050}).rejectReason == kOffTick);
    CHECK(submit(e, 2, {.qty = 15}).rejectReason == kOffLot);
    CHECK(submit(e, 3, {}).isAccepted());
    CHECK(e.submitModify(0, 3, 15).rejectReason == kOffLot);
    CHECK(e.submitCancelReplace(0, 3, 10050, 100).rejectReason == kOffTick);
    e.waitForDrain();
    e.stopAsync();
    std::puts("PASS refused at submit with workers");
}

void oneSettingWithoutTheOther() {
    MatchingEngine e;
    configure(e, kTick, 1);
    e.addSymbol(2);
    e.setIncrements(2, 1, kLot);
    e.start();
    CHECK(submit(e, 1, {.qty = 7}).isAccepted());
    CHECK(submit(e, 2, {.price = 10050}).rejectReason == kOffTick);
    CHECK(submit(e, 3, {.price = 10001}, 1, 2).isAccepted());
    CHECK(submit(e, 4, {.qty = 7}, 1, 2).rejectReason == kOffLot);
    for (const auto& [tick, lot] : std::vector<std::pair<Price, Quantity>>{{0, 1}, {-100, 1}, {1, 0}}) {
        bool threw = false;
        try { e.setIncrements(0, tick, lot); } catch (const std::invalid_argument&) { threw = true; }
        CHECK(threw);
    }
    std::puts("PASS one setting without the other");
}

// ── Settings that changed across a restart ──────────────────────────────────

std::string ordersOf(MatchingEngine& e) {
    std::string out;
    e.getOrderBook(0)->forEachOrder([&](const Order& o) {
        out += std::to_string(o.id) + "@" + std::to_string(o.price) + "x" +
               std::to_string(o.remainingQty) + "/" + std::to_string(o.initialQty) + " stop " +
               std::to_string(o.stopPrice) + " show " + std::to_string(o.visibleQty) + "\n";
    });
    return out;
}

// Orders no tick of 100 or lot of 10 would take, a fill that leaves 13 of 20,
// and pegs resting between ticks.
void runUnderNoSettings(MatchingEngine& e) {
    using T = OrderType;
    CHECK(submit(e, 1, {.price = 10001, .qty = 20}).isAccepted());
    CHECK(submit(e, 2, {.price = 10032, .qty = 33, .side = Side::Sell}, 2).isAccepted());
    CHECK(submit(e, 3, {.price = 10001, .qty = 7, .side = Side::Sell}, 2).isAccepted());
    CHECK(submit(e, 4, {.type = T::Pegged, .price = 9000, .qty = 3, .peg = PegType::MidPeg}).isAccepted());
    CHECK(submit(e, 5, {.type = T::Iceberg, .price = 9973, .qty = 51, .display = 7}).isAccepted());
    CHECK(submit(e, 6, {.type = T::Stop, .price = 0, .qty = 9, .stop = 10777}).isAccepted());
    CHECK(submit(e, 7, {.type = T::TrailingStop, .qty = 9, .trail = 333}).isAccepted());
    CHECK(submit(e, 8, {.price = 9950, .qty = 40}).isAccepted());
    CHECK(e.submitModify(0, 8, 31).isAccepted());
    CHECK(e.submitCancelReplace(0, 8, 9951, 32).isAccepted());
}

void settingsChangeAcrossARestart(bool checkpointed) {
    const std::string path = uniqueTempPath(checkpointed ? "ticklot_ckpt" : "ticklot");
    const auto clean = [&] {
        std::remove(path.c_str());
        std::remove((path + ".term").c_str());
    };
    clean();
    std::string before;
    {
        MatchingEngine e;
        e.addSymbol(0);
        CHECK(e.enableJournal(path));
        e.start();
        runUnderNoSettings(e);
        if (checkpointed) e.checkpoint();
        before = ordersOf(e);
    }
    CHECK(before.find("4@10016x3/3") != std::string::npos);   // the mid, not a multiple of 100

    MatchingEngine e;
    e.addSymbol(0);
    e.setIncrements(0, kTick, kLot);
    CHECK(e.enableJournal(path));
    e.replayJournal();
    CHECK(e.replayRefusals() == 0 && e.restoreRefusals() == 0);
    const std::string after = ordersOf(e);
    if (after != before) {
        std::printf("FAIL: restored\n%swant\n%s", after.c_str(), before.c_str());
        std::exit(1);
    }

    // The new settings bind requests from here, and the old orders still work.
    e.start();
    CHECK(submit(e, 20, {.price = 9950}).rejectReason == kOffTick);
    CHECK(submit(e, 21, {.price = 9900, .qty = 13}).rejectReason == kOffLot);
    CHECK(e.submitCancelReplace(0, 1, 10001, 10).rejectReason == kOffTick);
    CHECK(e.submitModify(0, 1, 10).isAccepted());              // 13 left, cut to one lot
    CHECK(submit(e, 22, {.type = OrderType::IOC, .price = 9900, .qty = 20, .side = Side::Sell}, 2)
              .isAccepted());
    CHECK(e.getOrderBook(0)->getOrder(1) == nullptr);          // filled at 10001 or the peg above it
    e.cancelOrder(0, 5);
    CHECK(e.getOrderBook(0)->getOrder(5) == nullptr);
    clean();
    std::printf("PASS settings changed across a %s\n", checkpointed ? "checkpoint" : "journal replay");
}

}  // namespace

int main() {
    newOrders();
    amendments();
    refusedAtSubmitWithWorkers();
    oneSettingWithoutTheOther();
    settingsChangeAcrossARestart(false);
    settingsChangeAcrossARestart(true);
    return 0;
}
