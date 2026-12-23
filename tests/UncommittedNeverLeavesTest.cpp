// UncommittedNeverLeavesTest — nothing tells anyone of a record that no quorum
// has yet (docs/HighAvailability.md 5.2 step 5; phase 2, invariant 1). The commit
// point is moved by hand, the records are on this node's own disk all along, and
// each way out is looked at on its own:
//   answers     an Ack leaves with its own record's commit, not an earlier one's
//   reports     a fill is not sent, stored or replayed before it
//   dropcopy    nor to a drop copy
//   itch        nor to the market-data feed: no datagram leaves
//   kill        a kill switch's answer waits for the cancels it caused
//   refused     an order on disk is never answered with a later one's disk error
//   limits      waiting is bounded per session and in all
//   checkpoint  a checkpoint covers no uncommitted record
//   stop        a stop answers what a quorum takes in time, and nothing else
//   readyz      a lost quorum shows on /readyz and in the gauges
//   refusal     no order port without the report store the gate needs
//   flow        a random flow under a commit point that lags at random

#include "GatewayProcess.h"   // httpGet
#include "QuorumGate.h"
#include "QuorumVenue.h"

#include <csignal>
#include <map>
#include <random>
#include <sys/resource.h>
#include <sys/wait.h>

using namespace OrderMatcher;
using namespace quorumtest;

