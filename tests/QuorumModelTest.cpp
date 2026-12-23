// QuorumModelTest — three nodes of the quorum protocol (QuorumCore) with real
// journals and term files, over a network this test drives one message at a
// time: each link loses, delays, repeats and reorders what it carries, nodes
// crash and lose what was not synced, checkpoint, and are promoted at any
// moment, the old primary still running and still writing. In every other run one
// node is a witness, which leads too, and writes nothing then. After every step the
// properties of spec/ReplicatedJournal.tla are checked, and each run ends with
// the network healed and every journal the same.
//
//   QuorumModelTest [seed [steps]]   one run, to look at a failure again

#include "QuorumCore.h"
#include "QuorumTestNode.h"

#include <cstdarg>
#include <dlfcn.h>
#include <map>
#include <random>

using namespace repltest;

// A crash here is this test's own cut of the file, so nothing needs the disk:
// the barriers do nothing, and a run is thousands of steps instead of dozens.
#ifdef __APPLE__
extern "C" int fcntl(int fd, int cmd, ...) {
    va_list args;
    va_start(args, cmd);
    void* arg = va_arg(args, void*);
    va_end(args);
    if (cmd == F_FULLFSYNC) return 0;
    static const auto real = reinterpret_cast<int (*)(int, int, ...)>(::dlsym(RTLD_NEXT, "fcntl"));
    return real(fd, cmd, arg);
}
#else
extern "C" int fdatasync(int) { return 0; }
extern "C" int fsync(int) { return 0; }
#endif

namespace {

struct Rec {
    uint64_t term, id;
    bool operator==(const Rec&) const = default;
};
using Log = std::vector<Rec>;   // index i is at [i - 1]

#define HOLDS(cond, what)                                                                    \
    do {                                                                                     \
        if (!(cond)) {                                                                       \
            std::printf("seed %u step %d: VIOLATED: %s\n", seed_, step_, what);              \
            for (const auto& line : trace_) std::printf("  %s\n", line.c_str());             \
            std::fflush(stdout);                                                             \
            std::abort();                                                                    \
        }                                                                                    \
    } while (0)

struct Node {
    std::string path;
    std::unique_ptr<Journal> journal;
    std::unique_ptr<QuorumSink> sink;
    std::unique_ptr<QuorumCore> core;
    std::map<int, QuorumFeed> feeds;
    Log log;              // durable, a checkpoint's dropped records included
};

struct Message {
    int from, to;
    enum Kind { Append, Reply, Ask, Grant, Refuse } kind;
    uint64_t term{0};
    LogPosition last{};
    repl::Append append{};
    repl::AppendReply reply{};
};

struct Seen { uint64_t elections{0}, commits{0}, cuts{0}, deposed{0}, late{0}, dropped{0}, crashes{0},
              checkpoints{0}, lost{0}, reacked{0}, handovers{0}; };

class Cluster {
public:
    Cluster(uint32_t seed, Seen& seen, int witness = -1)
        : seed_(seed), witness_(witness), rng_(seed), seen_(seen) {
        for (int i = 0; i < 3; ++i) {
            nodes_[i].path = freshPath(std::string("model_") + id(i));
            boot(i);
        }
    }
    ~Cluster() {
        for (auto& n : nodes_) {
            n.core.reset();
            n.journal.reset();
            removeJournal(n.path);
        }
    }

    void run(int steps) {
        for (step_ = 0; step_ < steps; ++step_) {
            // Now and then the weather changes: each direction of each link.
            if (chance(100)) {
                for (auto& row : loss_)
                    for (int& l : row) l = chance(6) ? 100 : chance(4) ? 20 : 0;
            }
            if (chance(150)) {   // terms may have passed since
                net_.insert(net_.end(), held_.begin(), held_.end());
                held_.clear();
            }
            act();
            check();
        }
        heal();
    }

