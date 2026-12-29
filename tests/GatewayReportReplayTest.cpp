// GatewayReportReplayTest — a participant that comes back hears what it missed
// (lane dropcopy; "Report streams" in include/TcpGateway.h).
//
// Before, an execution report for a participant with no live session was
// dropped and counted, and a session reaped for not reading lost what was
// queued for it: nothing replayed either on reconnect, across a restart, or to
// anyone else. Each case runs OrderEngine's shape (an async engine behind
// TcpGateway with execution reports on) with participant auth and a report
// store.

#include "GatewayStreamClient.h"
#include "MatchingEngine.h"
#include "ParticipantAuth.h"
#include "ReportStore.h"
#include "TempPath.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <chrono>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

#include <csignal>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace OrderMatcher;

namespace {

constexpr SymbolId kSym = 0;
constexpr ParticipantId kMaker = 1;
constexpr ParticipantId kTaker = 2;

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

struct Venue {
    MatchingEngine engine;
    ParticipantAuth auth;
    TcpGateway gateway{engine};
    explicit Venue(const std::string& store, bool withAuth = true, int idleSeconds = 60) {
        gateway.setIdleTimeout(std::chrono::seconds(idleSeconds));
        engine.addSymbol(kSym);
        auth.addCredential("maker", "m-secret", {kMaker});
        auth.addCredential("taker", "t-secret", {kTaker});
        auth.addCredential("firm", "f-secret", {kMaker, kTaker});
        auth.addCredential("twice", "w-secret", {kMaker, kMaker});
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
// back, paced: its backlog is bigger than what got it reaped.
// A session owed more reports than its output holds is sent the rest from the
// store as it reads, and so is one that comes back to a long backlog.
void burstIsPaced() {
    const std::string store = freshStore("replay_burst.reports");
    Venue v(store);
    TestClient slow;
    CHECK(slow.connect(v.port(), /*rcvBuf=*/4096), "connect");
    slow.setRecvTimeout(5);
    Frame f;
    // Both sides' reports, so it overflows in fewer fills.
    CHECK(slow.sendLogin("firm", "f-secret", 1) && readFrame(slow.fd(), f) && f.r.type == kAck,
          "login");
    CHECK(sendFrame(slow.fd(), makeGatewayResume(kMaker, 0, 2)) && readFrame(slow.fd(), f) &&
              f.r.type == kAck,
          "resume refused");
    CHECK(slow.sendOrderV2(limit(kMaker, 1, Side::Sell, 100, 1'000'000), 3), "rest");
    uint64_t next[3] = {0, 1, 1};   // the next number of each participant's stream
    while (readFrame(slow.fd(), f) && !f.isAnswer()) ++next[f.stream.participant];
    CHECK(f.r.type == kAck, "rest refused");
    // From here `slow` reads nothing; every IOC is a fill it is told of. The
    // taker pipelines them and does not wait for its reports, so on a slow disk
    // it is owed thousands at once itself.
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
    };
    // Four times what fills the gateway's 1 MiB and a Mac's socket buffers. A
    // Linux kernel can buffer tens of MB for a socket that is not read; there
    // nothing may be left to pace, and the line printed below says so.
    while (fills < 4800) burst();
    // Every fill is stored once the taker hears of a report released after
    // its last one: the store syncs in release order, one batch at a time, off
    // the event thread, and a batch can end inside one request's reports.
    constexpr OrderId kMarker = 900'000;   // rests below the maker's sell
    CHECK(taker.request(limit(kTaker, kMarker, Side::Buy, 99, 1)).r.type == kAck, "marker");
    CHECK(taker.await([&](const Frame& f) { return f.r.orderId == kMarker; }), "marker's report");
    CHECK(v.gateway.clientCount() == 2, "a burst of reports got the session cut off");

    // Now it reads: every report of both streams, once and in order.
    size_t frames = 0;
    for (; next[kMaker] <= static_cast<uint64_t>(1 + fills); ++frames) {
        CHECK(readFrame(slow.fd(), f), "the reports stopped");
        CHECK(f.tagged && f.stream.streamSeq == next[f.stream.participant]++,
              "a gap, a repeat or a reorder in the reports");
    }
    std::printf("  %zu frames read late, %llu reports paced from the store\n", frames,
                static_cast<unsigned long long>(v.gateway.reportsReplayed()));
    slow.disconnect();
    v.awaitClients(1);

    // It resumes and reads nothing for a while: a replay not paced to the
    // session's output would send the whole backlog and get it reaped.
    Session back(v.port(), "maker", "m-secret", /*rcvBuf=*/4096);
    const Frame ack = back.resume(kMaker, 1);
    CHECK(ack.r.type == kAck, "resume refused");
    CHECK(ack.r.sequenceId == static_cast<uint64_t>(1 + fills), "the stream lost reports");
    for (uint64_t seen = ~0ull; seen != v.gateway.reportsReplayed();) {
        seen = v.gateway.reportsReplayed();
        usleep(100 * 1000);
    }
    CHECK(v.gateway.clientCount() == 2, "the replay got the session reaped");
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
    std::puts("burstIsPaced passed");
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

// With credentials: each report reaches every session whose credential covers
// its participant, once, whatever sessions came, went, or logged in again as
// somebody else.
void routingFollowsLogins() {
    const std::string store = freshStore("replay_routing.reports");
    Venue v(store);
    const auto rest = [](ParticipantId p, OrderId id) { return limit(p, id, Side::Buy, 50, 1); };
    const auto accepted = [](OrderId id) {
        return [id](const Frame& f) { return f.r.type == kUpdate && f.r.orderId == id; };
    };
    const auto times = [&](const Session& s, OrderId id) {
        return std::count_if(s.reports.begin(), s.reports.end(), accepted(id));
    };
    Session maker(v.port(), "maker", "m-secret"), firm(v.port(), "firm", "f-secret");
    Session dcMaker(v.port(), "dc-maker", "d-secret"), all(v.port(), "dc-all", "a-secret");
    {
        Session twice(v.port(), "twice", "w-secret");
        CHECK(maker.request(rest(kMaker, 1)).r.type == kAck, "order 1");
        for (Session* s : {&maker, &firm, &dcMaker, &all, &twice})
            CHECK(s->await(accepted(1)), "a session covering the maker heard nothing");
        CHECK(firm.c.sendLogin("taker", "t-secret") && firm.answer().r.type == kAck, "log in again");
    }
    v.awaitClients(4);
    Session taker(v.port(), "taker", "t-secret");   // on the descriptor `twice` had
    CHECK(maker.request(rest(kMaker, 2)).r.type == kAck, "order 2");
    CHECK(taker.request(rest(kTaker, 3)).r.type == kAck, "order 3");
    CHECK(maker.request(rest(kMaker, 4)).r.type == kAck, "order 4");
    // Order 3's report comes after 2's, and 4's after 3's, so what was not heard
    // by then was not sent.
    CHECK(firm.await(accepted(3)) && taker.await(accepted(3)), "the taker's sessions");
    CHECK(maker.await(accepted(4)) && dcMaker.await(accepted(4)), "the maker's sessions");
    CHECK(all.await(accepted(4)), "the drop copy of all");
    CHECK(times(firm, 2) == 0, "a session heard the login it replaced");
    CHECK(times(taker, 2) == 0, "a session heard the one before it on its descriptor");
    CHECK(times(maker, 3) == 0 && times(dcMaker, 3) == 0, "another participant's report");
    for (OrderId id : {1, 2, 4})
        CHECK(times(maker, id) == 1 && times(dcMaker, id) == 1, "once each");
    for (OrderId id : {1, 2, 3, 4}) CHECK(times(all, id) == 1, "once each, to the drop copy of all");
    CHECK(times(firm, 1) == 1 && times(firm, 3) == 1 && times(taker, 3) == 1, "once each");
    std::filesystem::remove(store);
    std::puts("routingFollowsLogins passed");
}

// A drop copy has nothing to send, so silence is not a sign that it has gone.
void quietDropCopyStays() {
    Venue v("", true, /*idleSeconds=*/2);
    Session dropCopy(v.port(), "dc-all", "a-secret");
    Session silent(v.port(), "maker", "m-secret");
    // The maker, silent for less time than the drop copy, is cut: the idle
    // timeout works, and an equally idle drop copy would be gone by now too.
    v.awaitClients(1);
    Session maker(v.port(), "maker", "m-secret");
    CHECK(maker.request(limit(kMaker, 1, Side::Sell, 100, 10)).r.type == kAck, "rest");
    CHECK(dropCopy.await([](const Frame& f) { return f.stream.participant == kMaker; }),
          "a drop copy that only listens was cut as idle");
    std::puts("quietDropCopyStays passed");
}

// Pacing does not keep a session that reads nothing: one that takes no byte of
// what it is owed for the idle timeout is cut, a drop copy too.
void unreadSessionIsCut() {
    const std::string store = freshStore("replay_unread.reports");
    Venue v(store, true, /*idleSeconds=*/2);
    Session listening(v.port(), "dc-maker", "d-secret");
    Session unread(v.port(), "dc-all", "a-secret", /*rcvBuf=*/4096);
    Session taker(v.port(), "taker", "t-secret");
    // Far more than any kernel buffers here is not certain, so ask for it in
    // rounds, and give up on the case where the kernel takes everything.
    OrderId id = 1;
    for (int round = 0; round < 60 && v.gateway.clientCount() == 3; ++round) {
        for (int i = 0; i < 200; ++i)
            CHECK(taker.c.sendOrderV2(limit(kTaker, id++, Side::Buy, 100, 1, OrderType::IOC),
                                      taker.nextRequestId++), "send IOC");
        for (int i = 0; i < 200; ++i) CHECK(taker.answer().r.type == kAck, "IOC");
        CHECK(taker.await([&](const Frame& f) { return f.r.orderId == id - 1; }), "last report");
        taker.reports.clear();
        usleep(100 * 1000);
    }
    const bool cut = v.gateway.clientCount() == 2;
    std::printf("  a session that reads nothing: %s\n", cut ? "cut" : "not tested, the kernel took it all");
#ifdef __APPLE__
    CHECK(cut, "a session that reads nothing was kept");
#endif
    Session maker(v.port(), "maker", "m-secret");
    CHECK(maker.request(limit(kMaker, 1, Side::Sell, 100, 10)).r.type == kAck, "rest");
    CHECK(listening.await([](const Frame& f) { return f.stream.participant == kMaker; }),
          "a drop copy with nothing to read was cut");
    std::filesystem::remove(store);
    std::puts("unreadSessionIsCut passed");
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

// ── A store that cannot write ───────────────────────────────────────────────
//
// RLIMIT_FSIZE in a child, as GatewayExecutionReportTest's `durable` case: the
// store holds its header and the rest's Accepted, and the fill's records are
// the write it refuses. Nobody may hear of the fill (a client would hold a
// number no restart can send again), and the port takes nothing more.

enum Code : int { kOk = 0, kSetup = 90, kNotFailed, kMakerTold, kTakerTold, kNotRefused };

int storeFullChild(const std::string& store) {
    std::signal(SIGXFSZ, SIG_IGN);
    Venue v(store);
    const rlim_t cap = ReportStore::kHeaderBytes + ReportStore::kRecordBytes +
                       ReportStore::kRecordBytes / 2;
    const struct rlimit rl{cap, cap};
    if (setrlimit(RLIMIT_FSIZE, &rl) != 0) return kSetup;
    Session maker(v.port(), "maker", "m-secret");
    Session taker(v.port(), "taker", "t-secret");
    if (maker.resume(kMaker, 0).r.type != kAck) return kSetup;
    if (maker.request(limit(kMaker, 1, Side::Sell, 100, 10)).r.type != kAck) return kSetup;
    if (!maker.await(streamSeq(kMaker, 1))) return kSetup;
    if (taker.request(limit(kTaker, 1, Side::Buy, 100, 4)).r.type != kAck) return kSetup;
    for (int i = 0; i < 2000 && !v.gateway.reportStoreFailed(); ++i) usleep(5 * 1000);
    if (!v.gateway.reportStoreFailed()) return kNotFailed;
    maker.c.setRecvTimeout(1);
    taker.c.setRecvTimeout(1);
    if (maker.await([](const Frame& f) { return f.r.type == kTrade; })) return kMakerTold;
    if (taker.await([](const Frame& f) { return f.r.type == kTrade; })) return kTakerTold;
    taker.c.setRecvTimeout(5);
    const Frame next = taker.request(limit(kTaker, 2, Side::Buy, 90, 1));
    if (next.r.type != kError || !std::strstr(next.r.errorMessage, "report store failed"))
        return kNotRefused;
    return kOk;
}

void fullStoreWithholdsAndRefuses() {
    const std::string store = freshStore("replay_full.reports");
    std::fflush(nullptr);
    const pid_t pid = fork();
    if (pid == 0) _exit(storeFullChild(store));
    int status = 0;
    waitpid(pid, &status, 0);
    const int rc = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    std::printf("  store write refused: child exit %d\n", rc);
    CHECK(rc != kMakerTold && rc != kTakerTold, "a fill the store could not hold was sent");
    CHECK(rc != kNotRefused, "the port took a request after its store failed");
    CHECK(rc == kOk, "the full-store child failed");
    // What was stored before the failure is whole, and the next run starts after it.
    ReportStore after;
    std::string err;
    CHECK(after.open(store, err), err.c_str());
    CHECK(after.last(kMaker) == 1 && after.reportsStored() == 1, "the failed write left a record");
    std::filesystem::remove(store);
    std::puts("fullStoreWithholdsAndRefuses passed");
}

}  // namespace

// An argument names one case, to run it alone.
int main(int argc, char** argv) {
    const std::string only = argc > 1 ? argv[1] : "";
    if (only.empty() || only == "reconnect") reconnectReplaysWhatWasMissed();
    if (only.empty() || only == "restart") restartKeepsTheStream();
    if (only.empty() || only == "burst") burstIsPaced();
    if (only.empty() || only == "dropcopy") dropCopySeesCoveredParticipants();
    if (only.empty() || only == "routing") routingFollowsLogins();
    if (only.empty() || only == "idle") quietDropCopyStays();
    if (only.empty() || only == "unread") unreadSessionIsCut();
    if (only.empty() || only == "refusals") resumeRefusals();
    if (only.empty() || only == "storefull") fullStoreWithholdsAndRefuses();
    std::puts("GatewayReportReplayTest passed");
    return 0;
}