namespace {

bool isFill(const Frame& f) { return f.r.type == kTrade; }

void answers() {
    Venue v("answers");
    v.start();
    Session maker(v.port(), "maker", "m-secret");
    uint64_t at[3];
    for (OrderId id = 1; id <= 3; ++id) {
        CHECK(maker.c.sendOrderV2(limit(kMaker, id, Side::Buy, 900 + static_cast<Price>(id), 5), 100 + id),
              "send");
        at[id - 1] = v.settle(v.engine.durableIndex() + 1);
        CHECK(quiet(maker), "an answer left before a quorum had its record");
    }
    CHECK(v.gateway.answersWaiting() == 3 && v.gateway.recordsUncommitted() == at[2], "and it is shown");
    for (OrderId id = 1; id <= 3; ++id) {
        v.commit.advanceTo(at[id - 1]);
        const Frame f = maker.answer();
        CHECK(f.r.type == kAck && f.r.orderId == id && f.header.clientRequestId == 100 + id, "its own Ack");
        CHECK(maker.await([&](const Frame& r) { return r.r.type == kUpdate && r.r.orderId == id; }),
              "its report follows");
        (void)v.settle();
        CHECK(quiet(maker), "the next one's answer left with it");
    }
    CHECK(v.gateway.answersWaiting() == 0 && v.gateway.recordsUncommitted() == 0, "nothing waits");
    std::puts("PASS answers");
}

// The maker's order rests, committed; the taker's fill of it is not.
void reportsAndTheirStore() {
    Venue v("reports");
    v.start();
    Session maker(v.port(), "maker", "m-secret"), taker(v.port(), "taker", "t-secret");
    CHECK(maker.c.sendOrderV2(limit(kMaker, 1, Side::Sell, 1000, 5), 10), "send");
    v.commitAll();
    CHECK(maker.answer().r.type == kAck && maker.await([](const Frame& f) { return f.r.type == kUpdate; }),
          "the rest");
    until([&] { return v.gateway.reportsStored() == 1; });
    CHECK(taker.c.sendOrderV2(limit(kTaker, 1, Side::Buy, 1000, 5), 10), "send");
    const uint64_t fill = v.settle(v.engine.durableIndex() + 1);
    CHECK(quiet(maker), "a fill was told before a quorum had it");
    CHECK(v.gateway.reportsStored() == 1, "it was stored: a restart, or a resume, would tell it");
    const Frame end = maker.resume(kMaker, 0);
    CHECK(end.r.type == kAck && end.r.sequenceId == 1, "a resume ends before it");
    CHECK(maker.await(streamSeq(kMaker, 1)), "and replays what is committed");
    (void)v.settle();
    CHECK(quiet(maker), "and no more");
    v.commit.advanceTo(fill);
    CHECK(maker.await(isFill) && taker.answer().r.type == kAck && taker.await(isFill), "both hear of it");
    std::puts("PASS reports");
}

void dropCopies() {
    Venue v("dropcopy");
    v.start();
    Session maker(v.port(), "maker", "m-secret"), all(v.port(), "dc-all", "a-secret");
    CHECK(maker.c.sendOrderV2(limit(kMaker, 1, Side::Sell, 1000, 5), 10), "send");
    (void)v.settle();
    CHECK(quiet(all), "a drop copy heard of a record before a quorum had it");
    v.commitAll();
    CHECK(all.await(streamSeq(kMaker, 1)), "then it does");
    std::puts("PASS drop copies");
}

void itch() {
    Venue v("itch");
    v.start();
    Session maker(v.port(), "maker", "m-secret");
    const uint64_t before = v.feed->messagesSent(), datagrams = v.feed->datagramsSent();
    CHECK(maker.c.sendOrderV2(limit(kMaker, 1, Side::Sell, 1000, 5), 10), "send");
    const uint64_t rest = v.settle();
    CHECK(v.feed->messagesSent() == before && v.feed->datagramsSent() == datagrams &&
              v.subscriber.take().empty(), "market data left before a quorum had its record");
    v.commit.advanceTo(rest);
    CHECK(v.subscriber.await(1) == "A", "then the order is added");
    CHECK(maker.c.sendOrderV2(limit(kMaker, 2, Side::Buy, 1000, 5), 11), "send");   // STP or a trade
    (void)v.settle(rest + 1);
    CHECK(v.subscriber.take().empty(), "and what follows waits in its turn");
    v.commitAll();
    CHECK(!v.subscriber.await(1).empty(), "then goes");
    std::puts("PASS itch");
}

void killSwitch() {
    Venue v("kill");
    v.start();
    Session maker(v.port(), "maker", "m-secret");
    CHECK(maker.c.sendOrderV2(limit(kMaker, 1, Side::Sell, 1000, 5), 10), "send");
    const uint64_t rest = v.settle();
    v.commit.advanceTo(rest);
    CHECK(maker.answer().r.type == kAck, "rest");
    OrderRequest kill{};
    kill.type = OrderRequest::Type::KillSwitch;
    kill.participantId = kMaker;
    maker.reports.clear();
    CHECK(maker.await([](const Frame& f) { return f.r.type == kUpdate; }), "Accepted");
    CHECK(maker.c.sendOrderV2(kill, 11), "send");
    const uint64_t killed = v.settle(rest + 1);
    CHECK(quiet(maker), "a kill switch was answered before a quorum had its cancels");
    CHECK(v.gateway.answersWaiting() == 1, "it waits like any answer");
    v.commit.advanceTo(killed);
    const Frame f = maker.answer();
    CHECK(f.r.type == kAck && f.header.clientRequestId == 11, "then it is");
    CHECK(maker.await([](const Frame& r) {
              return r.r.type == kUpdate && r.r.orderUpdate.status == OrderStatus::Cancelled; }), "and told");
    std::puts("PASS kill switch");
}

// The first order is on this disk and waits for a quorum; the disk refuses the
// second. "JournalHalted" is the second's answer alone: the first may commit yet.
int refusedChild() {
    std::signal(SIGXFSZ, SIG_IGN);
    Venue v("refused");
    v.start();
    Session maker(v.port(), "maker", "m-secret");
    CHECK(maker.c.sendOrderV2(limit(kMaker, 1, Side::Buy, 900, 5), 1), "send");
    const uint64_t first = v.settle();
    rlimit was{};
    CHECK(::getrlimit(RLIMIT_FSIZE, &was) == 0, "getrlimit");
    rlimit full = was;
    full.rlim_cur = std::filesystem::file_size(v.files.journal) + 10;
    CHECK(::setrlimit(RLIMIT_FSIZE, &full) == 0, "setrlimit");
    CHECK(maker.c.sendOrderV2(limit(kMaker, 2, Side::Buy, 901, 5), 2), "send");
    until([&] { return v.engine.getJournal()->halted(); });
    v.engine.waitForDrain();
    const uint64_t from = v.passes;
    until([&] { return v.passes >= from + 12; });
    CHECK(quiet(maker), "an order on disk was answered with another's disk error");
    CHECK(::setrlimit(RLIMIT_FSIZE, &was) == 0, "setrlimit back");
    v.commit.advanceTo(first);
    const Frame one = maker.answer(), two = maker.answer();
    CHECK(one.r.type == kAck && one.header.clientRequestId == 1, "the first is acknowledged");
    CHECK(two.r.type == kError && two.r.rejectReason == RejectReason::JournalHalted &&
              two.header.clientRequestId == 2, "the second is refused");
    return 0;
}
void refusedSteps() {
    std::fflush(nullptr);
    const pid_t child = ::fork();
    if (child == 0) ::_exit(refusedChild());
    int status = 0;
    CHECK(::waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0, "child");
    std::puts("PASS refused steps");
}

void limits() {
    {   // one session: it is not read past 256 waiting answers
        Venue v("limit_session");
        v.start();
        Session maker(v.port(), "maker", "m-secret");
        constexpr uint64_t kSent = 700;
        for (uint64_t i = 1; i <= kSent; ++i)
            CHECK(maker.c.sendOrderV2(limit(kMaker, i, Side::Buy, 900, 1), i), "send");
        until([&] { return v.gateway.answersWaiting() == 256; });
        (void)v.settle(256);
        CHECK(v.gateway.answersWaiting() == 256 && v.engine.getSubmittedCount() == 256 && quiet(maker),
              "a session without a quorum is read without bound");
        std::atomic<bool> done{false};
        std::thread quorum([&] {
            while (!done) { v.commit.advanceTo(v.engine.durableIndex()); std::this_thread::yield(); }
        });
        for (uint64_t i = 1; i <= kSent; ++i) {
            const Frame f = maker.answer();
            CHECK(f.r.type == kAck && f.header.clientRequestId == i, "every one, in order, once there is one");
        }
        done = true;
        quorum.join();
    }
    {   // sessions that come and go
        Venue v("limit_all");
        TcpGatewayTestAccess::setMaxHeld(v.gateway, 40);
        v.start();
        uint64_t sent = 0;
        for (int s = 0; s < 30; ++s) {
            Session maker(v.port(), "maker", "m-secret");
            for (int i = 0; i < 4; ++i, ++sent)
                CHECK(maker.c.sendOrderV2(limit(kMaker, sent + 1, Side::Buy, 900, 1), 1), "send");
            (void)v.settle();
        }
        const uint64_t taken = v.engine.getSubmittedCount();
        CHECK(taken < 60, "clients that reconnect make it hold without bound");
        Session taker(v.port(), "taker", "t-secret");
        CHECK(taker.c.sendOrderV2(limit(kTaker, 1, Side::Buy, 900, 1), 7), "send");
        CHECK(taker.answer().r.rejectReason == RejectReason::QueueBackpressure, "refused, and told so");
        v.commitAll();
        (void)v.settle();
        CHECK(taker.c.sendOrderV2(limit(kTaker, 2, Side::Buy, 900, 1), 8), "send");
        (void)v.settle(v.engine.durableIndex() + 1);
        v.commitAll();
        CHECK(taker.answer().r.type == kAck, "and taken again once a quorum is back");
    }
    std::puts("PASS limits");
}

void checkpoints() {
    Venue v("checkpoint");
    v.engine.setCommitWait(std::chrono::milliseconds(20));
    v.start();
    Session maker(v.port(), "maker", "m-secret");
    CHECK(maker.c.sendOrderV2(limit(kMaker, 1, Side::Buy, 900, 5), 1), "send");
    const uint64_t last = v.settle();
    v.engine.checkpoint();
    CHECK(covered(v.files.journal) == 0, "a checkpoint covers a record that may be cut");
    v.commit.advanceTo(last);
    v.engine.checkpoint();
    CHECK(covered(v.files.journal) == last, "and is taken once it cannot be");
    std::puts("PASS checkpoint");
}

void stops() {
    {   // no quorum comes
        Venue v("stop_none");
        v.engine.setCommitWait(std::chrono::milliseconds(20));
        v.start();
        Session maker(v.port(), "maker", "m-secret");
        CHECK(maker.c.sendOrderV2(limit(kMaker, 1, Side::Buy, 900, 5), 1), "send");
        (void)v.settle();
        v.gateway.stop();
        Frame f;
        CHECK(!readFrame(maker.c.fd(), f), "a stop answered what no quorum has");
        (void)v.engine.gracefulShutdown();
        CHECK(covered(v.files.journal) == 0 && v.gateway.reportsStored() == 0, "or kept it as if one had");
        v.stop();
    }
    {   // one does, while it waits
        Venue v("stop_late");
        v.engine.setCommitWait(std::chrono::minutes(5));
        v.start();
        Session maker(v.port(), "maker", "m-secret");
        CHECK(maker.c.sendOrderV2(limit(kMaker, 1, Side::Buy, 900, 5), 1), "send");
        const uint64_t last = v.settle();
        std::thread stopping([&] { v.gateway.stop(); });
        v.commit.advanceTo(last);
        CHECK(maker.answer().r.type == kAck, "what a quorum has is answered");
        stopping.join();
        CHECK(v.gateway.reportsStored() == 1, "and its report stored");
        v.stop();
    }
    std::puts("PASS stop");
}

void readiness() {
    Venue v("readyz");
    v.start();
    AdminServer admin(v.engine, 0);
    admin.setAuthDisabled(true);
    showQuorum(admin, v.gateway, v.commit);
    CHECK(admin.start(), "admin");
    const auto ready = [&] { return gwtest::httpGet(admin.port(), "/readyz"); };
    CHECK(ready() == "{\"status\":\"not_ready\"}", "not before it is");
    admin.setReady(true);
    CHECK(ready() == "{\"status\":\"ready\"}", "a quiet venue is ready");
    Session maker(v.port(), "maker", "m-secret");
    CHECK(maker.c.sendOrderV2(limit(kMaker, 1, Side::Buy, 900, 5), 1), "send");
    until([&] { return ready() == "{\"status\":\"no_quorum\"}"; });
    const std::string metrics = gwtest::httpGet(admin.port(), "/metrics");
    CHECK(metrics.find("\"gatewayAnswersWaiting\":1,") != std::string::npos &&
              metrics.find("\"gatewayRecordsUncommitted\":0,") == std::string::npos &&
              metrics.find("\"gatewayCommitStalledMs\":0,") == std::string::npos, metrics.c_str());
    v.commitAll();
    until([&] { return ready() == "{\"status\":\"ready\"}"; });
    CHECK(!gwtest::httpGet(admin.port(), "/book?symbolId=0").empty(), "book");
    v.commit.depose();
    CHECK(ready() == "{\"status\":\"deposed\"}", "deposed");
    CHECK(gwtest::httpGet(admin.port(), "/book?symbolId=0") == "{\"status\":\"deposed\"}",
          "its book may hold what the new primary cuts");
    admin.stop();
    std::puts("PASS readyz");
}

void refusesWithoutAStore() {
    NodeFiles f("nostore");
    CommitPoint commit;
    MatchingEngine engine;
    reportflow::configureNode(engine);
    engine.setCommitPoint(&commit);
    CHECK(reportflow::boot(engine, f.journal, false) == 0, "boot");
    TcpGateway gateway(engine);
    gateway.enableExecutionReports();
    engine.startAsync(1);
    CHECK(!gateway.start(0), "an order port opened that nothing gates");
    engine.stopAsync();
    std::puts("PASS refusal");
}

// Notes how far the commit point is when each event comes.
struct Listener : EventListener {
    const CommitPoint* commit{nullptr};
    std::vector<std::pair<OrderId, uint64_t>> seen;
    void onOrderUpdate(const OrderUpdate& u) override {
        if (u.status == OrderStatus::Accepted) seen.emplace_back(u.orderId, commit->committed());
    }
};

void flow() {
    Listener feed;
    Venue v("flow", true, &feed);
    feed.commit = &v.commit;
    v.start();
    std::atomic<bool> done{false};
    std::thread quorum([&] {
        std::mt19937 rng(7);
        while (!done) {
            const uint64_t c = v.commit.committed(), d = v.engine.durableIndex();
            if (d > c) v.commit.advanceTo(c + 1 + rng() % (d - c));
            std::this_thread::sleep_for(std::chrono::microseconds(rng() % 2000));
        }
        v.commit.advanceTo(v.engine.durableIndex());
    });
    std::map<OrderId, uint64_t> told;   // by venue id: the commit index once its Ack was read
    std::mutex mu;
    const auto client = [&](const char* user, const char* secret, ParticipantId p) {
        Session s(v.port(), user, secret);
        s.c.setRecvTimeout(60);
        std::mt19937 rng(static_cast<uint32_t>(p));
        constexpr uint64_t kOrders = 600, kWindow = 20;
        for (uint64_t sent = 0, got = 0; got < kOrders;) {
            while (sent < kOrders && sent - got < kWindow) {
                ++sent;
                CHECK(s.c.sendOrderV2(limit(p, sent, rng() % 2 ? Side::Buy : Side::Sell,
                                            1000 + static_cast<Price>(rng() % 5), 1 + rng() % 9), sent), "send");
            }
            const Frame f = s.answer();
            const uint64_t now = v.commit.committed();
            ++got;
            CHECK(f.r.type == kAck && f.header.clientRequestId == got, "in order");
            std::lock_guard<std::mutex> lock(mu);
            told[gatewayOrderId(p, got)] = now;
        }
    };
    std::thread a(client, "maker", "m-secret", kMaker), b(client, "taker", "t-secret", kTaker);
    a.join();
    b.join();
    (void)v.settle();
    done = true;
    quorum.join();
    v.stop();
    std::map<OrderId, uint64_t> heard(feed.seen.begin(), feed.seen.end());
    size_t checked = 0;
    for (const JournalEntry& e : reportflow::logOf(v.files.journal)) {
        if (e.entryType != JournalEntry::Type::AddOrder) continue;
        const OrderId id = e.orderId;   // a copy: the record is packed
        const auto it = told.find(id);
        CHECK(it != told.end() && it->second >= e.logIndex, "an Ack was read before its record was committed");
        const auto h = heard.find(id);
        CHECK(h != heard.end() && h->second >= e.logIndex, "a feed heard of an order before it was committed");
        ++checked;
    }
    CHECK(checked == 1200, "every order was looked at");
    std::printf("PASS flow: %zu orders\n", checked);
}

}  // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    const std::string only = argc > 1 ? argv[1] : "";
    const std::pair<const char*, void (*)()> cases[] = {
        {"refused", refusedSteps}, {"answers", answers}, {"reports", reportsAndTheirStore},
        {"dropcopy", dropCopies},  {"itch", itch},       {"kill", killSwitch},
        {"limits", limits},        {"checkpoint", checkpoints}, {"stop", stops},
        {"readyz", readiness},     {"refusal", refusesWithoutAStore}, {"flow", flow}};
    for (const auto& [name, run] : cases)
        if (only.empty() || only == name) run();
    return 0;
}