    // Engine a and witness c acked what engine b lacks, and a is gone. The
    // operator promotes whichever of b and c may be, until b leads, and `victim`
    // loses its power at step `crashAt`. False when it was over before that.
    bool handover(int victim, int crashAt) {
        const auto lose = [&](int x, int y) { loss_[x][y] = loss_[y][x] = 100; };
        campaign(0);
        while (!net_.empty()) deliver();
        lose(0, 1);
        join(2, 0);
        for (int k = 0; k < 3; ++k) addOrder(*nodes_[0].journal, nextId_++);
        nodes_[0].journal->flush();
        for (int k = 0; k < 20; ++k) {
            reload(0);
            ship(0);
            noteCommits(0);
            while (!net_.empty()) deliver();
        }
        Node &b = nodes_[1], &w = nodes_[2];
        const uint64_t acked = released_.size();
        HOLDS(acked == 4 && b.log.empty(), "the case is not set up");
        lose(0, 2);
        const auto leads = [](const Node& n) { return n.core->role() == QuorumCore::Role::Primary; };
        const auto serve = [&](int p, int r) {
            if (nodes_[p].feeds.count(r) == 0) join(r, p);
            ship(p);
            reload(p);
            noteCommits(p);
        };
        for (step_ = 0; step_ < 2000; ++step_) {
            if (step_ == crashAt) crash(victim);
            check();
            if (leads(b) && b.core->commitIndex() == b.log.size()) {
                HOLDS(released_.size() > acked && b.log.size() == released_.size(), "it did not go on");
                return step_ >= crashAt;
            }
            if (!net_.empty()) {
                deliver();
            } else if (leads(b)) {
                serve(1, 2);
            } else if (leads(w) && (w.core->commitIndex() < w.log.size() || b.log != w.log)) {
                serve(2, 1);
            } else {
                b.core->giveUp();
                w.core->giveUp();
                const Rec end = b.log.empty() ? Rec{0, 0} : b.log.back();
                const bool behind = end.term < w.log.back().term ||
                                    (end.term == w.log.back().term && b.log.size() < w.log.size());
                campaign(behind ? 2 : 1);
            }
        }
        HOLDS(false, "the handover does not end");
        return false;
    }

private:
    static std::string id(int i) { return std::string(1, static_cast<char>('a' + i)); }
    static int indexOf(const std::string& id) { return id[0] - 'a'; }
    bool chance(uint32_t oneIn) { return rng_() % oneIn == 0; }
    int  pick(int n) { return static_cast<int>(rng_() % static_cast<uint32_t>(n)); }

    void boot(int i) {
        Node& n = nodes_[i];
        n.journal = std::make_unique<Journal>(n.path, Journal::SyncPolicy::GroupCommit, 1u << 20);
        n.journal->setMaxCommitDelay(std::chrono::nanoseconds::max());
        assert(!n.journal->recoveryFailed());
        n.sink = std::make_unique<QuorumSink>(*n.journal);
        std::vector<std::string> others;
        for (int o = 0; o < 3; ++o)
            if (o != i) others.push_back(id(o));
        n.core = std::make_unique<QuorumCore>(*n.journal, *n.sink, id(i), others, i == witness_,
                                              [this](const std::string& line) {
                                                  if (line.find("\"cut\":") != std::string::npos &&
                                                      line.find("\"cut\":0") == std::string::npos)
                                                      ++seen_.cuts;
                                                  if (line.find("\"StepDown\"") != std::string::npos)
                                                      ++seen_.deposed;
                                                  trace_.push_back(line);
                                                  if (trace_.size() > 60) trace_.erase(trace_.begin());
                                              });
        std::string err;
        const bool ok = n.core->start(err);
        HOLDS(ok, err.c_str());
        led_[i] = false;
        reload(i);
    }

    // kill -9 and a power cut: what was not synced is gone.
    void crash(int i) {
        Node& n = nodes_[i];
        const uint64_t durable = n.journal->durableIndex();
        const uint64_t covered = covered_[i];
        n.feeds.clear();
        n.core.reset();
        n.sink.reset();
        if (n.journal->lastIndex() > durable) ++seen_.lost;
        n.journal.reset();   // which flushes: cut that away again
        if (durable > 0 || covered > 0) {
            const auto bytes = static_cast<off_t>(sizeof(JournalFileHeader) +
                                                  (durable - covered) * sizeof(JournalEntry));
            assert(::truncate(n.path.c_str(), bytes) == 0);
        } else {
            std::remove(n.path.c_str());
        }
        ++seen_.crashes;
        boot(i);
    }

