// GatewayPipelineTest — the order port's event thread serves every session
// while one session's request waits for its durability (lane pipeline).
//
// WHAT WAS WRONG. On an async engine TcpGateway::processMessage waited in
// engine.waitForDrain() after each accepted request, so the one thread that
// reads, answers and flushes every session sat out that request's journal
// sync, and every other worker's queue with it. With --report-store the same
// thread also ran the store's write and sync once per pass that released
// reports. While either ran, no other session was read or answered.
//
// WHAT IS PINNED. Each case runs OrderEngine's shape (async engine, journal,
// execution reports; Immediate unless it says) and holds threads on latches,
// deterministic:
//   stepEnd: a request on worker 0 is held at its step end, between its
//            journal sync and its release (TcpGatewayTestAccess's step-end
//            window); a request on another symbol, another worker, is
//            answered meanwhile, and the held one once it is let go.
//   store:   the report store's sync is held before it starts (the store-sync
//            window); a second session's request is answered meanwhile, no
//            report reaches a socket before its record is synced, and both
//            sessions' reports arrive once it is let go.
//   resume:  a resume while a sync is held is answered at the stored end, the
//            replay runs meanwhile, and the report being synced reaches the
//            resumed session once, live, after it.
//   order:   one session's answers leave in request order across workers, and
//            a request's report never before its answer.
//   pipelined: 1500 requests in flight on one session, Immediate and group
//            commit: all Acks, in order, reports after their answers.
//   refused: a write the journal refuses (file-size limit) is answered Error
//            (JournalHalted), never Ack, alone or in a shared group commit.
//   lost:    a full report queue drops a burst's step ends, its only synced
//            one among them: every request is answered, once, in order.
//   disconnect: an answer whose session left goes nowhere, not to the
//            session that takes its descriptor.
//   stop:    stop() with a request read and its worker still on it answers
//            it, and sends its stored report, before the close.
//   wedged:  stop() with a worker that does not finish gives up and says so,
//            with a kill switch waiting for that worker too or without. The
//            unfinished request is not answered; a later stop() finishes the job.
//   kill:    a kill switch while a worker does not finish: every other session
//            is answered meanwhile and, without a store, the other worker's
//            cancels are reported;
//            its one Ack comes when the last worker has swept its books. A
//            worker whose ring is full makes it an Error at once, and the
//            other workers' books are swept all the same.
//   storewedged: the same with a report-store sync that does not return: what
//            was acknowledged stays acknowledged, the unsynced report is told to
//            nobody, and a later stop() stores and sends it.
//   checkpoint: a checkpoint falls due while a worker does not finish: the other
//            worker goes on trading, the stall is reported once, and the
//            checkpoint is taken when the worker is back.
//   gone:    a session that is not being read (256 answers waiting) and resets
//            its connection is seen to leave at once; one that only ends its
//            sending side stays and gets its answers.
//   pause:   a session with 256 answers waiting is not read further, and is
//            read again once they have gone out: every request is answered.
//   full:    many sessions pipelining at once fill one worker's ring: what
//            finds no room is answered Error (QueueBackpressure), in its
//            place, every other request Ack, and the book holds the acked
//            orders alone. Another worker's session is answered meanwhile.
// Each case's 5-second receive timeout only turns a hang into a failure.

#include "GatewayStreamClient.h"
#include "MatchingEngine.h"
#include "ParticipantAuth.h"
#include "StallWatch.h"
#include "TempPath.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <csignal>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace OrderMatcher {
struct TcpGatewayTestAccess {
    static void setStepEndWindow(TcpGateway& g, std::function<void(size_t)> fn) {
        g.stepEndWindow_ = std::move(fn);
    }
    static void setStoreSyncWindow(TcpGateway& g, std::function<void()> fn) {
        g.storeSyncWindow_ = std::move(fn);
    }
    static void setStopWait(TcpGateway& g, std::chrono::milliseconds wait) { g.stopWait_ = wait; }
    // Answers waiting for their step end, over every session. Only while the
    // event thread is parked in a test's Hold, whose mutex orders the read.
    static size_t answersWaiting(TcpGateway& g) {
        std::lock_guard<std::mutex> lock(g.clientsMutex_);
        size_t n = 0;
        for (const auto& entry : g.clients_) n += entry.second.waiting;
        return n;
    }
};
}  // namespace OrderMatcher

using namespace OrderMatcher;

