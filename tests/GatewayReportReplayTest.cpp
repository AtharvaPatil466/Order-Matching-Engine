// GatewayReportReplayTest — a participant that comes back hears what it missed
// (lane dropcopy; "Report streams" in include/TcpGateway.h).
//
// Before, an execution report for a participant with no live session was
// dropped and counted, and a session reaped for not reading lost what was
// queued for it: nothing replayed either on reconnect, across a restart, or to
// anyone else. Each case runs OrderEngine's shape (an async engine behind
// TcpGateway with execution reports on) with participant auth and a report
// store.

#include "GatewayTestClient.h"
#include "MatchingEngine.h"
#include "ParticipantAuth.h"
#include "TempPath.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

#include <unistd.h>

using namespace OrderMatcher;

namespace {

#define CHECK(cond, what)                                                           \
    do {                                                                            \
        if (!(cond)) {                                                              \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, (what));   \
            std::abort();                                                           \
        }                                                                           \
    } while (0)

constexpr SymbolId kSym = 0;
constexpr ParticipantId kMaker = 1;
constexpr ParticipantId kTaker = 2;
constexpr auto kAck = GatewayResponse::Type::Ack;
constexpr auto kError = GatewayResponse::Type::Error;
constexpr auto kTrade = GatewayResponse::Type::TradeNotification;
constexpr auto kUpdate = GatewayResponse::Type::OrderUpdateNotification;

OrderRequest limit(ParticipantId p, OrderId id, Side side, Price px, Quantity qty,
                   OrderType type = OrderType::Limit) {
    OrderRequest r{};
    r.type = OrderRequest::Type::NewOrder;
    r.symbolId = kSym;
    r.orderId = id;
    r.participantId = p;
    r.side = side;
    r.price = px;
    r.qty = qty;
    r.orderType = type;
    r.tif = TimeInForce::GTC;
    return r;
}

// One frame off the wire: a plain V2 response, or a tagged report.
struct Frame {
    GatewayResponseHeader header{};
    GatewayResponse r{};
    GatewayReportStream stream{};
    bool tagged{false};
    bool isAnswer() const { return r.type == kAck || r.type == kError; }
};

bool sendAll(int fd, const void* b, size_t n) {
    auto* p = static_cast<const char*>(b);
    while (n) {
        const ssize_t k = ::send(fd, p, n, MSG_NOSIGNAL);
        if (k <= 0) return false;
        p += k;
        n -= static_cast<size_t>(k);
    }
    return true;
}

bool recvAll(int fd, void* b, size_t n) {
    auto* p = static_cast<char*>(b);
    while (n) {
        const ssize_t k = ::recv(fd, p, n, 0);
        if (k <= 0) return false;
        p += k;
        n -= static_cast<size_t>(k);
    }
    return true;
}

template <typename F>
bool sendFrame(int fd, const F& frame) {
    const uint32_t len = htonl(sizeof frame);
    return sendAll(fd, &len, sizeof len) && sendAll(fd, &frame, sizeof frame);
}

bool readFrame(int fd, Frame& f) {
    uint32_t len = 0;
    if (!recvAll(fd, &len, sizeof len)) return false;
    len = ntohl(len);
    f = Frame{};
    if (len == sizeof(GatewayResponseV2)) {
        return recvAll(fd, &f.header, sizeof f.header) && recvAll(fd, &f.r, sizeof f.r) &&
               f.header.flags == 0;
    }
    if (len == sizeof(GatewayStreamReportV2)) {
        f.tagged = true;
        return recvAll(fd, &f.header, sizeof f.header) && recvAll(fd, &f.r, sizeof f.r) &&
               recvAll(fd, &f.stream, sizeof f.stream) &&
               f.header.flags == GATEWAY_RESPONSE_FLAG_STREAM &&
               f.header.payloadSize == sizeof(GatewayResponse) + sizeof(GatewayReportStream);
    }
    return false;
}

// One logged-in session. Answers come back in order; every report that
// arrives on the way is kept.
struct Session {
    TestClient c;
    std::vector<Frame> reports;
    uint64_t nextRequestId{1};

