// QuorumCommitTest — three QuorumNodes over real sockets: nothing is committed
// without a quorum, a replica that stops reading holds nobody up, a primary that
// was replaced learns it, commits nothing more and comes back as a replica, a
// witness counts, and leads only to hand its records to an engine, and strangers
// change nothing.

#include "QuorumTestNode.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <set>

using namespace repltest;
using State = Link::State;

namespace {

std::vector<std::string> pathsOf(Trio& t) { return {t[0].path, t[1].path, t[2].path}; }

void commitNeedsAQuorum() {
    Trio t("commit");
    assert(t[0].quorum->status().role == ReplicationStatus::Role::Standby && "a node starts as a replica");
    assert(t.promote(0) == 2);
    assert(t.promote(0) == 2 && "asked again, a primary stays in its term");
    t.settle(0);
    assert(t[0].committed() == 1 && "the record that starts the term");

    t.alone(0, State::Cut);
    t[0].write(1, 5);
    assert(t[0].journal->durableIndex() == 6 && t[0].committed() == 1 && "committed by the primary alone");
    // A checkpoint would drop what may yet have to be cut.
    assert(!t[0].journal->prepareRewrite([](Journal& j) { image(j); }, {6, 2}));

    t.set(0, 1, State::Up);
    until([&] { return t[0].committed() == 6; });
    assert(t[2].committed() == 1);
    const auto s = t[0].quorum->status();
    assert(s.role == ReplicationStatus::Role::Primary && s.term == 2 && s.durableIndex == 6 &&
           s.committedIndex == 6 && s.peers.size() == 2 && s.peers[0].connected &&
           s.peers[0].ackedIndex == 6 && !s.peers[1].connected);
    t.set(0, 2, State::Up);
    t.settle(0);
    until([&] { return t[1].sink->through == 6 && t[2].sink->through == 6; });
    assert(t[1].quorum->status().peer == "a" && t[1].quorum->status().committedIndex == 6);
    for (int i = 0; i < 3; ++i) t.halt(i);
    sameLogs(pathsOf(t));
}

void aStalledReplicaHoldsNobodyUp() {
    Trio t("stall");
    t.promote(0);
    t.settle(0);
    t.set(0, 2, State::Stalled);
    constexpr int kRecords = 60000;   // 9 MB: more than the sockets between them hold
    for (int k = 0; k < 60; ++k) t[0].write(static_cast<uint64_t>(k) * 1000 + 1, kRecords / 60);
    until([&] { return t[0].committed() == kRecords + 1; });
    assert(t[2].journal->durableIndex() < kRecords + 1);
    t.set(0, 2, State::Up);
    t.settle(0);
    for (int i = 0; i < 3; ++i) t.halt(i);
    sameLogs(pathsOf(t));
}

void aReplacedPrimaryStepsDown() {
    Trio t("stepdown");
    t.promote(0);
    t[0].write(1, 4);
    t.settle(0);

    t.alone(0, State::Cut);
    t[0].write(100, 3);   // on no other node
    assert(t.promote(1) == 3);
    t[1].write(200, 5);
    until([&] { return t[1].committed() == t[1].journal->lastIndex(); });
    assert(t[0].quorum->status().role == ReplicationStatus::Role::Primary && !t[0].commit->deposed() &&
           t[0].committed() == 5 && "nobody can have told it");

    t.alone(0, State::Up);
    until([&] { return t[0].commit->deposed(); });
    {
        TermStore disk(t[0].path + ".term");
        std::string err;
        assert(disk.load(err) && disk.term() == 3 && "a restart would forget the newer term");
    }
    t[0].write(300, 3);   // its engine has not stopped yet
    uint64_t term = 0;
    std::string err;
    assert(!t[0].quorum->requestPromotion(term, err) && err.find("restart") != std::string::npos);
    assert(t[0].committed() == 5 && t[0].quorum->status().higherTermSeen);

    t.halt(0);
    t.boot(0);
    assert(t[0].quorum->status().role == ReplicationStatus::Role::Standby);
    t.settle(1);
    assert(t[0].commit->committed() == t[1].journal->lastIndex() && !t[0].commit->deposed());
    for (int i = 0; i < 3; ++i) t.halt(i);
    sameLogs(pathsOf(t));
}

// A connection to a primary that is over and says nothing, neither closed: the
// voter leaves it for its vote's sake, not for the silence, which here would take
// longer than ctest waits. Until it does, the new primary has no quorum.
void aVoterLeavesTheOldPrimaryAtOnce() {
    Trio t("voter");
    for (int i = 0; i < 3; ++i) t.halt(i);
    t.options.peerTimeout = std::chrono::hours(1);
    for (int i = 0; i < 3; ++i) t.boot(i);
    t.promote(0);
    t.settle(0);
    until([&] { return t[2].quorum->status().peer == "a"; });
    t.alone(0, State::Stalled);
    assert(t[2].quorum->status().peer == "a");
    t.promote(1);
    t[1].write(1, 3);
    until([&] { return t[1].committed() == t[1].journal->lastIndex(); });
    assert(t[2].quorum->status().peer == "b");
    t.alone(0, State::Up);
    until([&] { return t[0].commit->deposed(); });
}

std::vector<JournalEntry> ofTerm(const std::string& path, uint64_t term) {
    auto all = logOf(path);
    std::erase_if(all, [&](const JournalEntry& e) { return e.term != term; });
    return all;
}

bool holdsOrder(const std::string& path, uint64_t id) {
    const auto all = logOf(path);
    return std::any_of(all.begin(), all.end(), [&](const JournalEntry& e) { return e.orderId == id; });
}

// The case a witness is elected for: what it and a primary that died have
// acknowledged, the other engine lacks, so the vote refuses that engine.
void aWitnessHandsItsRecordsToAnEngine() {
    Trio t("witness", 2);
    t.promote(0);
    t.alone(1, State::Cut);
    t[0].write(1, 5);
    until([&] { return t[0].committed() == 6; });   // the witness counts
    t.halt(0);
    t.set(1, 2, State::Up);
    uint64_t term = 0;
    std::string err;
    assert(!t[1].quorum->requestPromotion(term, err) && err.find("may be committed") != std::string::npos);

    const uint64_t passing = t.promote(2);
    until([&] { return t[2].committed() == t[2].journal->lastIndex() &&
                       t[1].journal->durableIndex() == t[2].journal->lastIndex(); });
    const auto leads = t[2].quorum->status();
    assert(leads.role == ReplicationStatus::Role::Primary && leads.journalOnly && leads.durableIndex == 7);

    assert(t.promote(1) > passing);
    until([&] { return t[1].committed() == t[1].journal->lastIndex(); });
    until([&] { return t[2].quorum->status().peer == "b"; });
    assert(!t[2].commit->deposed() && t[2].quorum->status().role == ReplicationStatus::Role::Standby &&
           "a witness that gave way is a witness again");
    // And votes again, in the same process: for the engine that comes back.
    t.boot(0);
    t.set(0, 1, State::Up);
    t.set(0, 2, State::Up);
    t.settle(1);
    t.halt(1);
    t.promote(0);
    until([&] { return t[0].committed() == t[0].journal->lastIndex(); });
    t.boot(1);
    t.settle(0);
    for (int i = 0; i < 3; ++i) t.halt(i);
    sameLogs(pathsOf(t));
    for (uint64_t id = 1; id <= 5; ++id) assert(holdsOrder(t[0].path, id) && "an acked order was lost");
    const auto own = ofTerm(t[1].path, passing);
    assert(own.size() == 1 && own[0].entryType == JournalEntry::Type::TermStart);
}

// Nothing in a witness writes an order. If something did, it would go nowhere.
void aWitnessThatLeadsTradesNothing() {
    Trio t("idle", 2);
    t.promote(2);
    t.settle(2);
    addOrder(*t[2].journal, 77);
    t[2].journal->flush();
    assert(t[2].journal->durableIndex() == 2);
    t.promote(1);   // it lacks nothing that counts
    t.settle(1);
    assert(t[2].committed() == 2);
    for (int i = 0; i < 3; ++i) t.halt(i);
    sameLogs(pathsOf(t));
    assert(!holdsOrder(t[1].path, 77) && !holdsOrder(t[2].path, 77));
}

// No record comes, and the witness's file is another one or none. It lets go of
// the primary, which goes on with the other replica, and does not lead.
void anIdleWitnessNoticesThatItsJournalIsGone() {
    for (const bool replaced : {true, false}) {
        Trio t("gone", 2);
        t.promote(0);
        t[0].write(1, 5);
        t.settle(0);
        until([&] { return t[0].quorum->status().peers[1].connected; });
        assert(!t[2].journal->halted());
        const std::string path = t[2].path, away = path + ".away";
        std::filesystem::rename(path, away);
        if (replaced) std::filesystem::copy_file(away, path);
        until([&] { return t[2].journal->halted() && !t[0].quorum->status().peers[1].connected; });
        assert(t[2].quorum->status().lastRefusal.find("removed or replaced") != std::string::npos);
        t[0].write(100, 5);
        until([&] { return t[0].committed() == t[0].journal->lastIndex(); });
        const uint64_t term = t[2].quorum->status().term;
        uint64_t won = 0;
        std::string err;
        assert(!t[2].quorum->requestPromotion(won, err) && err.find("removed or replaced") != std::string::npos);
        assert(t[2].quorum->status().term == term && !t[0].commit->deposed() && "and disturbs nobody");
        // The file put back, a restart goes on from it.
        t.halt(2);
        std::filesystem::rename(away, path);
        t.boot(2);
        t.settle(0);
        for (int i = 0; i < 3; ++i) t.halt(i);
        sameLogs(pathsOf(t));
    }
}

void noQuorumNoPromotion() {
    Trio t("lonely");
    t.halt(0);
    t.options.voteTimeout = std::chrono::milliseconds(200);
    t.boot(0);
    t.alone(0, State::Cut);
    uint64_t term = 0;
    std::string err;
    assert(!t[0].quorum->requestPromotion(term, err));
    assert(err.find("b: ") != std::string::npos && err.find("c: ") != std::string::npos);
    assert(t[0].quorum->status().role == ReplicationStatus::Role::Standby && t[0].committed() == 0);
    t.halt(0);
    t.options = {};
    t.boot(0);
    t.alone(0, State::Up);
    assert(t.promote(0) >= 3);
    t.settle(0);
}

// The answer to one frame, by hand.
repl::Refuse answerTo(uint16_t port, const std::vector<uint8_t>& frame) {
    RawPeer peer(dial(port));
    peer.send(frame);
    const auto got = peer.receive();
    repl::Refuse no;
    assert(got && got->type == repl::FrameType::Refuse && repl::decode(got->payload, no));
    return no;
}

void strangersChangeNothing() {
    Trio t("strangers");
    t.promote(0);
    t.settle(0);
    const uint16_t port = t[0].quorum->boundPort();
    for (const auto type : {repl::FrameType::Join, repl::FrameType::VoteRequest}) {
        auto other = hello(node("b"), 99, {50, 99});
        other.clusterId = "another-venue";
        const auto no = answerTo(port, repl::encode(type, other));
        assert(no.term == 0 && no.reason.find("cluster id differs") != std::string::npos);
        assert(answerTo(port, repl::encode(type, hello(node("z"), 99, {50, 99}))).reason.find("not one of") !=
               std::string::npos);
        auto config = hello(node("b"), 99, {50, 99});
        config.configHash ^= 1;
        assert(answerTo(port, repl::encode(type, config)).reason.find("configuration hash") !=
               std::string::npos);
    }
    assert(answerTo(port, repl::encode(repl::FrameType::Hello, hello(node("b"), 2))).term == 0);
    assert(t[0].quorum->status().term == 2 && !t[0].commit->deposed());

    // A peer's higher term is another matter.
    RawPeer b(dial(port));
    b.send(repl::encode(repl::FrameType::Join, hello(node("b"), 9, {1, 2})));
    const auto got = b.receive();
    repl::Refuse no;
    assert(got && got->type == repl::FrameType::Refuse && repl::decode(got->payload, no) && no.term == 9);
    until([&] { return t[0].commit->deposed(); });
}

// What the chaos suite's checker reads: a line a step, with these fields.
void theTraceNamesEveryStep() {
    const std::string path = uniqueTempPath("repl_trace.jsonl");
    std::remove(path.c_str());
    ::setenv("OB_REPLICATION_TRACE", path.c_str(), 1);
    {
        Trio t("trace");
        t.promote(0);
        t[0].write(1, 3);
        t.settle(0);
        until([&] { return t[1].sink->through == 4 && t[2].sink->through == 4; });
        t.promote(1);
        until([&] { return t[0].commit->deposed(); });
    }
    ::unsetenv("OB_REPLICATION_TRACE");
    std::set<std::string> steps;
    std::ifstream in(path);
    for (std::string line; std::getline(in, line);) {
        assert(line.starts_with("{\"a\":\"") && line.ends_with("}"));
        for (const char* field : {"\"n\":\"", "\"t\":", "\"ts\":"}) assert(line.find(field) != std::string::npos);
        steps.insert(line.substr(6, line.find('"', 6) - 6));
    }
    for (const char* step : {"Restart", "Campaign", "Vote", "Elect", "Write", "Sync", "Receive", "Ack", "Commit",
                             "Apply", "StepDown"}) {
        if (steps.count(step) == 0) std::printf("no %s in the trace\n", step);
        assert(steps.count(step) == 1);
    }
    std::remove(path.c_str());
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    commitNeedsAQuorum();
    std::puts("commit needs a quorum: ok");
    aStalledReplicaHoldsNobodyUp();
    std::puts("a stalled replica holds nobody up: ok");
    aReplacedPrimaryStepsDown();
    std::puts("a replaced primary steps down: ok");
    aVoterLeavesTheOldPrimaryAtOnce();
    std::puts("a voter leaves the old primary at once: ok");
    aWitnessHandsItsRecordsToAnEngine();
    std::puts("a witness hands its records to an engine: ok");
    aWitnessThatLeadsTradesNothing();
    std::puts("a witness that leads trades nothing: ok");
    anIdleWitnessNoticesThatItsJournalIsGone();
    std::puts("an idle witness notices that its journal is gone: ok");
    noQuorumNoPromotion();
    std::puts("no quorum, no promotion: ok");
    strangersChangeNothing();
    std::puts("strangers change nothing: ok");
    theTraceNamesEveryStep();
    std::puts("QuorumCommitTest passed");
    return 0;
}
