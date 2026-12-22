// GatewayHeartbeatTest — a quiet session has something to send ("Heartbeats"
// in include/TcpGateway.h).
//
// Before, the order port closed any session that sent nothing for 60 s and the
// protocol had no frame that says nothing, so a participant with no order to
// send was disconnected every minute.

#include "GatewayStreamClient.h"
#include "MatchingEngine.h"
#include "ParticipantAuth.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <future>
#include <memory>

#include <unistd.h>

namespace OrderMatcher {
struct TcpGatewayTestAccess {
    static void setStepEndWindow(TcpGateway& gw, std::function<void(size_t)> fn) {
        gw.stepEndWindow_ = std::move(fn);
    }
};
}  // namespace OrderMatcher

using namespace OrderMatcher;

namespace {

constexpr SymbolId kSym = 0;
constexpr ParticipantId kMaker = 1;

OrderRequest rest(OrderId id) {
    OrderRequest r{};
    r.type = OrderRequest::Type::NewOrder;
    r.symbolId = kSym;
    r.orderId = id;
    r.participantId = kMaker;
    r.side = Side::Sell;
    r.price = 100;
    r.qty = 1;
    r.orderType = OrderType::Limit;
    r.tif = TimeInForce::GTC;
    return r;
}

struct Venue {
    MatchingEngine engine;
    ParticipantAuth auth;
    TcpGateway gateway{engine};
    explicit Venue(int idleSeconds, bool withAuth = true,
                   std::function<void(size_t)> stepEndWindow = {}) {
        gateway.setIdleTimeout(std::chrono::seconds(idleSeconds));
        engine.addSymbol(kSym);
        auth.addCredential("maker", "m-secret", {kMaker});
        auth.addDropCopyCredential("dc", "d-secret", {});
        if (withAuth) gateway.setParticipantAuth(&auth);
        gateway.enableExecutionReports();
        if (stepEndWindow)
            TcpGatewayTestAccess::setStepEndWindow(gateway, std::move(stepEndWindow));
        engine.startAsync(1);
        CHECK(gateway.start(0), "gateway start");
    }
    ~Venue() {
        gateway.stop();
        engine.stopAsync();
    }
    uint16_t port() const { return gateway.port(); }
};

bool isHeartbeatAck(const Frame& f, uint64_t requestId) {
    return f.r.type == kAck && f.header.clientRequestId == requestId && f.r.orderId == 0 &&
           f.r.sequenceId == 0 && f.r.rejectReason == RejectReason::None && !f.tagged;
}

Frame beat(Session& s) {
    const uint64_t id = s.nextRequestId++;
    CHECK(sendFrame(s.c.fd(), makeGatewayHeartbeat(id)), "send heartbeat");
    const Frame f = s.answer();
    CHECK(isHeartbeatAck(f, id), "a heartbeat was not answered with its Ack");
    return f;
}

// The silent session is opened after the one that beats, so whatever closed it
// for being idle would have closed the other first.
void aBeatingSessionOutlivesASilentOne() {
    Venue v(/*idleSeconds=*/2);
    Session quiet(v.port(), "maker", "m-secret");
    for (int round = 0; round < 2; ++round) {
        Session silent(v.port(), "maker", "m-secret");
        CHECK(v.gateway.clientCount() == 2, "both sessions are up");
        for (int i = 0; i < 600 && v.gateway.clientCount() != 1; ++i) {
            beat(quiet);
            usleep(50 * 1000);
        }
        CHECK(v.gateway.clientCount() == 1, "the silent session was never closed as idle");
    }
    beat(quiet);
    CHECK(quiet.request(rest(1)).r.type == kAck, "an order after the heartbeats");
    Session dropCopy(v.port(), "dc", "d-secret");
    beat(dropCopy);
    std::puts("aBeatingSessionOutlivesASilentOne passed");
}

// Without participant auth there is no login to wait for.
void withoutAuthItKeepsASessionToo() {
    Venue v(/*idleSeconds=*/2, /*withAuth=*/false);
    TestClient quiet, silent;
    CHECK(quiet.connect(v.port()), "connect");
    quiet.setRecvTimeout(5);
    uint64_t id = 1;
    const auto beatOnce = [&] {
        Frame f;
        CHECK(sendFrame(quiet.fd(), makeGatewayHeartbeat(id)) && readFrame(quiet.fd(), f) &&
                  isHeartbeatAck(f, id),
              "heartbeat without auth");
        ++id;
    };
    beatOnce();
    CHECK(silent.connect(v.port()), "connect");
    silent.setRecvTimeout(1);
    char c;
    for (int i = 0; i < 600; ++i) {
        beatOnce();
        const ssize_t n = ::recv(silent.fd(), &c, 1, MSG_DONTWAIT);
        if (n == 0) {
            beatOnce();
            std::puts("withoutAuthItKeepsASessionToo passed");
            return;
        }
        usleep(50 * 1000);
    }
    CHECK(false, "the silent session was never closed as idle");
}

// Nobody holds a connection open without credentials: what it sends before
// its login, a heartbeat or an order, is refused and buys it no time.
void beforeALoginNothingKeepsAConnection() {
    Venue v(/*idleSeconds=*/2);
    for (const bool orders : {false, true}) {
        TestClient c;
        CHECK(c.connect(v.port()), "connect");
        c.setRecvTimeout(5);
        bool closed = false;
        for (uint64_t i = 1; i <= 600 && !closed; ++i) {
            Frame f;
            const bool sent = orders ? c.sendOrderV2(rest(i), i)
                                     : sendFrame(c.fd(), makeGatewayHeartbeat(i));
            closed = !sent || !readFrame(c.fd(), f);
            if (closed) {
                CHECK(i > 1, "the first refusal closed the connection");
                break;
            }
            CHECK(f.r.type == kError && f.header.clientRequestId == i &&
                      std::strstr(f.r.errorMessage, "not logged in"),
                  "an unauthenticated frame was not refused");
            usleep(50 * 1000);
        }
        CHECK(closed, "an unauthenticated connection was kept alive by what it sent");
    }
    // The refusal leaves the connection fit for its login.
    TestClient late;
    CHECK(late.connect(v.port()), "connect");
    late.setRecvTimeout(5);
    Frame f;
    CHECK(sendFrame(late.fd(), makeGatewayHeartbeat(1)) && readFrame(late.fd(), f) &&
              f.r.type == kError, "heartbeat before login");
    CHECK(late.sendLogin("maker", "m-secret", 2) && readFrame(late.fd(), f) && f.r.type == kAck,
          "login after a refused heartbeat");
    CHECK(sendFrame(late.fd(), makeGatewayHeartbeat(3)) && readFrame(late.fd(), f) &&
              isHeartbeatAck(f, 3), "heartbeat after login");
    std::puts("beforeALoginNothingKeepsAConnection passed");
}

// An order whose step end is held is not answered yet; a heartbeat behind it
// waits for it, while another session's is answered at once.
void itsAckKeepsRequestOrder() {
    std::promise<void> release;
    std::shared_future<void> released = release.get_future().share();
    Venue v(/*idleSeconds=*/60, true, [released](size_t) { released.wait(); });
    Session maker(v.port(), "maker", "m-secret");
    Session other(v.port(), "maker", "m-secret");
    const uint64_t order = maker.nextRequestId++;
    const uint64_t heartbeat = maker.nextRequestId++;
    CHECK(maker.c.sendOrderV2(rest(1), order), "send order");
    CHECK(sendFrame(maker.c.fd(), makeGatewayHeartbeat(heartbeat)), "send heartbeat");
    // Two round trips of the event thread: it has read both by now.
    beat(other);
    beat(other);
    release.set_value();
    CHECK(maker.answer().header.clientRequestId == order,
          "the heartbeat was answered before the order sent ahead of it");
    CHECK(isHeartbeatAck(maker.answer(), heartbeat), "the heartbeat behind an order");
    std::puts("itsAckKeepsRequestOrder passed");
}

// A frame that is not quite a heartbeat closes the connection, as any
// malformed frame does.
void malformedHeartbeatsAreRefused() {
    Venue v(/*idleSeconds=*/60);
    const auto refused = [&](const void* bytes, size_t n, const char* why) {
        Session s(v.port(), "maker", "m-secret");
        const uint32_t len = htonl(static_cast<uint32_t>(n));
        CHECK(sendAll(s.c.fd(), &len, sizeof len) && sendAll(s.c.fd(), bytes, n), "send");
        const Frame f = s.answer();
        std::printf("  %s: %s\n", why, f.r.errorMessage);
        CHECK(f.r.type == kError && std::strstr(f.r.errorMessage, "Invalid gateway frame"), why);
        Frame after;
        CHECK(!readFrame(s.c.fd(), after), "the connection stayed up after a malformed frame");
    };
    GatewayRequestV2 withOrder{};
    withOrder.header.flags = GATEWAY_FLAG_HEARTBEAT;
    refused(&withOrder, sizeof withOrder, "a heartbeat carrying an order");
    GatewayHeartbeatV2 claims = makeGatewayHeartbeat(1);
    claims.header.payloadSize = 8;
    refused(&claims, sizeof claims, "a heartbeat claiming a payload it does not carry");
    GatewayLoginV2 login = makeGatewayLogin("maker", "m-secret", 1);
    login.header.flags |= GATEWAY_FLAG_HEARTBEAT;
    refused(&login, sizeof login, "a login that is also a heartbeat");
    GatewayResumeV2 resume = makeGatewayResume(kMaker, 0, 1);
    resume.header.flags |= GATEWAY_FLAG_HEARTBEAT;
    refused(&resume, sizeof resume, "a resume that is also a heartbeat");
    GatewayHeartbeatV2 order = makeGatewayHeartbeat(1);
    order.header.flags = 0;
    refused(&order, sizeof order, "an order with no payload");
    std::puts("malformedHeartbeatsAreRefused passed");
}

}  // namespace

// An argument names one case, to run it alone.
int main(int argc, char** argv) {
    const std::string only = argc > 1 ? argv[1] : "";
    if (only.empty() || only == "keeps") aBeatingSessionOutlivesASilentOne();
    if (only.empty() || only == "noauth") withoutAuthItKeepsASessionToo();
    if (only.empty() || only == "prelogin") beforeALoginNothingKeepsAConnection();
    if (only.empty() || only == "order") itsAckKeepsRequestOrder();
    if (only.empty() || only == "malformed") malformedHeartbeatsAreRefused();
    std::puts("GatewayHeartbeatTest passed");
    return 0;
}