    Session(uint16_t port, const char* user, const char* secret) {
        CHECK(c.connect(port), "connect");
        c.setRecvTimeout(5);
        CHECK(c.sendLogin(user, secret, nextRequestId++), "send login");
        CHECK(answer().r.type == kAck, "login refused");
    }
    Frame answer() {
        Frame f;
        for (;;) {
            CHECK(readFrame(c.fd(), f), "no answer");
            if (f.isAnswer()) return f;
            reports.push_back(f);
        }
    }
    Frame request(const OrderRequest& r) {
        CHECK(c.sendOrderV2(r, nextRequestId++), "send order");
        return answer();
    }
    Frame resume(ParticipantId p, uint64_t afterSeq) {
        CHECK(sendFrame(c.fd(), makeGatewayResume(p, afterSeq, nextRequestId++)), "send resume");
        return answer();
    }
    // Read reports until `pred` holds for one; false when none comes.
    bool await(const std::function<bool(const Frame&)>& pred) {
        for (const auto& f : reports)
            if (pred(f)) return true;
        Frame f;
        while (readFrame(c.fd(), f)) {
            reports.push_back(f);
            if (pred(f)) return true;
        }
        return false;
    }
    // The next `n` reports, after those already kept.
    std::vector<Frame> take(size_t n) {
        std::vector<Frame> got;
        Frame f;
        while (got.size() < n && readFrame(c.fd(), f)) {
            CHECK(!f.isAnswer(), "an answer nobody asked for");
            got.push_back(f);
        }
        return got;
    }
};

auto streamSeq(ParticipantId p, uint64_t seq) {
    return [=](const Frame& f) {
        return f.tagged && f.stream.participant == p && f.stream.streamSeq == seq;
    };
}

struct Venue {
    MatchingEngine engine;
    ParticipantAuth auth;
    TcpGateway gateway{engine};
    explicit Venue(const std::string& store, bool withAuth = true) {
        engine.addSymbol(kSym);
        auth.addCredential("maker", "m-secret", {kMaker});
        auth.addCredential("taker", "t-secret", {kTaker});
        auth.addDropCopyCredential("dc-maker", "d-secret", {kMaker});
        auth.addDropCopyCredential("dc-all", "a-secret", {});
        if (withAuth) gateway.setParticipantAuth(&auth);
        gateway.enableExecutionReports();
        if (!store.empty()) {
            std::string err;
            CHECK(gateway.openReportStore(store, err), err.c_str());
        }
        engine.startAsync(2);
        CHECK(gateway.start(0), "gateway start");
    }
    ~Venue() {
        gateway.stop();
        engine.stopAsync();
    }
    uint16_t port() const { return gateway.port(); }
    // Bounded wait for the gateway to have stored `n` reports in all.
    void awaitStored(uint64_t n) {
        for (int i = 0; i < 2000 && gateway.reportsStored() < n; ++i) usleep(5 * 1000);
        CHECK(gateway.reportsStored() >= n, "reports never reached the store");
    }
    void awaitClients(size_t n) {
        for (int i = 0; i < 2000 && gateway.clientCount() != n; ++i) usleep(5 * 1000);
        CHECK(gateway.clientCount() == n, "the gateway never saw the session go");
    }
};

std::string freshStore(const char* name) {
    const std::string path = uniqueTempPath(name);
    std::filesystem::remove(path);
    return path;
}