namespace {

// One thread stops at arrive() until release(); another waits for it to get there.
struct Hold {
    std::mutex mu;
    std::condition_variable cv;
    bool reached{false}, released{false};
    void arrive() {
        std::unique_lock<std::mutex> lock(mu);
        reached = true;
        cv.notify_all();
        cv.wait(lock, [&] { return released; });
    }
    void awaitArrival() {
        std::unique_lock<std::mutex> lock(mu);
        cv.wait(lock, [&] { return reached; });
    }
    void release() {
        std::lock_guard<std::mutex> lock(mu);
        released = true;
        cv.notify_all();
    }
};

OrderRequest restingBuy(ParticipantId p, SymbolId s, OrderId id) {
    OrderRequest r{};
    r.type = OrderRequest::Type::NewOrder;
    r.symbolId = s;
    r.orderId = id;
    r.participantId = p;
    r.side = Side::Buy;
    r.price = 100;
    r.qty = 10;
    r.orderType = OrderType::Limit;
    r.tif = TimeInForce::GTC;
    return r;
}

bool isAnswer(const GatewayResponse& r) { return r.type == kAck || r.type == kError; }

// A session that never logs in: V1 frames, answers and plain reports.
struct Plain {
    TestClient c;
    std::vector<GatewayResponse> reports;
    explicit Plain(uint16_t port) {
        CHECK(c.connect(port), "connect");
        c.setRecvTimeout(5);
    }
    // The next answer, keeping the reports before it; false if none came.
    bool answer(GatewayResponse& out) {
        while (c.recvResponse(out)) {
            if (isAnswer(out)) return true;
            reports.push_back(out);
        }
        return false;
    }
    bool awaitAccepted(OrderId id) {
        for (const auto& r : reports)
            if (r.type == kUpdate && r.orderId == id) return true;
        GatewayResponse r{};
        while (c.recvResponse(r)) {
            reports.push_back(r);
            if (r.type == kUpdate && r.orderId == id) return true;
        }
        return false;
    }
    // Nothing waiting on the socket right now.
    bool quiet() {
        char b;
        return ::recv(c.fd(), &b, 1, MSG_PEEK | MSG_DONTWAIT) < 0;
    }
};

struct Venue {
    MatchingEngine engine;
    TcpGateway gateway{engine};
    std::string journal = uniqueTempPath("gw_pipeline_journal");
    std::string store = uniqueTempPath("gw_pipeline_store");
    // `queueSlots` 0: the default report queue. `feed0`: book 0's downstream
    // (the market-data feed's place), whose callbacks run on the event thread.
    explicit Venue(bool withStore,
                   Journal::SyncPolicy policy = Journal::SyncPolicy::Immediate,
                   size_t queueSlots = 0, EventListener* feed0 = nullptr) {
        std::filesystem::remove(journal);   // a dead process's pid comes back
        std::filesystem::remove(store);
        engine.addSymbol(0);
        engine.addSymbol(1);
        CHECK(engine.enableJournal(journal, policy), "journal");
        if (feed0) engine.getOrderBook(0)->setEventListener(feed0);
        if (queueSlots) gateway.enableExecutionReports(queueSlots);
        else gateway.enableExecutionReports();
        std::string err;
        if (withStore) CHECK(gateway.openReportStore(store, err), err.c_str());
    }
    void start() {
        engine.startAsync(2);
        CHECK(engine.workerOf(0) != engine.workerOf(1), "the two symbols share a worker");
        CHECK(gateway.start(0), "gateway start");
    }
    ~Venue() {
        gateway.stop();
        engine.stopAsync();
        std::filesystem::remove(journal);
        std::filesystem::remove(store);
    }
};

void anotherWorkerIsAnsweredWhileAStepEndIsHeld() {
    Venue v(/*withStore=*/false);
    Hold hold;
    std::atomic<bool> armed{true};
    const size_t held = v.engine.workerOf(0);   // fixed before start: identity hash
    TcpGatewayTestAccess::setStepEndWindow(v.gateway, [&](size_t w) {
        if (w == held && armed.exchange(false)) hold.arrive();
    });
    v.start();
    Plain a(v.gateway.port()), b(v.gateway.port());
    CHECK(a.c.sendOrder(restingBuy(1, 0, 1)), "send a");
    hold.awaitArrival();
    CHECK(b.c.sendOrder(restingBuy(2, 1, 1)), "send b");
    GatewayResponse rb{};
    const bool bAnswered = b.answer(rb);
    hold.release();
    CHECK(bAnswered, "symbol 1's request is answered while symbol 0's step end is held");
    CHECK(rb.type == kAck && rb.orderId == 1, "and it is an Ack");
    GatewayResponse ra{};
    CHECK(a.answer(ra) && ra.type == kAck && ra.orderId == 1, "the held request's Ack follows");
    std::puts("PASS anotherWorkerIsAnsweredWhileAStepEndIsHeld");
}

void anotherSessionIsAnsweredWhileAStoreSyncIsHeld() {
    Venue v(/*withStore=*/true);
    Hold hold;
    std::atomic<bool> armed{true};
    TcpGatewayTestAccess::setStoreSyncWindow(v.gateway, [&] {
        if (armed.exchange(false)) hold.arrive();
    });
    v.start();
    Plain a(v.gateway.port()), b(v.gateway.port());
    CHECK(a.c.sendOrder(restingBuy(1, 0, 1)), "send a");
    GatewayResponse ra{};
    CHECK(a.answer(ra) && ra.type == kAck, "a's Ack");
    hold.awaitArrival();   // a's Accepted report is in the store, its sync held
    CHECK(b.c.sendOrder(restingBuy(2, 1, 1)), "send b");
    GatewayResponse rb{};
    const bool bAnswered = b.answer(rb);
    const bool aQuiet = a.quiet();
    hold.release();
    CHECK(bAnswered, "a second session is answered while the store's sync is held");
    CHECK(rb.type == kAck && rb.orderId == 1, "and it is an Ack");
    CHECK(aQuiet && a.reports.empty(), "no report reaches a socket before its record is synced");
    CHECK(a.awaitAccepted(1), "a's report arrives once the sync is let go");
    CHECK(b.awaitAccepted(1), "and b's");
    std::puts("PASS anotherSessionIsAnsweredWhileAStoreSyncIsHeld");
}

// A resume while a sync runs is answered at the stored end; the report being
// synced reaches the resuming session live, once, after the replay.
void aResumeDuringAStoreSyncEndsAtTheStoredEnd() {
    ParticipantAuth auth;
    auth.addCredential("p1", "s", {1});
    Venue v(/*withStore=*/true);
    v.gateway.setParticipantAuth(&auth);
    Hold hold;
    std::atomic<int> syncs{0};
    TcpGatewayTestAccess::setStoreSyncWindow(v.gateway, [&] {
        if (++syncs == 2) hold.arrive();
    });
    v.start();
    OrderMatcher::Session a(v.gateway.port(), "p1", "s");
    CHECK(a.request(restingBuy(1, 0, 1)).r.type == kAck, "order 1");
    CHECK(a.await([](const Frame& f) { return f.r.type == kUpdate && f.r.orderId == 1; }),
          "order 1's report, stored by the first sync");
    CHECK(a.request(restingBuy(1, 0, 2)).r.type == kAck, "order 2");
    hold.awaitArrival();   // order 2's report is being synced
    OrderMatcher::Session c(v.gateway.port(), "p1", "s");
    const Frame ack = c.resume(1, 0);
    const bool replayed = c.await(streamSeq(1, 1));
    hold.release();
    CHECK(ack.r.type == kAck && ack.r.sequenceId == 1,
          "the resume's end is the stored end, not the report being synced");
    CHECK(replayed, "number 1 is replayed while number 2 is being synced");
    CHECK(c.await(streamSeq(1, 2)), "number 2 reaches the resumed session once synced");
    std::vector<uint64_t> seen;
    for (const Frame& f : c.reports)
        if (f.tagged && f.stream.participant == 1) seen.push_back(f.stream.streamSeq);
    CHECK((seen == std::vector<uint64_t>{1, 2}), "1 then 2, once each");
    std::puts("PASS aResumeDuringAStoreSyncEndsAtTheStoredEnd");
}

// One session's answers leave in its requests' order: a request on a free
// worker that is durable first still waits for the one sent before it, and its
// reports wait behind its answer.
void answersKeepTheSessionsOrderAcrossWorkers() {
    Venue v(/*withStore=*/false);
    Hold hold;
    std::atomic<bool> armed{true};
    const size_t held = v.engine.workerOf(0);
    TcpGatewayTestAccess::setStepEndWindow(v.gateway, [&](size_t w) {
        if (w == held && armed.exchange(false)) hold.arrive();
    });
    v.start();
    Plain s(v.gateway.port()), z(v.gateway.port());
    CHECK(s.c.sendOrder(restingBuy(1, 0, 1)), "send X on symbol 0");
    hold.awaitArrival();
    CHECK(s.c.sendOrder(restingBuy(1, 1, 2)), "send Y on symbol 1");
    CHECK(z.c.sendOrder(restingBuy(2, 1, 1)), "send Z on symbol 1, behind Y");
    GatewayResponse rz{};
    // Z answered: the event thread has taken worker 1's step ends through Y's.
    const bool zAnswered = z.answer(rz);
    const bool sQuiet = s.quiet();
    hold.release();
    CHECK(zAnswered && rz.type == kAck, "Z is answered while X is held");
    CHECK(sQuiet, "Y's Ack and report wait behind X's Ack");
    GatewayResponse first{}, second{};
    CHECK(s.answer(first) && first.type == kAck && first.orderId == 1, "X's Ack first");
    CHECK(s.reports.empty(), "nothing before X's Ack");
    CHECK(s.answer(second) && second.type == kAck && second.orderId == 2, "then Y's");
    CHECK(s.reports.empty(), "nothing of Y's before Y's Ack");
    std::puts("PASS answersKeepTheSessionsOrderAcrossWorkers");
}

// A session that pipelines far past kMaxWaitingAnswers on both workers, under
// a batching journal: every request is answered Ack, in order, none refused for
// backpressure, and no report of a request arrives before its answer.
void aPipelinedSessionIsAnsweredInOrder(Journal::SyncPolicy policy) {
    constexpr OrderId kRequests = 1500;
    Venue v(/*withStore=*/false, policy);
    v.start();
    Plain s(v.gateway.port());
    std::thread writer([&] {
        for (OrderId id = 1; id <= kRequests; ++id) {
            OrderRequest r = restingBuy(1, static_cast<SymbolId>(id % 2), id);
            r.price = 100 - static_cast<Price>(id % 10);
            if (!s.c.sendOrder(r)) return;
        }
    });
    OrderId answered = 0;
    bool inOrder = true, reportsAfterAnswers = true;
    GatewayResponse r{};
    while (answered < kRequests && s.c.recvResponse(r)) {
        if (!isAnswer(r)) {
            if (r.orderId > answered) reportsAfterAnswers = false;
            continue;
        }
        if (r.type != kAck || r.orderId != answered + 1) inOrder = false;
        ++answered;
    }
    writer.join();
    CHECK(answered == kRequests, "every pipelined request is answered");
    CHECK(inOrder, "each an Ack, in request order");
    CHECK(reportsAfterAnswers, "no report arrives before its request's Ack");
    std::printf("PASS aPipelinedSessionIsAnsweredInOrder (%s)\n",
                policy == Journal::SyncPolicy::Immediate ? "Immediate" : "GroupCommit");
}

// The journal refuses a write after admission said yes: each request it
// covers is answered Error (JournalHalted), never Ack, under either policy.
// In a child, whose file-size limit fails the journal's next write.
void aRefusedWriteIsAnsweredError(Journal::SyncPolicy policy) {
    std::fflush(stdout);
    const pid_t pid = fork();
    CHECK(pid >= 0, "fork");
    if (pid == 0) {
        {   // ~Venue stops it and removes its files before the child exits
        Venue v(/*withStore=*/false, policy);
        v.start();
        Plain s(v.gateway.port());
        GatewayResponse r{};
        for (OrderId id = 1; id <= 3; ++id) {
            CHECK(s.c.sendOrder(restingBuy(1, 0, id)) && s.answer(r) && r.type == kAck,
                  "orders before the limit are acked");
        }
        struct stat st{};
        CHECK(::stat(v.journal.c_str(), &st) == 0, "journal size");
        std::signal(SIGXFSZ, SIG_IGN);   // EFBIG instead of death
        const rlim_t limit = static_cast<rlim_t>(st.st_size) + sizeof(JournalEntry) / 2;
        struct rlimit rl{limit, limit};
        CHECK(setrlimit(RLIMIT_FSIZE, &rl) == 0, "setrlimit");
        // Three at once, so a batching journal syncs them together.
        for (OrderId id = 4; id <= 6; ++id) CHECK(s.c.sendOrder(restingBuy(1, 0, id)), "send");
        for (OrderId id = 4; id <= 6; ++id) {
            CHECK(s.answer(r), "answered");
            CHECK(r.type == GatewayResponse::Type::Error && r.orderId == id &&
                      r.rejectReason == RejectReason::JournalHalted,
                  "a request the journal refused is answered Error (JournalHalted)");
        }
        }
        std::fflush(stdout);
        _exit(0);
    }
    int status = 0;
    CHECK(waitpid(pid, &status, 0) == pid, "waitpid");
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0, "the child's checks");
    std::printf("PASS aRefusedWriteIsAnsweredError (%s)\n",
                policy == Journal::SyncPolicy::Immediate ? "Immediate" : "GroupCommit");
}


