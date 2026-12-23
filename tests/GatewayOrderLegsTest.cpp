// GatewayOrderLegsTest — what the order port remembers of each order (its
// cumulative and leaves, ExecutionReports::legs_) lasts as long as the order.
//
// `ends`:    orders ended every way the port can end one, and orders replayed
//            at boot and ended after it, leave nothing behind; the ones still
//            resting are still known.
// `refused`: a new order refused for reusing a live order's id says Rejected
//            under that id. The gateway took it for the live order's end, and
//            the live order's next partial fill then said Filled, leaves 0.
// `symbols`: the book scopes an id by symbol, so one participant may use an id
//            on two; one order's end and fills are not the other's.

#include "GatewayStreamClient.h"
#include "MatchingEngine.h"
#include "TempPath.h"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <string>

using namespace OrderMatcher;

namespace OrderMatcher {
struct TcpGatewayTestAccess {
    // After stop(): the event thread, the map's only user, has been joined.
    static size_t legs(const TcpGateway& gw) {
        size_t n = 0;
        for (const auto& [symbol, legs] : gw.builder_.legs_) n += legs.size();
        return n;
    }
};
}  // namespace OrderMatcher

namespace {

constexpr ParticipantId kMaker = 1;
constexpr ParticipantId kTaker = 2;
constexpr ParticipantId kSeller = 3;   // sells after the kill switch stopped kMaker

OrderRequest order(ParticipantId p, OrderId id, Side side, Price px, Quantity qty,
                   OrderType type = OrderType::Limit, SymbolId symbol = 0) {
    OrderRequest r{};
    r.type = OrderRequest::Type::NewOrder;
    r.symbolId = symbol;
    r.orderId = id;
    r.participantId = p;
    r.side = side;
    r.price = px;
    r.qty = qty;
    r.orderType = type;
    r.tif = TimeInForce::GTC;
    return r;
}

OrderRequest amend(OrderRequest::Type type, ParticipantId p, OrderId id, Quantity newQty = 0,
                   Price newPrice = 0) {
    OrderRequest r{};
    r.type = type;
    r.orderId = id;
    r.participantId = p;
    r.newQty = newQty;
    r.newPrice = newPrice;
    return r;
}

struct Venue {
    MatchingEngine engine;
    TcpGateway gateway{engine};
    bool stopped{false};
    explicit Venue(const std::string& journalPath = "") {
        engine.addSymbol(0);
        engine.addSymbol(1);
        if (!journalPath.empty()) {
            CHECK(engine.enableJournal(journalPath), "journal");
            engine.replayJournal();
        }
        gateway.enableExecutionReports();
        engine.startAsync(2);
        CHECK(gateway.start(0), "gateway start");
    }
    ~Venue() { stop(); }
    void stop() {
        if (stopped) return;
        stopped = true;
        gateway.stop();
        engine.stopAsync();
    }
    size_t resting() {
        size_t n = 0;
        for (SymbolId s : {SymbolId{0}, SymbolId{1}})
            engine.getOrderBook(s)->forEachOrder([&](const Order&) { ++n; });
        return n;
    }
};

// A session of a port with auth off: V2 frames, no login.
struct Client {
    TestClient c;
    std::vector<Frame> reports;
    uint64_t nextId{1};
    explicit Client(uint16_t port) {
        CHECK(c.connect(port), "connect");
        c.setRecvTimeout(5);
    }
    void send(const OrderRequest& r) {
        CHECK(c.sendOrderV2(r, nextId++), "send");
        Frame f;
        for (;;) {
            CHECK(readFrame(c.fd(), f), "no answer");
            if (f.isAnswer()) break;
            reports.push_back(f);
        }
        CHECK(f.r.type == kAck, "refused at the port");
    }
    // The first report of `id` with `status`, waiting for it.
    Frame await(OrderId id, GatewayResponse::Type type, OrderStatus status) {
        for (size_t i = 0;; ++i) {
            if (i == reports.size()) {
                Frame f;
                if (!readFrame(c.fd(), f)) {
                    std::fprintf(stderr, "order %llu: no report with status %d\n",
                                 static_cast<unsigned long long>(id), static_cast<int>(status));
                    std::abort();
                }
                reports.push_back(f);
            }
            const GatewayResponse& r = reports[i].r;
            if (r.type == type && r.orderId == id && r.orderUpdate.status == status)
                return reports[i];
        }
    }
    void ended(OrderId id, OrderStatus how) { await(id, kUpdate, how); }
};

void everyEndIsForgotten() {
    const std::string wal = uniqueTempPath("order_legs.wal");
    std::filesystem::remove(wal);
    {
        Venue v(wal);
        Client maker(v.gateway.port()), taker(v.gateway.port());
        // Filled: a maker in two parts, a sweep of two makers, a crossing replace.
        maker.send(order(kMaker, 1, Side::Sell, 100, 10));
        taker.send(order(kTaker, 1, Side::Buy, 100, 4));
        taker.ended(1, OrderStatus::Filled);
        maker.send(order(kMaker, 2, Side::Sell, 101, 5));
        taker.send(order(kTaker, 2, Side::Buy, 101, 11));
        taker.ended(2, OrderStatus::Filled);
        maker.ended(1, OrderStatus::Filled);
        maker.ended(2, OrderStatus::Filled);
        maker.send(order(kMaker, 3, Side::Sell, 105, 5));
        taker.send(order(kTaker, 3, Side::Buy, 99, 5));
        taker.send(amend(OrderRequest::Type::CancelReplace, kTaker, 3, 5, 105));
        taker.ended(3, OrderStatus::Filled);
        maker.ended(3, OrderStatus::Filled);
        // Cancelled: by request, after a modify, untouched and part filled.
        maker.send(order(kMaker, 4, Side::Sell, 100, 10));
        maker.send(amend(OrderRequest::Type::Modify, kMaker, 4, 8));
        taker.send(order(kTaker, 4, Side::Buy, 100, 3));
        maker.send(amend(OrderRequest::Type::Cancel, kMaker, 4));
        maker.ended(4, OrderStatus::Cancelled);
        maker.send(amend(OrderRequest::Type::Cancel, kMaker, 4));   // gone already
        maker.ended(4, OrderStatus::Rejected);
        // By the engine: IOC (part filled, untouched), market remainder, self-trade.
        maker.send(order(kMaker, 5, Side::Sell, 100, 2));
        taker.send(order(kTaker, 5, Side::Buy, 100, 10, OrderType::IOC));
        taker.ended(5, OrderStatus::Cancelled);
        taker.send(order(kTaker, 6, Side::Buy, 100, 10, OrderType::IOC));
        taker.ended(6, OrderStatus::Cancelled);
        maker.send(order(kMaker, 6, Side::Sell, 100, 2));
        taker.send(order(kTaker, 7, Side::Buy, 0, 10, OrderType::Market));
        taker.ended(7, OrderStatus::Cancelled);
        maker.send(order(kMaker, 7, Side::Sell, 100, 2));
        maker.send(order(kMaker, 8, Side::Buy, 100, 2));
        maker.ended(8, OrderStatus::CancelledBySTP);
        // Refused by the book: FOK, post-only.
        taker.send(order(kTaker, 8, Side::Buy, 100, 10, OrderType::FOK));
        taker.ended(8, OrderStatus::Rejected);
        taker.send(order(kTaker, 9, Side::Buy, 100, 1, OrderType::PostOnly));
        taker.ended(9, OrderStatus::Rejected);
        // A stop, elected and filled; an iceberg, filled over its slices.
        OrderRequest stop = order(kTaker, 10, Side::Buy, 0, 1, OrderType::Stop);
        stop.stopPrice = 100;
        taker.send(stop);
        taker.send(order(kTaker, 11, Side::Buy, 100, 1));
        taker.ended(10, OrderStatus::Filled);
        OrderRequest iceberg = order(kMaker, 9, Side::Sell, 102, 6, OrderType::Iceberg);
        iceberg.displayQty = 2;
        maker.send(iceberg);
        taker.send(order(kTaker, 12, Side::Buy, 102, 6));
        maker.ended(9, OrderStatus::Filled);
        // Expired.
        OrderRequest gtd = order(kMaker, 10, Side::Sell, 120, 1);
        gtd.tif = TimeInForce::GTD;
        gtd.expiryTime = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                (std::chrono::system_clock::now() + std::chrono::seconds(1)).time_since_epoch())
                .count());
        maker.send(gtd);
        v.engine.startExpiryTimer(50);
        maker.ended(10, OrderStatus::Cancelled);
        // The kill switch.
        maker.send(order(kMaker, 11, Side::Sell, 130, 1));
        maker.send(amend(OrderRequest::Type::KillSwitch, kMaker, 0));
        maker.ended(11, OrderStatus::Cancelled);
        // Left for the next life, one part filled.
        taker.send(order(kTaker, 20, Side::Buy, 99, 5));
        taker.send(order(kTaker, 21, Side::Buy, 98, 5));
        taker.send(order(kTaker, 22, Side::Buy, 97, 5));
        maker.send(order(kSeller, 12, Side::Sell, 99, 2, OrderType::IOC));
        maker.ended(12, OrderStatus::Filled);
        v.stop();
        const size_t legs = TcpGatewayTestAccess::legs(v.gateway), live = v.resting();
        std::printf("  first life: %zu orders rest, the gateway remembers %zu\n", live, legs);
        CHECK(live == 3, "the scenario left other orders resting");
        CHECK(legs == live, "the gateway remembers orders that have ended");
    }
    {
        Venue v(wal);
        Client maker(v.gateway.port()), taker(v.gateway.port());
        taker.send(amend(OrderRequest::Type::Cancel, kTaker, 22));
        taker.ended(22, OrderStatus::Cancelled);
        maker.send(order(kSeller, 30, Side::Sell, 99, 3));
        const Frame fill = taker.await(20, kTrade, OrderStatus::Filled);
        CHECK(fill.r.orderUpdate.filledQty == 5, "a replayed order's fill forgot the ones before");
        taker.ended(20, OrderStatus::Filled);
        v.stop();
        const size_t legs = TcpGatewayTestAccess::legs(v.gateway), live = v.resting();
        std::printf("  after a replay: %zu orders rest, the gateway remembers %zu\n", live, legs);
        CHECK(live == 1 && legs == 1, "an order replayed at boot outlived its end");
    }
    std::filesystem::remove(wal);
    std::puts("everyEndIsForgotten passed");
}