    // The durable log, as a restart would read it, behind what checkpoints dropped.
    void reload(int i) {
        Node& n = nodes_[i];
        Log now(n.log.begin(), n.log.begin() + static_cast<std::ptrdiff_t>(covered_[i]));
        FILE* f = std::fopen(n.path.c_str(), "rb");
        if (f) {
            std::fseek(f, sizeof(JournalFileHeader), SEEK_SET);
            JournalEntry e;
            while (now.size() < n.journal->durableIndex() && std::fread(&e, sizeof e, 1, f) == 1) {
                HOLDS(e.logIndex == now.size() + 1, "a journal with a gap");
                now.push_back({e.term, e.orderId});
            }
            std::fclose(f);
        }
        HOLDS(now.size() == n.journal->durableIndex(), "what is said to be durable is not in the file");
        n.log = std::move(now);
    }

    void send(Message m) {
        if (pick(100) < loss_[m.from][m.to]) {
            ++seen_.dropped;
            return;
        }
        net_.push_back(m);
        if (chance(5)) held_.push_back(m);   // and once more, much later
    }

    void act() {
        const int i = pick(3);
        Node& n = nodes_[i];
        const auto role = n.core->role();
        const bool writes = i != witness_ &&
                            (role == QuorumCore::Role::Primary || role == QuorumCore::Role::Deposed);
        switch (pick(24)) {
        case 0: case 1: case 2: {   // the engine takes orders, a deposed one's too
            if (!writes) return;
            for (int k = pick(4); k >= 0; --k) {
                if (electedTo_ > n.journal->term()) late_.push_back(nextId_);
                addOrder(*n.journal, nextId_++);
            }
            if (chance(2)) n.journal->flush();
            break;
        }
        case 3:
            n.journal->flush();
            break;
        case 4:   // a replica finds the primary, or an old one
            for (int p = 0; p < 3 && role == QuorumCore::Role::Follower; ++p) join(i, p);
            return;
        case 5:
            if (chance(role == QuorumCore::Role::Deposed ? 2 : 12)) crash(i);
            break;
        case 6:
            if (chance(10)) n.core->giveUp();
            // Mostly when there is no primary, and now and then under one.
            if (chance(std::any_of(std::begin(nodes_), std::end(nodes_), [](const Node& o) {
                    return o.core->role() == QuorumCore::Role::Primary; }) ? 15 : 2)) campaign(i);
            break;
        case 7:
            if (chance(6) && i != witness_) checkpoint(i);   // it has no book to write one from
            break;
        case 8: case 9: case 10:
            ship(i);
            break;
        default:
            for (int k = pick(4); k >= 0 && !net_.empty(); --k) deliver();
            return;
        }
        reload(i);
        noteCommits(i);
    }

    void join(int r, int p) {
        if (p == r || loss_[r][p] == 100 || loss_[p][r] == 100) return;
        std::string err;
        Node& primary = nodes_[p];
        (void)primary.core->hear(nodes_[r].core->term(), err);
        if (primary.core->role() != QuorumCore::Role::Primary) return;
        primary.feeds.erase(r);
        primary.feeds.try_emplace(r, primary.path, nodes_[r].sink->last());
    }

    void ship(int p) {
        Node& n = nodes_[p];
        if (n.core->role() != QuorumCore::Role::Primary) {
            n.feeds.clear();
            return;
        }
        n.core->advance();
        for (auto it = n.feeds.begin(); it != n.feeds.end();) {
            Message m{p, it->first, Message::Append};
            std::string err;
            const auto got = it->second.next(n.core->term(), n.core->commitIndex(),
                                             n.journal->durableIndex(), 1 + static_cast<size_t>(pick(4)),
                                             m.append, err);
            // Reordered refusals can walk a feed behind the checkpoint: a new
            // connection starts it again.
            if (got == QuorumFeed::Next::Failed) {
                it = n.feeds.erase(it);
                continue;
            }
            if (got == QuorumFeed::Next::Message ||
                it->second.heartbeat(n.core->term(), n.core->commitIndex(), n.journal->durableIndex(),
                                     m.append))
                send(m);
            ++it;
        }
    }