// Holds the event thread inside its first delivery of book 0's events.
struct StuckFeed : EventListener {
    Hold& hold;
    std::atomic<bool> armed{true};
    explicit StuckFeed(Hold& h) : hold(h) {}
    void stick() {
        if (armed.exchange(false)) hold.arrive();
    }
    void onOrderUpdate(const OrderUpdate&) override { stick(); }
    void onMarketData(const MarketDataUpdate&) override { stick(); }
    void onBookVisible(const BookVisibleUpdate&) override { stick(); }
};

template <typename Pred>
void awaitTrue(Pred pred, const char* what, std::chrono::seconds limit = std::chrono::seconds(5)) {
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (!pred()) {
        CHECK(std::chrono::steady_clock::now() < deadline, what);   // a hang, as a failure
        std::this_thread::yield();
    }
}

// A full report queue drops step ends, among them the only synced one of a
// burst (group commit defers the rest to it): every request is still
// answered, once, in order, Ack. While the event thread is stuck in book 0's
// feed, worker 1 runs 40 requests into a 16-slot queue; nothing follows them
// on worker 1, so no later step end would ever cover them.
void aLostStepEndLeavesNoRequestUnanswered(Journal::SyncPolicy policy) {
    constexpr OrderId kBurst = 40;
    Hold stuck;
    StuckFeed feed(stuck);
    Venue v(/*withStore=*/false, policy, /*queueSlots=*/16, &feed);
    std::atomic<bool> first0{true}, first1{true};
    TcpGatewayTestAccess::setStepEndWindow(v.gateway, [&](size_t w) {
        // workerOf(1) is fixed once the workers run (it hashes over them).
        const size_t w0 = v.engine.workerOf(0), w1 = v.engine.workerOf(1);
        // Request 1's step end waits until the burst is queued, so the event
        // thread gets stuck after reading it; the burst waits for that.
        if (w == w0 && first0.exchange(false))
            awaitTrue([&] { return v.engine.requestsQueued(w1) >= kBurst; }, "burst queued");
        if (w == w1 && first1.exchange(false)) stuck.awaitArrival();
    });
    v.start();
    const size_t w1 = v.engine.workerOf(1);
    Plain s(v.gateway.port());
    CHECK(s.c.sendOrder(restingBuy(1, 0, 1)), "request 1 on symbol 0");
    for (OrderId id = 2; id <= kBurst + 1; ++id)
        CHECK(s.c.sendOrder(restingBuy(1, 1, id)), "the burst on symbol 1");
    stuck.awaitArrival();
    awaitTrue([&] { return v.engine.requestsDone(w1) >= kBurst; }, "worker 1 ran the burst");
    const uint64_t dropped = v.gateway.reportsDropped();
    stuck.release();
    CHECK(dropped > 0, "the queue overflowed (the case ran as meant)");
    GatewayResponse r{};
    for (OrderId id = 1; id <= kBurst + 1; ++id) {
        CHECK(s.answer(r), "every request is answered");
        CHECK(r.type == kAck && r.orderId == id, "Ack, in request order");
    }
    // Once each: the next answer is the next request's.
    CHECK(s.c.sendOrder(restingBuy(1, 1, kBurst + 2)), "one more");
    CHECK(s.answer(r) && r.orderId == kBurst + 2, "and nothing answered twice");
    std::printf("PASS aLostStepEndLeavesNoRequestUnanswered (%s, %llu dropped)\n",
                policy == Journal::SyncPolicy::Immediate ? "Immediate" : "GroupCommit",
                static_cast<unsigned long long>(dropped));
}

