// A replica that was down while the primary's checkpoint dropped the records it
// lacks is sent the primary's files (include/QuorumCopy.h), and a node whose disk
// is empty votes only once it cannot do harm (QuorumCore.h, markIfBlank).
// docs/HighAvailability.md 5.5 and 5.6, phase 4.

#include "QuorumCore.h"
#include "QuorumTestNode.h"

using namespace repltest;

namespace {

std::array<std::atomic<int>, 3> restarts{};

// Boots node i to take copies, with a report store that is only a text here.
void bootCopying(Trio& t, int i) {
    t.options.reportStore = t[i].path + ".store";
    t.options.restart = [i] { ++restarts[static_cast<size_t>(i)]; };
    t.boot(i);
    t.options = {};
}
void put(const std::string& path, const std::string& text) {
    FILE* f = std::fopen(path.c_str(), "wb");
    assert(f && std::fwrite(text.data(), 1, text.size(), f) == text.size());
    std::fclose(f);
}
std::string get(const std::string& path) {
    std::string out;
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return "(none)";
    char buf[4096];
    for (size_t n; (n = std::fread(buf, 1, sizeof buf, f)) > 0;) out.append(buf, n);
    std::fclose(f);
    return out;
}
void copying(Trio& t) {
    for (int i = 0; i < 3; ++i) {
        t.halt(i);
        put(t[i].path + ".store", "reports of " + Trio::id(i));
    }
    for (int i = 0; i < 3; ++i) bootCopying(t, i);
}
void cleanUp(Trio& t) {
    for (int i = 0; i < 3; ++i)
        for (const char* suffix : {".store", ".blank", ".copy", ".store.copy"})
            ::unlink((t[i].path + suffix).c_str());
    for (auto& r : restarts) r = 0;
}

// Every record it holds goes, and the file says what it covered.
void checkpoint(Trio& t, int i) {
    Journal& j = *t[i].journal;
    const LogPosition last = j.lastPosition();
    until([&] { return t[i].committed() >= last.index; });
    assert(j.prepareRewrite([](Journal&) {}, last) && j.commitRewrite());
}

void loseDisk(Trio& t, int i) {
    t.halt(i);
    for (const char* suffix : {"", ".term", ".store", ".standby"}) ::unlink((t[i].path + suffix).c_str());
    std::string err;
    assert(markIfBlank(t[i].path, err));
}
bool blank(Trio& t, int i) { return t[i].quorum->status().blank; }

uint64_t coveredBy(const std::string& path) {
    JournalTail tail(path);
    uint64_t term = 0;
    uint32_t digest = 0;
    std::string err;
    assert(tail.at(0, term, digest, err) != JournalTail::Got::Unreadable);
    return tail.covered().index;
}

void aReplicaBehindACheckpointGetsTheFiles() {
    Trio t("rejoin");
    copying(t);
    t.promote(0);
    t[0].write(1, 50);
    t.settle(0);
    t.halt(2);
    t[0].write(100, 300);
    checkpoint(t, 0);
    t[0].write(500, 40);
    const uint64_t covered = coveredBy(t[0].path), end = t[0].journal->lastIndex();

    bootCopying(t, 2);
    until([] { return restarts[2] == 1; });
    // It takes nothing, and votes for nobody, on what it has in memory.
    const uint64_t before = t[2].journal->lastIndex();
    t[0].write(600, 1);
    until([&] { return t[0].committed() == end + 1; });   // b has it
    assert(t[2].journal->lastIndex() == before);
    uint64_t term = 0;
    std::string err;
    assert(!t[2].quorum->requestPromotion(term, err) && err.find("has to restart") != std::string::npos);
    // The copy has its journal's name now, which is no failure of the disk.
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    assert(!t[2].journal->halted());

    t.halt(2);
    assert(coveredBy(t[2].path) == covered);
    assert(get(t[2].path + ".store") == "reports of a" && get(t[2].path + ".store.copy") == "(none)");
    bootCopying(t, 2);
    t.settle(0);
    sameLogs({t[0].path, t[2].path});
    assert(restarts[2] == 1);
    // And it counts: with b gone, a and c are a quorum.
    t.halt(1);
    t[0].write(700, 5);
    until([&] { return t[0].committed() == t[0].journal->lastIndex(); });
    cleanUp(t);
    std::printf("aReplicaBehindACheckpointGetsTheFiles passed: %llu of %llu records by copy\n",
                static_cast<unsigned long long>(covered), static_cast<unsigned long long>(end));
}

// The copy also takes the place of records the primary never had.
void aSuffixNobodyHasGoesWithTheCopy() {
    Trio t("rejoin_suffix");
    copying(t);
    t.promote(0);
    t[0].write(1, 10);
    t.settle(0);
    t.alone(0, Link::State::Cut);
    t[0].write(50, 7);   // nobody hears of these
    t.promote(1);
    t[1].write(100, 200);
    until([&] { return t[1].committed() == t[1].journal->lastIndex(); });
    t.halt(0);
    checkpoint(t, 1);
    t.alone(0, Link::State::Up);
    bootCopying(t, 0);
    until([] { return restarts[0] == 1; });
    t.halt(0);
    bootCopying(t, 0);
    t.settle(1);
    sameLogs({t[0].path, t[1].path});
    cleanUp(t);
    std::puts("aSuffixNobodyHasGoesWithTheCopy passed");
}

// A link that breaks in the middle: the node's own files are as they were, and
// the next try begins again.
void aCopyThatBreaksLeavesTheFilesAlone() {
    Trio t("rejoin_break");
    copying(t);
    t.promote(0);
    t[0].write(1, 5);
    t.settle(0);
    t.halt(2);
    put(t[0].path + ".store", std::string(4u << 20, 'x'));
    t[0].write(100, 50);
    checkpoint(t, 0);
    const std::string mine = get(t[2].path);
    for (const int64_t bytes : {10'000, 1'000'000, 3'000'000}) {   // in the journal, in the store
        t.link(2, 0).cutAfter(bytes);
        bootCopying(t, 2);
        until([&] { return t.link(2, 0).isCut(); });
        t.halt(2);
        assert(restarts[2] == 0 && get(t[2].path) == mine && get(t[2].path + ".store") == "reports of c");
        assert(get(t[2].path + ".copy") == "(none)" && get(t[2].path + ".store.copy") == "(none)");
        t.link(2, 0).set(Link::State::Up);
    }
    bootCopying(t, 2);
    until([] { return restarts[2] == 1; });
    assert(get(t[2].path + ".store").size() == (4u << 20));
    cleanUp(t);
    std::puts("aCopyThatBreaksLeavesTheFilesAlone passed");
}

// Three empty disks are a new cluster, once each has heard from both others.
void aNewClusterFindsOutThatItIsNew() {
    Trio t("rejoin_new");
    copying(t);
    for (int i = 0; i < 3; ++i) loseDisk(t, i);
    bootCopying(t, 0);
    bootCopying(t, 1);
    uint64_t term = 0;
    std::string err;
    assert(!t[0].quorum->requestPromotion(term, err));   // c has not said anything
    bootCopying(t, 2);
    until([&] { return !blank(t, 0) && !blank(t, 1) && !blank(t, 2); });
    t.promote(0);
    t[0].write(1, 5);
    t.settle(0);
    cleanUp(t);
    std::puts("aNewClusterFindsOutThatItIsNew passed");
}

// One node finds out first and stands at once. The others then hear of its term,
// which must not make them take the cluster for an old one: nobody would vote.
void aNewClusterWhoseFirstNodeWasQuick() {
    Trio t("rejoin_quick");
    copying(t);
    for (int i = 0; i < 3; ++i) loseDisk(t, i);
    t.link(1, 0).set(Link::State::Cut);
    t.link(2, 0).set(Link::State::Cut);
    for (int i = 0; i < 3; ++i) bootCopying(t, i);
    until([&] { return !blank(t, 0); });
    uint64_t term = 0;
    std::string err;
    assert(!t[0].quorum->requestPromotion(term, err) && blank(t, 1) && blank(t, 2));
    t.link(1, 0).set(Link::State::Up);
    t.link(2, 0).set(Link::State::Up);
    until([&] { return !blank(t, 1) && !blank(t, 2); });
    until([&] { return t[1].quorum->requestPromotion(term, err); });
    t[1].write(1, 5);
    t.settle(1);
    cleanUp(t);
    std::puts("aNewClusterWhoseFirstNodeWasQuick passed");
}

// The case that loses an acknowledged order without the rule: a and c have it, b
// does not, c's disk goes, and b asks the empty c for its vote.
void anEmptyDiskElectsNobody() {
    Trio t("rejoin_empty");
    copying(t);
    t.promote(0);
    t[0].write(1, 5);
    t.settle(0);
    t.alone(1, Link::State::Cut);
    t[0].write(100, 5);
    const uint64_t end = t[0].journal->lastIndex();
    until([&] { return t[0].committed() == end; });   // acknowledged: a and c have it
    loseDisk(t, 2);
    t.halt(0);
    t.link(1, 2).set(Link::State::Up);   // b can ask c; c cannot ask b
    bootCopying(t, 2);
    uint64_t term = 0;
    std::string err;
    assert(!t[1].quorum->requestPromotion(term, err));
    assert(err.find("disk is empty") != std::string::npos);
    assert(!t[2].quorum->requestPromotion(term, err));
    assert(blank(t, 2));

    // a comes back, and leads: c follows it only once b has answered too.
    t.set(0, 2, Link::State::Up);
    t.set(0, 1, Link::State::Up);
    bootCopying(t, 0);
    // b voted for itself above, in terms that a has yet to hear of.
    until([&] { return t[0].quorum->requestPromotion(term, err); });
    t[0].write(200, 5);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    assert(blank(t, 2) && t[2].journal->lastIndex() == 0);
    t.link(2, 1).set(Link::State::Up);
    until([&] { return !blank(t, 2); });
    t.settle(0);
    sameLogs({t[0].path, t[1].path, t[2].path});
    // It votes again: with a gone, b is elected by it.
    t.halt(0);
    until([&] { return t[1].quorum->requestPromotion(term, err); });
    cleanUp(t);
    std::puts("anEmptyDiskElectsNobody passed");
}

// An empty disk behind a checkpoint: a copy, a restart, and only then a vote.
void anEmptyDiskGetsTheFilesToo() {
    Trio t("rejoin_empty_copy");
    copying(t);
    t.promote(0);
    t[0].write(1, 100);
    t.settle(0);
    checkpoint(t, 0);
    t[0].write(200, 3);
    loseDisk(t, 2);
    bootCopying(t, 2);
    until([] { return restarts[2] == 1; });
    t.halt(2);
    bootCopying(t, 2);
    until([&] { return !blank(t, 2); });
    t.settle(0);
    sameLogs({t[0].path, t[2].path});
    assert(get(t[2].path + ".store") == "reports of a");
    cleanUp(t);
    std::puts("anEmptyDiskGetsTheFilesToo passed");
}

// The rules without a network: what a node says at each step of its way back.
struct Alone {
    std::string path;
    std::unique_ptr<Journal> journal;
    std::unique_ptr<QuorumSink> sink;
    std::unique_ptr<QuorumCore> core;
    std::string err;
    explicit Alone(const char* name) : path(freshPath(name)) {
        ::unlink((path + ".blank").c_str());
        assert(markIfBlank(path, err));
        journal = std::make_unique<Journal>(path);
        sink = std::make_unique<QuorumSink>(*journal);
        core = std::make_unique<QuorumCore>(*journal, *sink, "c", std::vector<std::string>{"a", "b"}, false,
                                            [](const std::string&) {});
        assert(core->start(err) && core->blank());
    }
    ~Alone() {
        core.reset();
        journal.reset();
        removeJournal(path);
        ::unlink((path + ".blank").c_str());
    }
    bool votes(uint64_t term, LogPosition last) {
        std::string why;
        return core->vote("b", term, last, why);
    }
};

void votesOnlyWithWhatThePrimaryHad() {
    Alone from("rejoin_a");   // only its journal is used
    for (uint64_t i = 1; i <= 10; ++i) addOrder(*from.journal, i);
    from.journal->flush();
    const std::vector<JournalEntry> log = logOf(from.path);

    Alone c("rejoin_c");
    assert(c.core->told("a", 1, {10, 1}, false, c.err) && !c.core->heardAll());
    assert(c.core->told("b", 1, {3, 1}, false, c.err) && c.core->heardAll() && c.core->blank());
    repl::AppendReply reply;
    const auto take = [&](size_t first, size_t last, uint64_t durable) {
        repl::Append m;
        m.term = 1;
        m.previous = {first - 1, first > 1 ? 1u : 0u};
        m.durableIndex = durable;
        m.records.assign(log.begin() + static_cast<long>(first - 1), log.begin() + static_cast<long>(last));
        return c.core->take("a", m, reply, c.err) == QuorumCore::Took::Answered;
    };
    assert(take(1, 4, 9) && reply.at.index == 4);
    assert(c.core->blank() && !c.votes(2, {99, 1}));
    assert(take(5, 8, 10) && c.core->blank() && !c.votes(2, {99, 1}));
    // Nine is what the primary had when they met; that it has ten by now is new.
    assert(take(9, 9, 10) && !c.core->blank() && ::access((c.path + ".blank").c_str(), F_OK) != 0);
    assert(!c.votes(2, {8, 1}) && c.votes(3, {9, 1}));
    std::puts("votesOnlyWithWhatThePrimaryHad passed");
}

// Between the copy and the restart nothing it says could be kept.
void saysNothingOnceItLeavesForTheCopy() {
    Alone c("rejoin_leave");
    assert(c.core->told("a", 1, {0, 0}, false, c.err) && c.core->told("b", 1, {0, 0}, false, c.err));
    const repl::CopyBegin b{1, {40, 1}, {70, 1}, 9000, 10};
    assert(!c.core->blank() && c.core->mayCopy("a", b, c.err));
    c.core->leaveForCopy("a", b);
    repl::AppendReply reply;
    repl::Append m;
    m.term = 1;
    uint64_t term = 0;
    LogPosition last;
    assert(!c.votes(5, {99, 1}) && c.core->take("a", m, reply, c.err) != QuorumCore::Took::Answered);
    assert(!c.core->campaign(term, last, c.err) && !c.core->mayCopy("a", b, c.err));
    std::puts("saysNothingOnceItLeavesForTheCopy passed");
}

}  // namespace

int main() {
    votesOnlyWithWhatThePrimaryHad();
    saysNothingOnceItLeavesForTheCopy();
    aReplicaBehindACheckpointGetsTheFiles();
    aSuffixNobodyHasGoesWithTheCopy();
    aCopyThatBreaksLeavesTheFilesAlone();
    aNewClusterFindsOutThatItIsNew();
    aNewClusterWhoseFirstNodeWasQuick();
    anEmptyDiskElectsNobody();
    anEmptyDiskGetsTheFilesToo();
    std::puts("RejoinAfterCheckpointTest passed");
}