    void campaign(int c) {
        Message m{c, 0, Message::Ask};
        std::string err;
        if (!nodes_[c].core->campaign(m.term, m.last, err)) return;
        for (int o = 0; o < 3; ++o) {
            m.to = o;
            if (o != c) for (int k = 0; k < 3; ++k) send(m);   // it asks again and again
        }
    }

    void checkpoint(int i) {
        Node& n = nodes_[i];
        // Not past what every node has: one behind a checkpoint needs a copy of
        // the journal (phase 4), and could not follow again in this test.
        uint64_t at = std::min(n.core->commitIndex(), n.journal->durableIndex());
        for (const Node& o : nodes_) {
            uint64_t agrees = 0;
            while (agrees < at && agrees < o.log.size() && o.log[agrees] == released_[agrees]) ++agrees;
            at = agrees;
        }
        if (at <= covered_[i]) return;
        n.journal->flush();
        const LogPosition covers{at, n.log[at - 1].term};
        assert(n.journal->prepareRewrite([](Journal&) {}, covers) &&
               n.journal->commitRewrite(n.journal->lastIndex() - at));
        covered_[i] = at;
        ++seen_.checkpoints;
    }

    void deliver() {
        const size_t k = static_cast<size_t>(rng_()) % net_.size();
        Message m = std::move(net_[k]);
        net_.erase(net_.begin() + static_cast<std::ptrdiff_t>(k));
        Node& n = nodes_[m.to];
        std::string err;
        Message back{m.to, m.from, Message::Refuse};
        switch (m.kind) {
        case Message::Append: {
            const auto took = n.core->take(id(m.from), m.append, back.reply, err);
            reload(m.to);
            back.kind = took == QuorumCore::Took::Answered ? Message::Reply : Message::Refuse;
            back.term = n.core->term();
            HOLDS(n.core->fault().empty(), n.core->fault().c_str());
            if (took == QuorumCore::Took::Answered && back.reply.matched)
                checkMatched(m.to, back.reply);
            send(back);
            HOLDS(n.core->applyCommitted(err), err.c_str());
            break;
        }
        case Message::Reply: {
            n.core->acked(id(m.from), m.reply);
            if (const auto feed = n.feeds.find(m.from);
                feed != n.feeds.end() && m.reply.term == n.core->term())
                feed->second.answer(m.reply);
            (void)n.core->hear(m.reply.term, err);
            break;
        }
        case Message::Ask: {
            const bool yes = n.core->vote(id(m.from), m.term, m.last, err);
            back.kind = yes ? Message::Grant : Message::Refuse;
            back.term = yes ? m.term : n.core->term();
            if (yes) {
                const auto [vote, fresh] = votes_.try_emplace({m.to, m.term}, m.from);
                HOLDS(vote->second == m.from, "one node voted for two in one term");
                TermStore disk(n.path + ".term");
                HOLDS(disk.load(err) && disk.term() == m.term && disk.votedFor() == id(m.from),
                      "a vote was answered before it was durable");
            }
            send(back);
            break;
        }
        case Message::Grant:
            if (n.core->granted(id(m.from), m.term)) {
                HOLDS(n.core->win(err), err.c_str());
                reload(m.to);
                won(m.to);
            }
            break;
        case Message::Refuse:
            (void)n.core->hear(m.term, err);
            break;
        }
        reload(m.to);
        noteCommits(m.to);
    }

    void won(int p) {
        const uint64_t t = nodes_[p].core->term();
        ++seen_.elections;
        seen_.handovers += lastLed_ == witness_ && p != witness_;
        lastLed_ = p;
        led_[p] = true;
        HOLDS(primaryOf_.try_emplace(t, p).second, "OnePrimaryPerTerm");
        HOLDS(nodes_[p].log.back().term == t, "a term does not start with its own record");
        electedTo_ = std::max(electedTo_, t);
        nodes_[p].feeds.clear();
    }

    // ResyncedPrefix: what a replica says it has is what the primary has.
    void checkMatched(int r, const repl::AppendReply& reply) {
        const auto it = primaryOf_.find(reply.term);
        HOLDS(it != primaryOf_.end(), "a term nobody was elected to");
        const Node& p = nodes_[it->second];
        HOLDS(reply.at.index <= nodes_[r].log.size(), "acknowledged before it was durable");
        if (p.core->role() != QuorumCore::Role::Primary || p.core->term() != reply.term) return;
        HOLDS(reply.at.index <= p.log.size() &&
                  std::equal(p.log.begin(), p.log.begin() + static_cast<std::ptrdiff_t>(reply.at.index),
                             nodes_[r].log.begin()),
              "ResyncedPrefix");
    }