// A session that leaves with its answer still waiting: the answer goes
// nowhere. The session after it takes its descriptor (the lowest free one)
// and sends a request behind it on the same worker, its own first answer as
// the old one was: the old request's step end must not release it. The event
// thread is held in book 0's feed just after that step end's answers went out.
void anAnswerOutlivingItsSessionGoesNowhere() {
    Hold stuck, holdX, holdY;
    StuckFeed feed(stuck);
    Venue v(/*withStore=*/false, Journal::SyncPolicy::Immediate, 0, &feed);
    std::atomic<int> stepEnds{0};
    const size_t w0 = v.engine.workerOf(0);   // fixed before start: identity hash
    TcpGatewayTestAccess::setStepEndWindow(v.gateway, [&](size_t w) {
        if (w != w0) return;
        const int n = ++stepEnds;
        if (n == 1) holdX.arrive();
        if (n == 2) holdY.arrive();
    });
    v.start();
    {
        Plain gone(v.gateway.port());
        CHECK(gone.c.sendOrder(restingBuy(1, 0, 7)), "send X");
        holdX.awaitArrival();
    }   // closed with X's answer waiting
    awaitTrue([&] { return v.gateway.clientCount() == 0; }, "the gateway saw it leave");
    Plain b(v.gateway.port());
    CHECK(b.c.sendOrder(restingBuy(2, 0, 1)), "send Y behind X");
    awaitTrue([&] { return v.engine.requestsQueued(w0) >= 2; }, "Y queued");
    holdX.release();
    stuck.awaitArrival();   // X's step end is out, Y's held
    const size_t waiting = TcpGatewayTestAccess::answersWaiting(v.gateway);
    stuck.release();
    holdY.release();
    CHECK(waiting == 1, "X's step end answers nobody, not Y early");
    GatewayResponse r{};
    CHECK(b.answer(r) && r.type == kAck && r.orderId == 1, "Y's Ack, at its own step end");
    for (const auto& rep : b.reports) CHECK(rep.orderId != 7, "nothing of X's");
    std::puts("PASS anAnswerOutlivingItsSessionGoesNowhere");
}