// A participant rests an order and goes; the order trades and is cancelled;
// it comes back asking to resume and gets exactly those two reports, in
// order, once, then its live reports carry on from the next number.
void reconnectReplaysWhatWasMissed() {
    const std::string store = freshStore("replay_reconnect.reports");
    Venue v(store);
    {
        Session maker(v.port(), "maker", "m-secret");
        const Frame ack = maker.resume(kMaker, 0);
        CHECK(ack.r.type == kAck, "resume refused on a gateway with a store");
        CHECK(ack.r.sequenceId == 0, "a new stream does not end at 0");
        CHECK(maker.request(limit(kMaker, 1, Side::Sell, 100, 10)).r.type == kAck, "rest");
        CHECK(maker.await(streamSeq(kMaker, 1)), "the rest was not report 1 of the stream");
        CHECK(maker.reports.back().r.type == kUpdate &&
                  maker.reports.back().r.orderUpdate.status == OrderStatus::Accepted,
              "report 1 is not the Accepted");
    }
    v.awaitClients(0);

    // Missed: a fill and the kill switch's cancel. The taker logged in the old
    // way and gets the old, untagged frames.
    Session taker(v.port(), "taker", "t-secret");
    CHECK(taker.request(limit(kTaker, 1, Side::Buy, 100, 4)).r.type == kAck, "cross");
    CHECK(taker.await([](const Frame& f) { return f.r.type == kTrade; }), "taker fill");
    for (const Frame& f : taker.reports) CHECK(!f.tagged, "an old-style session got a tagged frame");
    const uint64_t stored = v.gateway.reportsStored();
    v.engine.killSwitch(kMaker);
    v.awaitStored(stored + 1);

    Session back(v.port(), "maker", "m-secret");
    const Frame ack = back.resume(kMaker, 1);
    CHECK(ack.r.type == kAck, "resume refused");
    CHECK(ack.r.sequenceId == 3, "the stream should end at 3: Accepted, fill, cancel");
    const std::vector<Frame> missed = back.take(2);
    CHECK(missed.size() == 2, "the missed reports never came");
    CHECK(missed[0].tagged && missed[0].stream.participant == kMaker &&
              missed[0].stream.streamSeq == 2 && missed[0].r.type == kTrade &&
              missed[0].r.orderId == 1 && missed[0].r.orderUpdate.filledQty == 4 &&
              missed[0].r.orderUpdate.remainingQty == 6,
          "report 2 is not the fill");
    CHECK(missed[1].stream.streamSeq == 3 && missed[1].r.type == kUpdate &&
              missed[1].r.orderUpdate.status == OrderStatus::Cancelled,
          "report 3 is not the cancel");

    // Live from 4, nothing replayed twice.
    CHECK(back.request(limit(kMaker, 2, Side::Sell, 105, 1)).r.type == kAck, "rest 2");
    CHECK(back.await([](const Frame&) { return true; }), "no live report");
    CHECK(back.reports.size() == 1 && back.reports[0].stream.streamSeq == 4 &&
              back.reports[0].r.orderId == 2,
          "after the replay the next report must be number 4, live");
    std::filesystem::remove(store);
    std::puts("reconnectReplaysWhatWasMissed passed");
}

// The stream survives a restart: what was stored before it is replayed after
// it, and numbering carries on.
void restartKeepsTheStream() {
    const std::string store = freshStore("replay_restart.reports");
    {
        Venue v(store);
        Session maker(v.port(), "maker", "m-secret");
        Session taker(v.port(), "taker", "t-secret");
        CHECK(maker.request(limit(kMaker, 1, Side::Sell, 100, 10)).r.type == kAck, "rest");
        CHECK(taker.request(limit(kTaker, 1, Side::Buy, 100, 3)).r.type == kAck, "cross");
        CHECK(maker.await([](const Frame& f) { return f.r.type == kTrade; }), "maker fill");
    }
    Venue v(store);
    Session maker(v.port(), "maker", "m-secret");
    const Frame ack = maker.resume(kMaker, 0);
    CHECK(ack.r.type == kAck, "resume refused after a restart");
    CHECK(ack.r.sequenceId == 2, "the restart lost the stream (expected 2 reports)");
    const std::vector<Frame> got = maker.take(2);
    CHECK(got.size() == 2 && got[0].stream.streamSeq == 1 && got[1].stream.streamSeq == 2,
          "the reports from before the restart were not replayed in order");
    CHECK(got[0].r.orderUpdate.status == OrderStatus::Accepted && got[1].r.type == kTrade &&
              got[1].r.orderUpdate.filledQty == 3,
          "replayed reports differ from what was sent");
    CHECK(maker.request(limit(kMaker, 2, Side::Sell, 101, 1)).r.type == kAck, "rest 2");
    CHECK(maker.await(streamSeq(kMaker, 3)), "numbering did not carry on across the restart");
    std::filesystem::remove(store);
    std::puts("restartKeepsTheStream passed");
}