    // What a primary now releases, against everything ever released.
    void noteCommits(int i) {
        const Node& n = nodes_[i];
        if (n.core->role() != QuorumCore::Role::Primary) return;
        const uint64_t c = n.core->commitIndex(), t = n.core->term();
        if (c <= told_[i] || c == 0) return;
        told_[i] = c;
        HOLDS(c <= n.log.size(), "committed before it was durable here");
        if (c > released_.size()) {
            HOLDS(n.log[c - 1].term == t, "a record of an older term was committed by counting");
            ++seen_.commits;
        } else {
            ++seen_.reacked;
        }
        for (uint64_t k = released_.size(); k < c; ++k) {
            const Rec& r = n.log[k];
            HOLDS(r.term != t || !std::binary_search(late_.begin(), late_.end(), r.id) || r.id == 0,
                  "DeposedCannotAck");
            HOLDS(i != witness_ || r.term != t || r.id == 0, "WitnessNeverTrades");
            released_.push_back(r);
            releasedIn_.push_back(t);
        }
    }

    void check() {
        for (int i = 0; i < 3; ++i) {
            const Node& n = nodes_[i];
            std::string err;
            TermStore disk(n.path + ".term");
            HOLDS(disk.load(err) && disk.term() == n.core->term(), "a term is used that is not durable");
            HOLDS(!led_[i] || i == witness_ || n.core->role() == QuorumCore::Role::Primary ||
                      n.core->role() == QuorumCore::Role::Deposed,
                  "a deposed primary goes on without a restart");
            const uint64_t c = n.core->commitIndex();
            HOLDS(c <= released_.size(), "a node calls committed what no primary released");
            HOLDS(c <= n.log.size(), "a node lost what it knows to be committed");
            const uint64_t common = std::min<uint64_t>(c, released_.size());
            HOLDS(std::equal(n.log.begin(), n.log.begin() + static_cast<std::ptrdiff_t>(common),
                             released_.begin()), "BookIsCommitted: another record was committed there");
            HOLDS(n.sink->through <= c || i == witness_, "applied what is not committed");
            if (n.core->role() == QuorumCore::Role::Primary) {
                for (uint64_t k = 0; k < released_.size(); ++k) {
                    if (releasedIn_[k] > n.core->term()) break;
                    HOLDS(k < n.log.size() && n.log[k] == released_[k],
                          "AckedSurvives: a primary lacks a released record");
                }
            }
        }
        size_t held = 0;   // on a quorum: the last one, and so every one before it
        for (const Node& n : nodes_)
            held += n.log.size() >= released_.size() &&
                    std::equal(released_.begin(), released_.end(), n.log.begin());
        HOLDS(released_.empty() || held >= 2, "AckedOnQuorum");
        seen_.late = std::max<uint64_t>(seen_.late, late_.size());
    }

    // Everything arrives and nobody fails: one promotion, and the three agree.
    void heal() {
        for (auto& row : loss_)
            for (int& l : row) l = 0;
        const auto settle = [&](auto done) {
            for (int k = 0; k < 20000 && !done(); ++k) {
                while (!net_.empty()) deliver();
                for (int i = 0; i < 3; ++i) {
                    if (nodes_[i].core->role() == QuorumCore::Role::Deposed) crash(i);
                    if (nodes_[i].core->role() == QuorumCore::Role::Candidate) nodes_[i].core->giveUp();
                }
                for (int p = 0; p < 3; ++p) {
                    if (nodes_[p].core->role() != QuorumCore::Role::Primary) continue;
                    for (int r = 0; r < 3; ++r)
                        if (nodes_[p].feeds.count(r) == 0) join(r, p);
                    nodes_[p].journal->flush();
                    reload(p);
                    ship(p);
                    noteCommits(p);
                }
                check();
            }
            HOLDS(done(), "the healed cluster does not settle");
        };
        net_.clear();
        for (int i = 0; i < 3; ++i) crash(i);
        const auto primary = [&] {
            for (int i = 0; i < 3; ++i)
                if (nodes_[i].core->role() == QuorumCore::Role::Primary) return i;
            return -1;
        };
        for (int k = 0; primary() < 0; ++k) {   // the most up to date one can always win
            HOLDS(k < 100, "nobody can be promoted");
            campaign(k % 3);
            while (!net_.empty()) deliver();
            for (auto& n : nodes_) n.core->giveUp();
        }
        settle([&] {
            const int p = primary();
            if (p < 0) return false;
            for (const Node& n : nodes_)
                if (n.log != nodes_[p].log || n.core->commitIndex() != nodes_[p].log.size()) return false;
            return released_.size() == nodes_[p].log.size();
        });
    }