// stop() while a request it read waits for its worker: stop() lets the worker
// finish, syncs, and the request is answered and its report sent (stored
// first) before the session closes.
void aStopAnswersWhatItRead() {
    Venue v(/*withStore=*/true, Journal::SyncPolicy::GroupCommit);
    Hold hold;
    std::atomic<bool> armed{true};
    const size_t held = v.engine.workerOf(0);
    TcpGatewayTestAccess::setStepEndWindow(v.gateway, [&](size_t w) {
        if (w == held && armed.exchange(false)) hold.arrive();
    });
    v.start();
    Plain s(v.gateway.port());
    CHECK(s.c.sendOrder(restingBuy(1, 0, 1)), "send");
    hold.awaitArrival();
    std::thread stopper([&] { v.gateway.stop(); });
    // ponytail: a pause so the event loop has ended before the worker goes on.
    // Too short a pause only lets the loop answer it instead: no false failure.
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    hold.release();
    stopper.join();
    GatewayResponse r{};
    CHECK(s.answer(r) && r.type == kAck && r.orderId == 1, "the request is answered Ack");
    CHECK(s.awaitAccepted(1), "and its report sent, before the close");
    std::puts("PASS aStopAnswersWhatItRead");
}

// The answer carries `id` back; the engine makes nothing of it.
OrderRequest killOf(ParticipantId p, OrderId id = 0) {
    OrderRequest r{};
    r.type = OrderRequest::Type::KillSwitch;
    r.participantId = p;
    r.orderId = id;
    return r;
}

bool cancelled(const Plain& s, OrderId id) {
    for (const auto& r : s.reports)
        if (r.type == kUpdate && r.orderId == id &&
            r.orderUpdate.status == OrderStatus::Cancelled)
            return true;
    return false;
}

bool awaitCancelled(Plain& s, OrderId id) {
    GatewayResponse r{};
    while (!cancelled(s, id) && s.c.recvResponse(r)) s.reports.push_back(r);
    return cancelled(s, id);
}

// With a store, reports go out in journal order, so the held worker's open step
// holds the other's cancel too; the answers it does not.
void aKillSwitchBehindAWedgedWorkerStopsNobodyElse(bool withStore) {
    Venue v(withStore, Journal::SyncPolicy::GroupCommit);
    Hold hold;
    std::atomic<bool> armed{false};
    const size_t held = v.engine.workerOf(0);
    TcpGatewayTestAccess::setStepEndWindow(v.gateway, [&](size_t w) {
        if (w == held && armed.exchange(false)) hold.arrive();
    });
    v.start();
    Plain a(v.gateway.port()), b(v.gateway.port()), c(v.gateway.port());
    GatewayResponse r{};
    for (const SymbolId symbol : {0u, 1u})
        CHECK(b.c.sendOrder(restingBuy(2, symbol, 10 + symbol)) && b.answer(r) && r.type == kAck, "b rests");
    CHECK(b.awaitAccepted(10) && b.awaitAccepted(11), "and hears of it");
    armed = true;
    CHECK(a.c.sendOrder(restingBuy(1, 0, 1)), "send a");
    hold.awaitArrival();
    CHECK(b.c.sendOrder(killOf(2, 101)), "send the kill switch");
    awaitTrue([&] { return v.engine.requestsQueued(held) >= 3; }, "the kill's sweep is queued");
    CHECK(c.c.sendOrder(restingBuy(3, 1, 1)), "send c");
    const bool served = c.answer(r) && r.type == kAck;
    bool told = withStore;
    while (served && !told && b.c.recvResponse(r)) {
        if (isAnswer(r)) break;
        b.reports.push_back(r);
        told = cancelled(b, 11);
    }
    const bool early = !b.quiet();
    hold.release();
    CHECK(served, "another session is answered while the kill switch waits");
    CHECK(told, "the other worker's cancel is reported meanwhile");
    CHECK(!early, "the kill switch is not answered before every book is swept");
    CHECK(b.answer(r) && r.type == kAck && r.orderId == 101, "then it is");
    CHECK(b.c.sendOrder(killOf(2, 102)) && b.answer(r) && r.type == kAck && r.orderId == 102,
          "once: the next answer is the next kill's");
    CHECK(awaitCancelled(b, 10), "and the held worker's cancel was reported");
    CHECK(a.answer(r) && r.type == kAck, "the held request's Ack follows");
    std::printf("PASS aKillSwitchBehindAWedgedWorkerStopsNobodyElse (%s)\n", withStore ? "store" : "no store");
}

void aKillSwitchThatOneWorkerHasNoRoomForIsRefused() {
    Venue v(/*withStore=*/false);
    Hold hold;
    std::atomic<bool> armed{true};
    const size_t held = v.engine.workerOf(0);
    TcpGatewayTestAccess::setStepEndWindow(v.gateway, [&](size_t w) {
        if (w == held && armed.exchange(false)) hold.arrive();
    });
    v.start();
    Plain b(v.gateway.port());
    GatewayResponse r{};
    CHECK(b.c.sendOrder(restingBuy(2, 1, 11)) && b.answer(r) && r.type == kAck, "b rests");
    // Sweeps of somebody with no orders fill the ring without a record each to
    // sync once the worker is let go.
    std::vector<uint64_t> ends;
    (void)v.engine.submitKill(3, ends);
    hold.awaitArrival();
    do (void)v.engine.submitKill(3, ends); while (ends[held] != 0);
    const size_t other = v.engine.workerOf(1);
    awaitTrue([&] { return v.engine.requestsDone(other) >= v.engine.requestsQueued(other); },
              "the other worker has room", std::chrono::seconds(60));   // 8000 sweeps: 8 s under TSan
    const bool answered = b.c.sendOrder(killOf(2)) && b.answer(r);
    hold.release();
    CHECK(answered && r.type == kError && r.rejectReason == RejectReason::QueueBackpressure,
          "a kill switch that did not reach every worker is no Ack");
    CHECK(awaitCancelled(b, 11), "the worker it did reach cancelled");
    std::puts("PASS aKillSwitchThatOneWorkerHasNoRoomForIsRefused");
}

