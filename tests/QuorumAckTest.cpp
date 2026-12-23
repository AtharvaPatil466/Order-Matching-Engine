// QuorumAckTest — an Ack leaves once its record is on this node's disk and on one
// replica's of two, and not before (docs/HighAvailability.md 5.2; phase 2,
// invariant 1). A primary behind its real order port, two replicas with real
// journals, and the shipping done by hand; the syncs are held with the journal's
// own fault points.
//   replica  the first replica's disk takes nothing (journal.commit.short_write):
//            no Ack. It takes it: the Ack, with the second replica still empty
//   here     the replicas have it, this node's sync has not (journal.commit.
//            fsync_fail): no Ack either
//   flow     both replicas' disks failing at random under two busy clients:
//            whenever an Ack is read, a replica has its record
// Without OB_ENABLE_FAULT_INJECTION no sync can be held: `replica` then waits
// for a replica that was sent nothing, `here` is left out and in `flow` no disk
// fails.

#include "FaultInjector.h"
#include "QuorumVenue.h"

#include <map>
#include <random>

using namespace OrderMatcher;
using namespace quorumtest;

namespace {

#ifdef OB_ENABLE_FAULT_INJECTION
constexpr bool kFaults = true;
#else
constexpr bool kFaults = false;
#endif

// Both points are named before any thread asks for one; from then on only their
// probability changes.
FaultInjector& healthyDisks() {
    auto& faults = FaultInjector::instance();
    faults.reset();
    faults.seed(0xC0FFEE);
    CHECK(faults.arm("journal.commit.short_write", 0) && faults.arm("journal.commit.fsync_fail", 0), "arm");
    return faults;
}

struct Replica {
    NodeFiles files;
    CommitPoint commit;
    reportflow::StandbyNode node;
    std::atomic<uint64_t> synced{0};
    explicit Replica(const char* name) : files(name), node(files.journal, files.store, nullptr, 250000, &commit) {
        CHECK(node.ok(), node.err.c_str());
    }
};

struct Cluster {
    Venue primary;
    Replica a, b;
    JournalTail log;
    std::vector<JournalEntry> batch;
    explicit Cluster(const std::string& name)
        : primary((name + "_p").c_str()), a((name + "_a").c_str()), b((name + "_b").c_str()),
          log(primary.files.journal) {}
    // Send `to` what it lacks; true if its disk took all of it. Its ack counts.
    bool ship(Replica& to) {
        const uint64_t durable = primary.engine.getJournal()->durableIndex(), from = to.node.standby->last().index;
        if (from >= durable) return true;
        std::string err;
        CHECK(log.read(from + 1, durable, 64, batch, err) == JournalTail::Got::Ok, err.c_str());
        const bool whole = to.node.standby->append(batch, err);
        CHECK(to.node.standby->fault().empty(), err.c_str());
        to.synced = to.node.standby->last().index;
        // Two of three: this node and the further of the two replicas.
        primary.commit.advanceTo(std::max(a.synced.load(), b.synced.load()));
        to.commit.advanceTo(std::min(primary.commit.committed(), to.synced.load()));
        CHECK(to.node.standby->commit(to.commit.committed(), err), err.c_str());
        return whole;
    }
};

void waitsForOneReplica() {
    Cluster c("one");
    Venue& v = c.primary;
    auto& faults = healthyDisks();
    v.start();
    Session maker(v.port(), "maker", "m-secret");
    CHECK(maker.c.sendOrderV2(limit(kMaker, 1, Side::Buy, 900, 5), 1), "send");
    const uint64_t last = v.settle();
    CHECK(quiet(maker), "an Ack left with the record on this disk alone");
    CHECK(faults.arm("journal.commit.short_write", 1.0), "arm");
    if (kFaults) {
        CHECK(!c.ship(c.a) && c.a.synced < last, "the replica's disk took it all the same");
        CHECK(faults.activations("journal.commit.short_write") > 0, "the fault point was not reached");
    }
    (void)v.settle();
    CHECK(quiet(maker), "an Ack left with the replica's disk still to take the record");
    faults.disarm();
    until([&] { return c.ship(c.a) && c.a.synced == last; });
    CHECK(maker.answer().r.type == kAck, "one replica is enough");
    CHECK(c.b.synced == 0 && c.a.node.standby->applied() == last, "the other has nothing yet");
    std::puts("PASS waits for one replica's sync");
}

void waitsForThisDiskToo() {
    Cluster c("here");
    Venue& v = c.primary;
    auto& faults = healthyDisks();
    v.start();
    Session maker(v.port(), "maker", "m-secret");
    CHECK(faults.arm("journal.commit.fsync_fail", 1.0), "arm");
    CHECK(maker.c.sendOrderV2(limit(kMaker, 1, Side::Buy, 900, 5), 1), "send");
    until([&] { return faults.activations("journal.commit.fsync_fail") > 0; });
    v.engine.waitForDrain();
    CHECK(v.engine.getJournal()->durableIndex() == 0, "it is durable here after all");
    v.commit.advanceTo(1'000);
    const uint64_t from = v.passes;
    until([&] { return v.passes >= from + 12; });
    CHECK(quiet(maker), "an Ack left for a record a power cut here would lose");
    faults.disarm();   // the next commit's sync covers it too
    CHECK(maker.c.sendOrderV2(limit(kMaker, 2, Side::Buy, 901, 5), 2), "send");
    for (uint64_t id = 1; id <= 2; ++id) {
        const Frame f = maker.answer();
        CHECK(f.r.type == kAck && f.header.clientRequestId == id, "it leaves with the sync");
    }
    std::puts("PASS waits for this disk too");
}

// The disk takes nothing of a lone order's record at first, and no order follows
// whose sync would cover it. The worker's own next try must write it, and say so.
void aCutShortWriteNeedsNoNextOrder() {
    if (!kFaults) return;
    Cluster c("alone");
    Venue& v = c.primary;
    auto& faults = healthyDisks();
    v.start();
    Session maker(v.port(), "maker", "m-secret");
    CHECK(faults.arm("journal.commit.short_write", 1.0), "arm");
    CHECK(maker.c.sendOrderV2(limit(kMaker, 1, Side::Buy, 900, 5), 1), "send");
    until([&] { return faults.activations("journal.commit.short_write") > 1; });
    v.engine.waitForDrain();
    const Journal& journal = *v.engine.getJournal();
    const uint64_t last = journal.lastIndex();
    CHECK(journal.durableIndex() < last, "it is durable here after all");
    faults.disarm();
    until([&] { return journal.durableIndex() >= last && c.ship(c.a) && c.a.synced >= last; });
    CHECK(maker.answer().r.type == kAck, "it was never answered");
    std::puts("PASS a cut-short write needs no next order");
}

void flow() {
    Cluster c("flow");
    Venue& v = c.primary;
    auto& faults = healthyDisks();
    v.start();
    std::atomic<bool> done{false};
    std::thread shipping([&] {
        std::mt19937 rng(3);
        while (!done) {
            (void)c.ship(rng() % 3 ? c.a : c.b);
            if (rng() % 8 == 0) std::this_thread::sleep_for(std::chrono::microseconds(rng() % 1000));
        }
    });
    CHECK(faults.arm("journal.commit.short_write", 0.2), "arm");
    std::mutex mu;
    std::map<OrderId, uint64_t> acked;   // how far the further replica was when it was read
    const auto client = [&](const char* user, const char* secret, ParticipantId p) {
        Session s(v.port(), user, secret);
        s.c.setRecvTimeout(120);
        std::mt19937 rng(static_cast<uint32_t>(p));
        constexpr uint64_t kOrders = 400, kWindow = 16;
        for (uint64_t sent = 0, got = 0; got < kOrders;) {
            for (; sent < kOrders && sent - got < kWindow; ++sent)
                CHECK(s.c.sendOrderV2(limit(p, sent + 1, rng() % 2 ? Side::Buy : Side::Sell,
                                            1000 + static_cast<Price>(rng() % 5), 1 + rng() % 9), sent + 1), "send");
            const Frame f = s.answer();
            const uint64_t there = std::max(c.a.synced.load(), c.b.synced.load());
            ++got;
            CHECK(f.r.type == kAck && f.header.clientRequestId == got, "each answered, in order");
            std::lock_guard<std::mutex> lock(mu);
            acked[gatewayOrderId(p, got)] = there;
        }
    };
    std::thread one(client, "maker", "m-secret", kMaker), two(client, "taker", "t-secret", kTaker);
    one.join();
    two.join();
    done = true;
    shipping.join();
    CHECK(!kFaults || faults.activations("journal.commit.short_write") > 0, "no disk failed");
    faults.disarm();
    v.stop();
    size_t checked = 0;
    for (const JournalEntry& e : reportflow::logOf(v.files.journal)) {
        if (e.entryType != JournalEntry::Type::AddOrder) continue;
        const OrderId id = e.orderId;   // a copy: the record is packed
        const auto it = acked.find(id);
        CHECK(it != acked.end() && it->second >= e.logIndex, "an Ack was read with its record on no replica");
        ++checked;
    }
    CHECK(checked == 800, "every order was looked at");
    std::printf("PASS flow: %zu orders, %llu failed writes\n", checked,
                static_cast<unsigned long long>(faults.activations("journal.commit.short_write")));
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    waitsForOneReplica();
    if (kFaults) waitsForThisDiskToo();
    aCutShortWriteNeedsNoNextOrder();
    flow();
    return 0;
}