    const uint32_t seed_;
    const int witness_;
    int lastLed_{-2};
    int step_{0};
    std::mt19937 rng_;
    Seen& seen_;
    Node nodes_[3];
    uint64_t covered_[3]{};
    uint64_t told_[3]{};
    int loss_[3][3]{};
    std::vector<Message> net_, held_;
    bool led_[3]{};   // was primary since it started
    uint64_t nextId_{1};
    uint64_t electedTo_{1};
    std::vector<uint64_t> late_;                 // ids written after a newer election, rising
    std::map<uint64_t, int> primaryOf_;
    std::map<std::pair<int, uint64_t>, int> votes_;
    Log released_;
    std::vector<uint64_t> releasedIn_;
    std::vector<std::string> trace_;
};

// Answers from a term that is over, by hand: a random run meets them too rarely
// for the harm to show.
void answersOfAnOldTermDoNotCount() {
    const std::string path = freshPath("model_old");
    {
        Journal journal(path, Journal::SyncPolicy::Immediate);
        QuorumSink sink(journal);
        QuorumCore core(journal, sink, "a", {"b", "c"}, false);
        std::string err;
        uint64_t term = 0;
        LogPosition last;
        assert(core.start(err) && core.campaign(term, last, err) && term == 2);
        core.giveUp();
        assert(core.campaign(term, last, err) && term == 3);
        assert(!core.granted("b", 2) && !core.win(err) && "a vote of term 2 elected in term 3");
        assert(!core.granted("x", 3) && "a stranger's vote counted");
        assert(core.granted("b", 3) && core.win(err));
        assert(core.commitIndex() == 0);
        core.acked("b", {2, true, {1, 0}});
        core.acked("x", {3, true, {1, 0}});
        core.acked("b", {3, false, {1, 0}});
        assert(core.commitIndex() == 0 && "an answer that vouches for nothing was counted");
        core.acked("b", {3, true, {1, 0}});
        assert(core.commitIndex() == 1);
        assert(core.hear(4, err) && core.role() == QuorumCore::Role::Deposed);
        core.acked("c", {4, true, {1, 0}});
        assert(!core.campaign(term, last, err) && core.role() == QuorumCore::Role::Deposed);
        repl::AppendReply reply;
        repl::Append m;
        m.term = 4;
        assert(core.take("b", m, reply, err) == QuorumCore::Took::Refused && "it follows without a restart");

        // A witness leads by the same rule. What it wrote besides the start of
        // its term does not count, for the vote either.
        QuorumCore witness(journal, sink, "a", {"b", "c"}, true);
        assert(witness.start(err) && witness.campaign(term, last, err) && term == 5);
        assert(!witness.win(err) && witness.granted("b", 5) && witness.win(err));
        addOrder(journal, 77);
        assert(journal.durableIndex() == 3);
        witness.acked("b", {5, true, {3, 0}});
        assert(witness.commitIndex() == 2 && "a witness committed a client's record");
        assert(!witness.vote("b", 6, {1, 3}, err) && witness.role() == QuorumCore::Role::Follower);
        // It gave way to the term, not to that engine, and needs no restart.
        assert(witness.campaign(term, last, err) && term == 7 && witness.granted("c", 7) && witness.win(err));
        assert(witness.vote("b", 8, {4, 7}, err) && witness.role() == QuorumCore::Role::Follower);
        // Leading again, with a shorter journal, it counts no answer of before.
        assert(sink.truncateTo(0, err));
        assert(witness.campaign(term, last, err) && witness.granted("c", 9) && witness.win(err));
        assert(journal.lastIndex() == 1 && witness.commitIndex() == 0 && "an old term's answer counted");
    }
    removeJournal(path);
}

// Two primaries of one log cannot disagree about a committed record. If one ever
// seems to, a quorum was broken from outside (a journal copied by hand, a term
// file deleted): the node stops, and keeps what it has.
void aCommittedRecordIsNeverCut() {
    const auto recordsOf = [](uint64_t lastTerm) {
        const std::string path = freshPath("model_source");
        {
            Journal j(path, Journal::SyncPolicy::Immediate);
            assert(j.setTerm(2));
            addOrder(j, 1);
            assert(j.setTerm(lastTerm));
            addOrder(j, lastTerm * 10);
            addOrder(j, lastTerm * 10 + 1);
        }
        const auto all = logOf(path);
        removeJournal(path);
        return all;
    };
    for (const bool byQuestion : {false, true}) {
        const std::string path = freshPath("model_committed");
        {
            Journal journal(path, Journal::SyncPolicy::Immediate);
            QuorumSink sink(journal);
            QuorumCore core(journal, sink, "a", {"b", "c"}, false);
            std::string err;
            assert(core.start(err));
            repl::AppendReply reply;
            repl::Append m;
            m.term = 2;
            m.records = recordsOf(2);
            m.commitIndex = 2;
            assert(core.take("b", m, reply, err) == QuorumCore::Took::Answered && reply.matched &&
                   reply.at.index == 3 && sink.through == 0 && "applied before the answer");
            assert(core.applyCommitted(err) && sink.through == 2 && "applied what is not committed");

            m = {};
            m.term = 3;
            m.previous = byQuestion ? LogPosition{2, 3} : LogPosition{};
            if (!byQuestion) m.records = recordsOf(3);
            assert(core.take("c", m, reply, err) == QuorumCore::Took::Refused && !core.fault().empty());
            assert(journal.lastIndex() == 3 && "a committed record was cut");
            assert(!core.vote("c", 9, {99, 8}, err) && !core.campaign(m.term, m.previous, err));
        }
        removeJournal(path);
    }
}

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define OB_SANITIZED 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define OB_SANITIZED 1
#endif
#endif
#ifdef OB_SANITIZED
constexpr uint32_t kSeeds = 15;   // ten minutes for all of them in a Debug build
#else
constexpr uint32_t kSeeds = 60;
#endif

}  // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    const uint32_t one = argc > 1 ? static_cast<uint32_t>(std::strtoul(argv[1], nullptr, 10)) : 0;
    const int steps = argc > 2 ? std::atoi(argv[2]) : 4000;
    answersOfAnOldTermDoNotCount();
    aCommittedRecordIsNeverCut();
    Seen seen;
    for (uint32_t seed = one ? one : 1; seed <= (one ? one : kSeeds); ++seed) 
        Cluster(seed, seen, seed % 2 ? 2 : -1).run(steps);
    if (!one)
        for (const int victim : {1, 2})
            for (int at = 0; Cluster(1000 + static_cast<uint32_t>(at), seen, 2).handover(victim, at); ++at) {}
    std::printf("elections %llu, commits %llu, cuts %llu, deposed %llu, crashes %llu (%llu lost records), "
                "checkpoints %llu, dropped %llu, handovers %llu\n",
                (unsigned long long)seen.elections, (unsigned long long)seen.commits,
                (unsigned long long)seen.cuts, (unsigned long long)seen.deposed,
                (unsigned long long)seen.crashes, (unsigned long long)seen.lost,
                (unsigned long long)seen.checkpoints, (unsigned long long)seen.dropped,
                (unsigned long long)seen.handovers);
    if (!one) {   // what the properties are about happened
        assert(seen.elections > 5 * kSeeds && seen.commits > 10 * kSeeds && seen.cuts > kSeeds &&
               seen.deposed > 2 * kSeeds && seen.late > 0 && seen.lost > kSeeds &&
               seen.checkpoints > 2 * kSeeds && seen.dropped > 30 * kSeeds &&
               seen.handovers > kSeeds);
    }
    std::puts("QuorumModelTest passed");
    return 0;
}
