// ReplicaAppliesCommittedOnlyTest — a replica of a quorum writes and syncs every
// record it is sent and applies only what is committed (docs/HighAvailability.md
// 5.2; phase 2, invariant 6), so a record that is cut again was never in its
// books, its report store or its checkpoint.
//
//   follows    a random venue's log, the commit index lagging at random behind
//              what is on the replica's disk: at many commit indexes it holds
//              what a primary cut there holds
//   suffixes   the same, with another primary's records after the commit index
//              again and again, cut and replaced by this one's; restarted, and
//              taking its own checkpoints, on the way
//   refusals   it is not cut below what is committed, and stops if asked to be
//   promotion  a vote it does not get leaves it following; one it gets opens it
//              only once its term's first record is committed, and until then
//              its reports and books show nothing of the old suffix
//   deposed    nor does it open if a newer primary comes first

#include "QuorumVenue.h"

#include <random>

using namespace OrderMatcher;
using namespace reportflow;
using quorumtest::covered;

namespace {

// `n` records no primary of this log wrote, continuing at `after`.
std::vector<JournalEntry> foreign(const std::vector<JournalEntry>& log, uint64_t after, size_t n) {
    std::vector<JournalEntry> out;
    for (size_t i = 0; i < n; ++i) {
        JournalEntry e = log.front();
        e.entryType = JournalEntry::Type::AddOrder;
        e.symbolId = 0;
        e.orderId = 900'000 + after + i;
        e.participantId = 1;
        e.side = Side::Buy;
        e.price = 1;
        e.quantity = 1;
        e.orderType = OrderType::Limit;
        e.logIndex = after + 1 + i;
        e.term = log.back().term;
        e.checksum = computeCRC32(&e, offsetof(JournalEntry, checksum));
        out.push_back(e);
    }
    return out;
}

void follows(const char* name, uint32_t seed, bool diverges, bool restarts, size_t checkpointAt) {
    NodeFiles primary("primary"), replica("replica");
    const std::string live = livePrimary(primary, seed, 400, false);
    const std::vector<JournalEntry> log = logOf(primary.journal);
    CHECK(log.size() > 500 && log.front().logIndex == 1, "the whole journal is there");

    auto commit = std::make_unique<CommitPoint>();
    std::unique_ptr<StandbyNode> node;
    const auto start = [&] {
        node.reset();
        commit = std::make_unique<CommitPoint>();   // what a restarted node knows
        node = std::make_unique<StandbyNode>(replica.journal, replica.store, nullptr, checkpointAt, commit.get());
        CHECK(node->ok(), node->err.c_str());
    };
    start();
    std::mt19937 rng(seed);
    uint64_t committed = 0, at = 0;
    size_t cuts = 0, compared = 0, behind = 0;   // checkpoints with such records after them
    const uint64_t every = log.size() / 10;
    while (committed < log.size()) {
        const size_t n = std::min<size_t>(rng() % 60, log.size() - at);
        if (n > 0) CHECK(node->standby->append({log.data() + at, n}, node->err), node->err.c_str());
        at += n;
        CHECK(node->standby->last().index == at && node->standby->applied() <= committed,
              "written, and not applied");
        const uint64_t before = committed;
        committed += at > committed ? rng() % (at - committed + 1) : 0;
        if (at == log.size()) committed = at;
        commit->advanceTo(committed);
        CHECK(node->standby->commit(committed, node->err), node->err.c_str());
        CHECK(node->standby->applied() == committed, "what is committed is applied");
        CHECK(covered(replica.journal) <= committed, "its checkpoint covers a record that may be cut");
        if (diverges && rng() % 4 == 0) {
            // Another primary was here before this one: its records come after the
            // commit index, and are cut when this one's do not follow them.
            CHECK(node->standby->truncateTo(committed, node->err), node->err.c_str());
            // Some of this log's first: what commits, and perhaps checkpoints,
            // with the other primary's records behind it in the file.
            const size_t more = std::min<size_t>(rng() % 40, log.size() - committed);
            if (more > 0)
                CHECK(node->standby->append({log.data() + committed, more}, node->err), node->err.c_str());
            const auto other = foreign(log, committed + more, 1 + rng() % 30);
            CHECK(node->standby->append(other, node->err), node->err.c_str());
            committed += more;
            commit->advanceTo(committed);
            const uint64_t was = covered(replica.journal);
            CHECK(node->standby->commit(committed, node->err), node->err.c_str());
            behind += covered(replica.journal) > was;
            CHECK(node->standby->last().index == other.back().logIndex, "a checkpoint keeps what follows it");
            if (restarts && rng() % 2) {
                start();
                CHECK(node->standby->last().index == other.back().logIndex, "so does a restart");
                CHECK(node->standby->applied() == covered(replica.journal), "and shows its checkpoint alone");
            }
            CHECK(node->standby->truncateTo(committed, node->err), node->err.c_str());
            ++cuts;
            at = committed;
            commit->advanceTo(committed);
            CHECK(node->standby->commit(committed, node->err), node->err.c_str());
        }
        if (committed / every == before / every && committed != log.size()) continue;
        ++compared;
        CutPrimary cut(primary.journal, committed);
        sameState(stateOf(cut.engine), stateNow(*node), "at commit index " + std::to_string(committed));
        sameStreams(cut.store, *node->store, 0);
    }
    sameState(live, stateNow(*node), "the live venue's end");
    CHECK((covered(replica.journal) > 0) == (checkpointAt < log.size()), "the checkpoints asked for");
    CHECK(!diverges || cuts > 3, "suffixes were cut");
    CHECK(!diverges || (behind > 0) == (checkpointAt < log.size()), "no checkpoint was taken with a suffix behind it");
    std::printf("PASS %s, seed %u: %zu records, %zu comparisons, %zu suffixes cut\n", name, seed,
                log.size(), compared, cuts);
}

// A few resting orders and trades.
const std::vector<JournalEntry>& shortLog() {
    static const std::vector<JournalEntry> log = [] {
        NodeFiles f("short");
        {
            MatchingEngine e;
            configureNode(e);
            CHECK(boot(e, f.journal, false) == 0, "boot");
            e.start();
            for (OrderId id = 1; id <= 12; ++id) {
                const auto p = 1 + static_cast<ParticipantId>(id % 3);
                (void)e.submitOrder(0, gatewayOrderId(p, id), p, id % 2 ? Side::Buy : Side::Sell,
                                    1000, 5, OrderType::Limit);
            }
            e.stop();
        }
        return logOf(f.journal);
    }();
    return log;
}

struct Replica {
    NodeFiles files;
    CommitPoint commit;
    int opened{0};
    StandbyNode node;
    explicit Replica(const char* name)
        : files(name),
          node(files.journal, files.store, [this](std::string&) { ++opened; return true; }, 250000, &commit) {
        CHECK(node.ok(), node.err.c_str());
        node.engine.setCommitWait(std::chrono::milliseconds(10));
        CHECK(node.standby->append(shortLog(), node.err), node.err.c_str());
        commit.advanceTo(half());
        CHECK(node.standby->commit(half(), node.err), node.err.c_str());
    }
    static uint64_t half() { return shortLog().size() / 2; }
};

void refusals() {
    {
        Replica r("refuse_commit");
        std::string err;
        CHECK(r.node.standby->commit(shortLog().size(), err) && r.node.standby->applied() == Replica::half(),
              "it takes the link's word over the commit point's");
        CHECK(!r.node.standby->truncateTo(Replica::half() - 1, err) && err.find("committed") != std::string::npos,
              err.c_str());
        CHECK(r.node.standby->last().index == shortLog().size() && !r.node.standby->fault().empty(),
              "nothing is cut, and it follows nobody who asks for that");
        CHECK(!r.node.standby->append(foreign(shortLog(), shortLog().size(), 1), err), "it takes nothing more");
    }
    {   // committed, and not applied yet
        Replica r("refuse_unapplied");
        r.commit.advanceTo(Replica::half() + 2);
        std::string err;
        CHECK(!r.node.standby->truncateTo(Replica::half() + 1, err), "a committed record was cut");
    }
    std::puts("PASS refusals");
}

void promotion() {
    Replica r("promotion");
    Standby& s = *r.node.standby;
    const uint64_t end = shortLog().size();
    uint64_t term = 0;
    std::string err;
    r.node.vote = [](uint64_t&, std::string& why) { why = "one node of three answers"; return false; };
    CHECK(!s.promote(term, err) && err == "one node of three answers", err.c_str());
    CHECK(s.append(foreign(shortLog(), end, 1), err) && s.truncateTo(end, err), "it still follows");

    int votes = 0;
    r.node.vote = [&](uint64_t& won, std::string& why) {
        ++votes;
        won = 5;
        TermStore disk(r.files.journal + ".term");   // as QuorumNode does, first
        return disk.load(why) && disk.advanceTo(5, why) && s.beginTerm(5, why);
    };
    const uint64_t stored = r.node.store->reportsStored();
    const std::string books = stateNow(r.node);
    for (int i = 0; i < 2; ++i) {
        CHECK(!s.promote(term, err) && err.find("no quorum has record") != std::string::npos, err.c_str());
        CHECK(votes == 1 && r.opened == 0 && !s.promoted() && s.applied() == Replica::half() &&
                  r.node.store->reportsStored() == stored && stateNow(r.node) == books,
              "a record of the old suffix shows, and it may still be cut");
        CHECK(s.last().index == end + 1 && s.last().term == 5, "its term has begun, once");
        CHECK(!s.append(foreign(shortLog(), end + 1, 1), err), "and it takes nobody's records");
    }
    r.commit.advanceTo(end);   // the old records on a quorum do not make them committed: 5.2
    CHECK(!s.promote(term, err) && r.opened == 0, "before its own first record is committed");
    r.commit.advanceTo(end + 1);
    CHECK(s.promote(term, err) && term == 5 && r.opened == 1 && s.promoted(), err.c_str());
    CHECK(!r.node.linkStopped, "its link ships now");
    CHECK(s.applied() == end + 1 && r.node.store->reportsStored() > stored, "with the whole log");
    CutPrimary whole(r.files.journal, end + 1);
    sameState(stateOf(whole.engine), stateOf(r.node.engine), "the promoted node");
    MatchingEngine other;
    configureNode(other);
    CHECK(boot(other, r.files.journal, false) != 0, "without --peers it would write alone in a quorum's term");
    std::puts("PASS promotion");
}

void deposedMeanwhile() {
    Replica r("deposed");
    std::string err;
    uint64_t term = 0;
    r.node.vote = [&](uint64_t& won, std::string& why) { return r.node.standby->beginTerm(won = 5, why); };
    CHECK(!r.node.standby->promote(term, err), "no quorum");
    r.commit.depose();
    r.commit.advanceTo(shortLog().size() + 1);
    CHECK(!r.node.standby->promote(term, err) && err.find("newer primary") != std::string::npos, err.c_str());
    CHECK(r.opened == 0 && r.node.standby->applied() == Replica::half(), "it opened all the same");
    std::puts("PASS deposed meanwhile");
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    refusals();
    promotion();
    deposedMeanwhile();
    follows("follows", 3, false, false, 250000);
    follows("suffixes", 5, true, true, 250000);
    follows("checkpoints", 7, true, false, 150);
    follows("restarts from checkpoints", 11, true, true, 150);
    return 0;
}