// The worker is held until stop() has returned, so a stop() that waits for it
// without a bound hangs here. `killWaits`: another participant's kill switch
// waits for that worker too.
void aStopGivesUpOnAWedgedWorker(bool killWaits) {
    Venue v(/*withStore=*/true, Journal::SyncPolicy::GroupCommit);
    Hold hold;
    std::atomic<bool> armed{true};
    const size_t held = v.engine.workerOf(0);
    TcpGatewayTestAccess::setStepEndWindow(v.gateway, [&](size_t w) {
        if (w == held && armed.exchange(false)) hold.arrive();
    });
    v.start();
    Plain a(v.gateway.port()), b(v.gateway.port());
    CHECK(a.c.sendOrder(restingBuy(1, 0, 1)), "send a");
    hold.awaitArrival();
    GatewayResponse r{};
    CHECK(b.c.sendOrder(restingBuy(2, 1, 1)) && b.answer(r) && r.type == kAck,
          "the other worker's request is answered");
    if (killWaits) {
        const size_t w0 = v.engine.workerOf(0);
        CHECK(b.c.sendOrder(killOf(2)), "send the kill switch");
        awaitTrue([&] { return v.engine.requestsQueued(w0) >= 2; }, "the kill's sweep is queued");
    }
    TcpGatewayTestAccess::setStopWait(v.gateway, std::chrono::milliseconds(50));
    const bool finished = v.gateway.stop();
    const bool aQuiet = a.quiet();
    TcpGatewayTestAccess::setStopWait(v.gateway, std::chrono::minutes(5));
    CHECK(!v.gateway.start(0), "it does not start again half stopped");
    hold.release();
    CHECK(!finished, "stop() says the worker did not finish");
    CHECK(aQuiet, "and its request got no answer");
    CHECK(v.gateway.stop(), "once the worker is back a second stop() finishes");
    CHECK(a.answer(r) && r.type == kAck && r.orderId == 1, "and answers the request, now durable");
    if (killWaits) CHECK(b.answer(r) && r.type == kAck, "and the kill switch");
    CHECK(v.gateway.clientCount() == 0, "with every session closed");
    std::printf("PASS aStopGivesUpOnAWedgedWorker (%s)\n", killWaits ? "kill switch" : "drain");
}

// What a StallWatch says of `v`, a minute after the check before.
std::vector<std::string> stalledFor(FailureWatch& watch, std::chrono::seconds since) {
    static const auto start = FailureWatch::Clock::now();
    std::vector<std::string> sources;
    watch.check([&](AlertLevel, const std::string& source, const std::string&) {
        sources.push_back(source);
    }, start + since);
    return sources;
}

void aStopGivesUpOnAStoreSyncThatDoesNotReturn() {
    using std::chrono::seconds;
    Venue v(/*withStore=*/true, Journal::SyncPolicy::GroupCommit);
    Hold hold;
    std::atomic<bool> armed{true};
    TcpGatewayTestAccess::setStoreSyncWindow(v.gateway, [&] {
        if (armed.exchange(false)) hold.arrive();
    });
    v.start();
    FailureWatch watch;
    watchStalls(watch, v.engine, v.gateway, 2, [] { return true; });
    Plain a(v.gateway.port());
    GatewayResponse r{};
    CHECK(a.c.sendOrder(restingBuy(1, 0, 1)) && a.answer(r) && r.type == kAck, "acknowledged");
    hold.awaitArrival();
    CHECK(stalledFor(watch, seconds(0)).empty(), "a sync that has just begun is no stall");
    const auto said = stalledFor(watch, seconds(61));
    TcpGatewayTestAccess::setStopWait(v.gateway, std::chrono::milliseconds(50));
    const bool finished = v.gateway.stop();
    const bool quiet = a.quiet();
    TcpGatewayTestAccess::setStopWait(v.gateway, std::chrono::minutes(5));
    hold.release();
    CHECK(said == std::vector<std::string>{"ReportStore"}, "an operator is told of the sync");
    CHECK(!finished, "stop() says the store did not finish");
    CHECK(quiet, "and nobody was told a report that is not stored");
    CHECK(v.gateway.stop(), "once the sync is back a second stop() finishes");
    CHECK(a.awaitAccepted(1), "and sends the report, now stored");
    CHECK(v.gateway.reportsStored() == 1, "once");
    CHECK(stalledFor(watch, seconds(200)).empty(), "and nothing is stalled");
    std::puts("PASS aStopGivesUpOnAStoreSyncThatDoesNotReturn");
}

void aCheckpointBehindAWedgedWorkerStopsNobodyElse() {
    using std::chrono::seconds;
    constexpr size_t kBytes = 4096;
    constexpr OrderId kOrders = 100;
    Venue v(/*withStore=*/true, Journal::SyncPolicy::GroupCommit);
    v.engine.limitCheckpointBytes(kBytes);
    Hold hold;
    std::atomic<bool> armed{true};
    const size_t held = v.engine.workerOf(0);
    TcpGatewayTestAccess::setStepEndWindow(v.gateway, [&](size_t w) {
        if (w == held && armed.exchange(false)) hold.arrive();
    });
    v.start();
    FailureWatch watch;
    watchStalls(watch, v.engine, v.gateway, 2, [] { return true; });
    Plain a(v.gateway.port()), b(v.gateway.port());
    CHECK(a.c.sendOrder(restingBuy(1, 0, 1)), "send a");
    hold.awaitArrival();
    CHECK(stalledFor(watch, seconds(300)).empty(), "a request that has just begun is no stall");
    GatewayResponse r{};
    bool served = true;
    for (OrderId id = 1; id <= kOrders && served; ++id)
        served = b.c.sendOrder(restingBuy(2, 1, id)) && b.answer(r) && r.type == kAck;
    const size_t grown = std::filesystem::file_size(v.journal);
    if (served) awaitTrue([&] { return v.engine.checkpointInProgress() != 0; }, "a checkpoint is due");
    CHECK(!served || stalledFor(watch, seconds(301)).empty(), "nor is a checkpoint that has");
    const auto said = stalledFor(watch, seconds(362));
    const bool again = !stalledFor(watch, seconds(500)).empty();
    hold.release();
    CHECK(served, "the other worker trades while a checkpoint waits for the wedged one");
    CHECK(grown > kBytes, "past the size at which one is due");
    CHECK((said == std::vector<std::string>{"Worker", "Checkpoint"}), "an operator is told of both");
    CHECK(!again, "once");
    CHECK(a.answer(r) && r.type == kAck, "the held request is answered");
    awaitTrue([&] {
        size_t orders = 0;
        for (const auto& e : Journal(v.journal).readAll())
            orders += e.entryType == JournalEntry::Type::Snapshot;
        return orders >= kOrders;
    }, "and the checkpoint taken");
    std::puts("PASS aCheckpointBehindAWedgedWorkerStopsNobodyElse");
}