void checkPartial(Client& owner, OrderId id, Quantity cum, Quantity leaves, const char* what) {
    const Frame f = [&] {
        for (size_t i = 0;; ++i) {
            if (i == owner.reports.size()) {
                Frame next;
                CHECK(readFrame(owner.c.fd(), next), "no fill report");
                owner.reports.push_back(next);
            }
            if (owner.reports[i].r.type == kTrade) return owner.reports[i];
        }
    }();
    std::printf("  %s: order %llu filled %llu, leaves %llu, status %d\n", what,
                static_cast<unsigned long long>(f.r.orderId),
                static_cast<unsigned long long>(f.r.orderUpdate.filledQty),
                static_cast<unsigned long long>(f.r.orderUpdate.remainingQty),
                static_cast<int>(f.r.orderUpdate.status));
    CHECK(f.r.orderId == id && f.r.orderUpdate.filledQty == cum &&
              f.r.orderUpdate.remainingQty == leaves &&
              f.r.orderUpdate.status == OrderStatus::PartiallyFilled,
          what);
}

void aRefusedDuplicateLeavesTheLiveOrderAlone() {
    Venue v;
    Client maker(v.gateway.port()), taker(v.gateway.port());
    maker.send(order(kMaker, 1, Side::Sell, 100, 10));
    maker.send(order(kMaker, 1, Side::Sell, 101, 10));
    maker.ended(1, OrderStatus::Rejected);
    taker.send(order(kTaker, 1, Side::Buy, 100, 4));
    checkPartial(maker, 1, 4, 6, "a fill after a refused duplicate");
    std::puts("aRefusedDuplicateLeavesTheLiveOrderAlone passed");
}