// A session reaped for not reading gets everything it missed when it comes
// back, paced: the backlog is over a MiB, the size that got it reaped.
void reapedSessionCatchesUp() {
    const std::string store = freshStore("replay_reaped.reports");
    Venue v(store);
    TestClient slow;
    CHECK(slow.connect(v.port(), /*rcvBuf=*/4096), "connect");
    slow.setRecvTimeout(5);
    Frame f;
    CHECK(slow.sendLogin("maker", "m-secret", 1) && readFrame(slow.fd(), f) && f.r.type == kAck,
          "login");
    CHECK(sendFrame(slow.fd(), makeGatewayResume(kMaker, 0, 2)) && readFrame(slow.fd(), f) &&
              f.r.type == kAck,
          "resume refused");
    CHECK(slow.sendOrderV2(limit(kMaker, 1, Side::Sell, 100, 1'000'000), 3), "rest");
    while (readFrame(slow.fd(), f) && !f.isAnswer()) {}
    CHECK(f.r.type == kAck, "rest refused");
    // From here `slow` reads nothing; every IOC is a fill it is told of. The
    // taker pipelines them, so a pass runs many and syncs the store once.
    Session taker(v.port(), "taker", "t-secret");
    int fills = 0;
    const auto burst = [&] {
        constexpr int kBurst = 200;
        for (int i = 0; i < kBurst; ++i)
            CHECK(taker.c.sendOrderV2(limit(kTaker, 1 + fills + i, Side::Buy, 100, 1, OrderType::IOC),
                                      taker.nextRequestId++),
                  "send IOC");
        for (int i = 0; i < kBurst; ++i) CHECK(taker.answer().r.type == kAck, "IOC");
        fills += kBurst;
        taker.reports.clear();
    };
    while (v.gateway.clientCount() == 2 && fills < 100'000) burst();
    CHECK(v.gateway.clientCount() == 1, "the slow session was never reaped");
    const int beforeReap = fills;
    for (int i = 0; i < 5; ++i) burst();   // and more while it is away
    std::printf("  reaped within %d fills; %d in all\n", beforeReap, fills);
    // Every fill is stored once the taker hears of its last one.
    CHECK(taker.await([&](const Frame& f) { return f.r.orderId == static_cast<OrderId>(fills); }),
          "the last fill");
    slow.disconnect();

    Session back(v.port(), "maker", "m-secret");
    const Frame ack = back.resume(kMaker, 1);
    CHECK(ack.r.type == kAck, "resume refused");
    CHECK(ack.r.sequenceId == static_cast<uint64_t>(1 + fills), "the stream lost reports");
    uint64_t expect = 2;
    Quantity cum = 0;
    for (Frame g; expect <= ack.r.sequenceId;) {
        CHECK(readFrame(back.c.fd(), g), "the replay stopped: was the session reaped again?");
        CHECK(g.tagged && g.stream.participant == kMaker && g.stream.streamSeq == expect,
              "a gap, a repeat or a reorder in the replay");
        CHECK(g.r.type == kTrade && g.r.orderUpdate.filledQty == cum + 1, "a fill out of order");
        cum = g.r.orderUpdate.filledQty;
        ++expect;
    }
    CHECK(v.gateway.clientCount() == 2, "the replay got the session reaped");
    CHECK(taker.request(limit(kTaker, 999'999, Side::Buy, 100, 1, OrderType::IOC)).r.type == kAck,
          "IOC");
    CHECK(back.await(streamSeq(kMaker, expect)), "no live fill after the replay");
    std::filesystem::remove(store);
    std::puts("reapedSessionCatchesUp passed");
}

// A drop copy hears every report of the participants it covers, tagged with
// participant and number, live and on resume, and sends no order.
void dropCopySeesCoveredParticipants() {
    const std::string store = freshStore("replay_dropcopy.reports");
    Venue v(store);
    Session all(v.port(), "dc-all", "a-secret");
    Session dcMaker(v.port(), "dc-maker", "d-secret");
    {
        Session maker(v.port(), "maker", "m-secret");
        Session taker(v.port(), "taker", "t-secret");
        CHECK(maker.request(limit(kMaker, 1, Side::Sell, 100, 10)).r.type == kAck, "rest");
        CHECK(taker.request(limit(kTaker, 1, Side::Buy, 100, 4)).r.type == kAck, "cross");
    }
    CHECK(all.await(streamSeq(kMaker, 2)), "drop copy of all: the maker's fill");
    CHECK(all.await(streamSeq(kTaker, 1)), "drop copy of all: the taker's fill");
    const Frame* takerFill = nullptr;
    for (const Frame& f : all.reports)
        if (f.stream.participant == kTaker && f.r.type == kTrade) takerFill = &f;
    CHECK(takerFill && takerFill->r.trade.buyerId == kTaker && takerFill->r.orderId == 1,
          "the taker's fill as the drop copy sees it");
    CHECK(dcMaker.await(streamSeq(kMaker, 2)), "drop copy of the maker: its fill");
    for (const Frame& f : dcMaker.reports)
        CHECK(f.stream.participant == kMaker, "a drop copy heard a participant it does not cover");

    // Orders are refused; the session stays.
    const Frame refused = all.request(limit(kMaker, 9, Side::Sell, 100, 1));
    CHECK(refused.r.type == kError && std::strstr(refused.r.errorMessage, "drop-copy"),
          "a drop copy sent an order");
    OrderRequest kill{};
    kill.type = OrderRequest::Type::KillSwitch;
    kill.participantId = kMaker;
    CHECK(all.request(kill).r.type == kError, "a drop copy pulled a kill switch");
    CHECK(dcMaker.resume(kTaker, 0).r.type == kError, "resumed a participant it does not cover");

    // Away and back: it resumes like any session.
    dcMaker.c.disconnect();
    v.awaitClients(1);
    {
        Session maker(v.port(), "maker", "m-secret");
        CHECK(maker.request(limit(kMaker, 2, Side::Sell, 101, 1)).r.type == kAck, "rest 2");
    }
    CHECK(all.await(streamSeq(kMaker, 3)), "drop copy of all: the second rest");
    Session again(v.port(), "dc-maker", "d-secret");
    const Frame ack = again.resume(kMaker, 2);
    CHECK(ack.r.type == kAck && ack.r.sequenceId == 3, "a drop copy could not resume");
    const std::vector<Frame> got = again.take(1);
    CHECK(got.size() == 1 && got[0].stream.streamSeq == 3 && got[0].r.orderId == 2,
          "the drop copy's resume");
    CHECK(v.gateway.dropCopySessions() == 2, "drop-copy sessions gauge");
    std::filesystem::remove(store);
    std::puts("dropCopySeesCoveredParticipants passed");
}

// What a client can see go wrong, the connection staying up each time.
void resumeRefusals() {
    const std::string store = freshStore("replay_refusals.reports");
    {
        Venue v(store);
        Session maker(v.port(), "maker", "m-secret");
        CHECK(maker.request(limit(kMaker, 1, Side::Sell, 100, 10)).r.type == kAck, "rest");
        CHECK(maker.await([](const Frame&) { return true; }), "a report");
        const Frame past = maker.resume(kMaker, 5);
        CHECK(past.r.type == kError && std::strstr(past.r.errorMessage, "beyond"),
              "a resume point beyond the end was not refused");
        std::printf("  beyond the end: %s\n", past.r.errorMessage);
        CHECK(maker.resume(kTaker, 0).r.type == kError, "resumed another participant");
        CHECK(maker.resume(kMaker, 1).r.type == kAck, "the session did not survive its refusals");
    }
    std::filesystem::remove(store);
    {
        Venue v("");   // no store
        Session maker(v.port(), "maker", "m-secret");
        const Frame r = maker.resume(kMaker, 0);
        CHECK(r.r.type == kError && std::strstr(r.r.errorMessage, "store"),
              "resume without a store was not refused");
    }
    {
        Venue v(store, /*withAuth=*/false);   // sessions only claim participants
        TestClient c;
        CHECK(c.connect(v.port()), "connect");
        c.setRecvTimeout(5);
        Frame f;
        CHECK(sendFrame(c.fd(), makeGatewayResume(kMaker, 0, 1)) && readFrame(c.fd(), f) &&
                  f.r.type == kError && std::strstr(f.r.errorMessage, "auth"),
              "resume without participant auth was not refused");
    }
    std::filesystem::remove(store);
    std::puts("resumeRefusals passed");
}

}  // namespace

// An argument names one case, to run it alone.
int main(int argc, char** argv) {
    const std::string only = argc > 1 ? argv[1] : "";
    if (only.empty() || only == "reconnect") reconnectReplaysWhatWasMissed();
    if (only.empty() || only == "restart") restartKeepsTheStream();
    if (only.empty() || only == "reaped") reapedSessionCatchesUp();
    if (only.empty() || only == "dropcopy") dropCopySeesCoveredParticipants();
    if (only.empty() || only == "refusals") resumeRefusals();
    std::puts("GatewayReportReplayTest passed");
    return 0;
}