// 300 requests on a held worker: the 256th stops the reading of the session.
void aSessionNotBeingReadIsSeenToLeave(bool halfClose) {
    constexpr OrderId kSent = 300;
    constexpr uint64_t kReadPause = 256;     // kMaxWaitingAnswers
    Venue v(/*withStore=*/false);
    Hold hold;
    std::atomic<bool> armed{true};
    TcpGatewayTestAccess::setStepEndWindow(v.gateway, [&](size_t w) {
        if (w == v.engine.workerOf(0) && armed.exchange(false)) hold.arrive();
    });
    v.start();
    const size_t w0 = v.engine.workerOf(0);
    Plain s(v.gateway.port()), other(v.gateway.port());
    for (OrderId id = 1; id <= kSent; ++id) CHECK(s.c.sendOrder(restingBuy(1, 0, id)), "send");
    hold.awaitArrival();
    awaitTrue([&] { return v.engine.requestsQueued(w0) >= kReadPause; }, "256 requests read");
    GatewayResponse r{};
    if (!halfClose) {
#ifdef SO_NWRITE
        // macOS drops a reset that overtakes the last of the orders, and the
        // connection then stays open for everybody: wait until all are taken in.
        awaitTrue([&] {
            int unsent = 0;
            socklen_t len = sizeof unsent;
            return getsockopt(s.c.fd(), SOL_SOCKET, SO_NWRITE, &unsent, &len) == 0 && unsent == 0;
        }, "every order reached the gateway's socket");
#endif
        const struct linger reset{1, 0};
        CHECK(setsockopt(s.c.fd(), SOL_SOCKET, SO_LINGER, &reset, sizeof reset) == 0, "linger");
        s.c.disconnect();
        awaitTrue([&] { return v.gateway.clientCount() == 1; }, "its reset is seen while unread");
        hold.release();
    } else {
        CHECK(::shutdown(s.c.fd(), SHUT_WR) == 0, "shutdown");
        // Two answers for another session: a pass of the event loop has begun
        // and ended since.
        for (OrderId id = 1; id <= 2; ++id)
            CHECK(other.c.sendOrder(restingBuy(2, 1, id)) && other.answer(r), "another session");
        const size_t sessions = v.gateway.clientCount();
        hold.release();
        CHECK(sessions == 2, "a session that only stopped sending stays");
        // Half the pause's answers go out before it is read again, and its end
        // of stream found.
        for (OrderId id = 1; id <= kReadPause / 2; ++id)
            CHECK(s.answer(r) && r.type == kAck && r.orderId == id, "and gets its answers");
    }
    CHECK(v.engine.requestsQueued(w0) >= kReadPause, "what was read is run");
    std::printf("PASS aSessionNotBeingReadIsSeenToLeave (%s)\n", halfClose ? "half close" : "reset");
}

void aSessionWithManyAnswersWaitingIsNotRead() {
    constexpr OrderId kSent = 600;
    constexpr uint64_t kReadPause = 256;     // kMaxWaitingAnswers
    Venue v(/*withStore=*/false, Journal::SyncPolicy::GroupCommit);
    Hold hold;
    std::atomic<bool> armed{true};
    const size_t w0 = v.engine.workerOf(0);
    TcpGatewayTestAccess::setStepEndWindow(v.gateway, [&](size_t w) {
        if (w == w0 && armed.exchange(false)) hold.arrive();
    });
    v.start();
    Plain s(v.gateway.port()), other(v.gateway.port());
    for (OrderId id = 1; id <= kSent; ++id) CHECK(s.c.sendOrder(restingBuy(1, 0, id)), "send");
    hold.awaitArrival();
    awaitTrue([&] { return v.engine.requestsQueued(w0) >= kReadPause; }, "256 requests read");
    GatewayResponse r{};
    // Passes of the event loop, each of which could have read more.
    for (OrderId id = 1; id <= 5; ++id)
        CHECK(other.c.sendOrder(restingBuy(2, 1, id)) && other.answer(r) && r.type == kAck, "another session");
    const uint64_t read = v.engine.requestsQueued(w0);
    hold.release();
    CHECK(read == kReadPause, "no request past the 256th is read while they wait");
    for (OrderId id = 1; id <= kSent; ++id)
        CHECK(s.answer(r) && r.type == kAck && r.orderId == id, "every request is answered, in order");
    std::puts("PASS aSessionWithManyAnswersWaitingIsNotRead");
}