void oneIdOnTwoSymbols() {
    Venue v;
    Client maker(v.gateway.port()), taker(v.gateway.port());
    maker.send(order(kMaker, 1, Side::Sell, 100, 10, OrderType::Limit, 0));
    maker.send(order(kMaker, 1, Side::Sell, 100, 3, OrderType::Limit, 1));
    OrderRequest cancel = amend(OrderRequest::Type::Cancel, kMaker, 1);
    cancel.symbolId = 1;
    maker.send(cancel);
    maker.ended(1, OrderStatus::Cancelled);
    taker.send(order(kTaker, 1, Side::Buy, 100, 4, OrderType::Limit, 0));
    checkPartial(maker, 1, 4, 6, "a fill after the same id ended on another symbol");
    std::puts("oneIdOnTwoSymbols passed");
}

}  // namespace

// An argument names one case, to run it alone.
int main(int argc, char** argv) {
    const std::string only = argc > 1 ? argv[1] : "";
    if (only.empty() || only == "ends") everyEndIsForgotten();
    if (only.empty() || only == "refused") aRefusedDuplicateLeavesTheLiveOrderAlone();
    if (only.empty() || only == "symbols") oneIdOnTwoSymbols();
    std::puts("GatewayOrderLegsTest passed");
    return 0;
}
