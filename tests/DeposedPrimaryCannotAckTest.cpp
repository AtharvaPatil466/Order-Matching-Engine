// DeposedPrimaryCannotAckTest — a primary that has heard a newer term tells
// nobody anything more (docs/HighAvailability.md 5.3; phase 2, invariant 5): the
// new primary may be cutting the very records it would speak of.
//   waiting  what was not yet answered never is, whatever is committed later
//   refuses  every request after it, a resume included, on old sessions and new
//   quiet    no report is sent or stored, no datagram leaves, and no checkpoint
//            or stop changes that
//   exits    the process ends with kDeposedExitCode, its journal whole and
//            neither its books nor its reports written

#include "QuorumGate.h"
#include "QuorumVenue.h"

#include <sys/wait.h>

using namespace OrderMatcher;
using namespace quorumtest;

namespace {

bool refused(const Frame& f) {
    return f.r.type == kError && std::strstr(f.r.errorMessage, "no longer the primary");
}

void tellsNothingMore() {
    Venue v("deposed");
    v.start();
    Session maker(v.port(), "maker", "m-secret"), all(v.port(), "dc-all", "a-secret"),
        idle(v.port(), "taker", "t-secret");
    CHECK(maker.c.sendOrderV2(limit(kMaker, 1, Side::Sell, 1000, 5), 1), "send");
    v.commitAll();
    CHECK(maker.answer().r.type == kAck && maker.await([](const Frame& f) { return f.r.type == kUpdate; }) &&
              all.await(streamSeq(kMaker, 1)), "a primary answers");
    CHECK(v.subscriber.await(1) == "A", "and publishes");
    until([&] { return v.gateway.reportsStored() == 1; });

    CHECK(maker.c.sendOrderV2(limit(kMaker, 2, Side::Sell, 1001, 5), 2), "send");
    const uint64_t waiting = v.settle(v.engine.durableIndex() + 1);
    v.commit.depose();
    v.commit.advanceTo(waiting);   // an acknowledgement still on its way
    const uint64_t submitted = v.engine.getSubmittedCount();
    CHECK(maker.c.sendOrderV2(limit(kMaker, 3, Side::Sell, 1002, 5), 3), "send");
    const Frame no = idle.request(limit(kTaker, 1, Side::Buy, 1000, 5));
    CHECK(refused(no) && no.r.rejectReason == RejectReason::EngineStopped, "it took an order");
    CHECK(refused(idle.resume(kTaker, 0)), "it replays its store");
    TestClient late;
    CHECK(late.connect(v.port()), "connect");
    late.setRecvTimeout(30);
    CHECK(sendFrame(late.fd(), makeGatewayLogin("taker", "t-secret", 1)), "send login");
    Frame first;
    CHECK(readFrame(late.fd(), first) && refused(first), "it logs a new session in");
    (void)v.settle();
    CHECK(quiet(maker), "it answered what no quorum had when it was deposed");
    CHECK(quiet(all), "it told a drop copy");
    CHECK(v.subscriber.take().empty(), "it published");
    CHECK(v.engine.getSubmittedCount() == submitted, "a refused order reached a book");
    v.engine.checkpoint();
    v.stop();
    Frame f;
    while (readFrame(maker.c.fd(), f)) CHECK(false, "a stop answered it");
    CHECK(v.gateway.reportsStored() == 1 && v.subscriber.take().empty() && covered(v.files.journal) == 0,
          "a checkpoint or a stop told of it");
    std::puts("PASS tells nothing more");
}

// Committed and deposed at once, before the event thread looks: the record is
// safe, and still this node says nothing. Its client asks the new primary.
void deposedBeforeTheRelease() {
    Venue v("before");
    Hold tick;
    std::atomic<bool> hold{false};
    v.gateway.setTickHandler([&] {
        v.feed->tick();
        ++v.passes;
        if (hold.exchange(false)) tick.arrive();
    });
    v.start();
    Session maker(v.port(), "maker", "m-secret");
    CHECK(maker.c.sendOrderV2(limit(kMaker, 1, Side::Sell, 1000, 5), 1), "send");
    const uint64_t last = v.settle();
    hold = true;
    tick.awaitArrival();
    v.commit.advanceTo(last);
    v.commit.depose();
    tick.release();
    (void)v.settle();
    CHECK(quiet(maker) && v.subscriber.take().empty() && v.gateway.reportsStored() == 0,
          "a deposed node released something");
    std::puts("PASS deposed before the release");
}

// The depose comes while the event thread is inside a release.
void deposedWhileReleasing() {
    Venue v("releasing");
    Hold sync;
    std::atomic<bool> hold{false};
    TcpGatewayTestAccess::setStoreSyncWindow(v.gateway, [&] { if (hold.exchange(false)) sync.arrive(); });
    v.start();
    Session maker(v.port(), "maker", "m-secret");
    CHECK(maker.c.sendOrderV2(limit(kMaker, 1, Side::Sell, 1000, 5), 1), "send");
    hold = true;
    v.commitAll();
    CHECK(maker.answer().r.type == kAck, "committed before: true, and told");
    sync.awaitArrival();       // its report is in the store's queue, not yet sent
    v.commit.depose();
    sync.release();
    (void)v.settle();
    CHECK(quiet(maker), "a report left after the node was deposed");
    std::puts("PASS deposed while releasing");
}

void exits() {
    int say[2];
    CHECK(::pipe(say) == 0, "pipe");
    std::fflush(nullptr);
    const pid_t child = ::fork();
    if (child == 0) {
        Venue v("exits");
        const std::string& path = v.files.journal;   // its name has the child's pid in it
        CHECK(::write(say[1], path.data(), path.size()) == static_cast<ssize_t>(path.size()), "say where");
        v.start();
        exitIfDeposed(v.commit);   // it is not
        Session maker(v.port(), "maker", "m-secret");
        CHECK(maker.c.sendOrderV2(limit(kMaker, 1, Side::Sell, 1000, 5), 1), "send");
        (void)v.settle();
        v.commit.depose();
        exitIfDeposed(v.commit);
        ::_exit(1);
    }
    int status = 0;
    CHECK(::waitpid(child, &status, 0) == child && WIFEXITED(status) &&
              WEXITSTATUS(status) == kDeposedExitCode, "the supervisor sees why it ended");
    char path[1024];
    const ssize_t n = ::read(say[0], path, sizeof path);
    CHECK(n > 0, "where");
    ::close(say[0]);
    ::close(say[1]);
    const std::string journal(path, static_cast<size_t>(n)), stored = journal + ".reports";
    size_t orders = 0;
    for (const JournalEntry& e : reportflow::logOf(journal)) orders += e.entryType == JournalEntry::Type::AddOrder;
    CHECK(covered(journal) == 0 && orders == 1, "its journal is whole");
    ReportStore store;
    std::string err;
    CHECK(store.open(stored, err) && store.reportsStored() == 0, "it stored what no quorum has");
    for (const char* end : {"", ".term", ".reports"}) std::filesystem::remove(journal + end);
    std::puts("PASS exits");
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    exits();
    tellsNothingMore();
    deposedBeforeTheRelease();
    deposedWhileReleasing();
    return 0;
}