void aFullRingRefusesInItsPlace() {
    constexpr size_t kSessions = 40;         // 256 each: more than a ring of 8192
    constexpr OrderId kEach = 256;
    Venue v(/*withStore=*/false, Journal::SyncPolicy::GroupCommit);
    Hold hold;
    std::atomic<bool> armed{true};
    const size_t w0 = v.engine.workerOf(0);
    TcpGatewayTestAccess::setStepEndWindow(v.gateway, [&](size_t w) {
        if (w == w0 && armed.exchange(false)) hold.arrive();
    });
    v.start();
    std::vector<std::unique_ptr<Plain>> sessions;
    for (size_t i = 0; i < kSessions; ++i) {
        sessions.push_back(std::make_unique<Plain>(v.gateway.port()));
        for (OrderId id = 1; id <= kEach; ++id)
            CHECK(sessions[i]->c.sendOrder(restingBuy(static_cast<ParticipantId>(i + 1), 0, id)), "send");
    }
    hold.awaitArrival();
    awaitTrue([&] { return v.engine.getDroppedCount() > 0; }, "the ring is full");
    Plain other(v.gateway.port());
    GatewayResponse r{};
    const bool served = other.c.sendOrder(restingBuy(500, 1, 1)) && other.answer(r) && r.type == kAck;
    hold.release();
    CHECK(served, "the other worker's session is answered while the ring is full");
    size_t acked = 0, refused = 0;
    for (const auto& s : sessions)
        for (OrderId id = 1; id <= kEach; ++id) {
            CHECK(s->answer(r) && r.orderId == id, "every request is answered once, in order");
            if (r.type == kAck) ++acked;
            else if (r.rejectReason == RejectReason::QueueBackpressure) ++refused;
        }
    CHECK(refused > 0 && acked + refused == kSessions * kEach, "Ack, or Error (QueueBackpressure)");
    v.engine.waitForDrain();
    size_t resting = 0;
    v.engine.getOrderBook(0)->forEachOrderLocked([&](const Order&) { ++resting; });
    CHECK(resting == acked, "the book holds the acked orders and no refused one");
    std::printf("PASS aFullRingRefusesInItsPlace (%zu acked, %zu refused)\n", acked, refused);
}

}  // namespace

// Stopping with market data still to deliver: stop()'s caller delivers it, after
// the event thread gave the feed up. OrderEngine's ITCH publisher asserts one
// thread at a time, so a SIGTERM just then aborted it before its checkpoint.
void theFeedIsHandedOverBeforeAStopDeliversTheRest() {
    struct Feed : EventListener {
        std::atomic<bool> handedOver{false};
        std::thread::id stopper = std::this_thread::get_id();
        int before{0}, after{0};   // what the stopping thread delivered
        void onOrderUpdate(const OrderUpdate&) override {
            if (std::this_thread::get_id() != stopper) return;
            ++(handedOver ? after : before);
        }
    } feed;
    Venue v(false, Journal::SyncPolicy::Immediate, 0, &feed);
    v.gateway.setLoopEndHandler([&] { feed.handedOver = true; });
    // The step ends once the event thread is gone, so nobody else can take it.
    TcpGatewayTestAccess::setStepEndWindow(v.gateway, [&](size_t) {
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!feed.handedOver && std::chrono::steady_clock::now() < until) std::this_thread::yield();
    });
    v.start();
    CHECK(v.engine.submitOrder(0, 1, 1, Side::Buy, 100, 10, OrderType::Limit).isAccepted(), "submit");
    v.gateway.stop();
    CHECK(feed.before == 0, "the stopping thread published before the event thread gave the feed up");
    CHECK(feed.after == 1, "the last update was delivered");
    std::puts("PASS theFeedIsHandedOverBeforeAStopDeliversTheRest");
}

int main(int argc, char** argv) {
    // One case by name, or every case.
    const std::string only = argc > 1 ? argv[1] : "";
    const std::pair<const char*, void (*)()> cases[] = {
        {"stepEnd", anotherWorkerIsAnsweredWhileAStepEndIsHeld},
        {"store", anotherSessionIsAnsweredWhileAStoreSyncIsHeld},
        {"resume", aResumeDuringAStoreSyncEndsAtTheStoredEnd},
        {"order", answersKeepTheSessionsOrderAcrossWorkers},
        {"pipelined", [] {
             aPipelinedSessionIsAnsweredInOrder(Journal::SyncPolicy::Immediate);
             aPipelinedSessionIsAnsweredInOrder(Journal::SyncPolicy::GroupCommit);
         }},
        {"refused", [] {
             aRefusedWriteIsAnsweredError(Journal::SyncPolicy::Immediate);
             aRefusedWriteIsAnsweredError(Journal::SyncPolicy::GroupCommit);
         }},
        {"lost", [] {
             aLostStepEndLeavesNoRequestUnanswered(Journal::SyncPolicy::Immediate);
             aLostStepEndLeavesNoRequestUnanswered(Journal::SyncPolicy::GroupCommit);
         }},
        {"disconnect", anAnswerOutlivingItsSessionGoesNowhere},
        {"stop", aStopAnswersWhatItRead},
        {"wedged", [] {
             aStopGivesUpOnAWedgedWorker(/*killWaits=*/false);
             aStopGivesUpOnAWedgedWorker(/*killWaits=*/true);
         }},
        {"kill", [] {
             aKillSwitchBehindAWedgedWorkerStopsNobodyElse(/*withStore=*/false);
             aKillSwitchBehindAWedgedWorkerStopsNobodyElse(/*withStore=*/true);
             aKillSwitchThatOneWorkerHasNoRoomForIsRefused();
         }},
        {"storewedged", aStopGivesUpOnAStoreSyncThatDoesNotReturn},
        {"checkpoint", aCheckpointBehindAWedgedWorkerStopsNobodyElse},
        {"gone", [] {
             aSessionNotBeingReadIsSeenToLeave(/*halfClose=*/false);
             aSessionNotBeingReadIsSeenToLeave(/*halfClose=*/true);
         }},
        {"pause", aSessionWithManyAnswersWaitingIsNotRead},
        {"full", aFullRingRefusesInItsPlace},
        {"handover", theFeedIsHandedOverBeforeAStopDeliversTheRest},
    };
    for (const auto& [name, run] : cases)
        if (only.empty() || only == name) run();
    return 0;
}
