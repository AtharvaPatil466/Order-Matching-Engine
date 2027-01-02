// ChaosHarness — three OrderEngine nodes in a quorum under load, a fault proxy
// on every link, and faults until the time is up (docs/HighAvailability.md §11
// "Phase 2", docs/Runbook.md §10). scripts/chaos_ha.sh runs it.
//
//   1. node-a and node-b keep books, node-c is the witness (--engines 3: it keeps
//      a book too). node-a is promoted. Clients send orders with unique ids and
//      write down every answer and report; what is not answered they settle
//      under a later term, or send again (Runbook §10). The feeds are listened to,
//      and one subscriber follows them from primary to primary.
//   2. Faults from a deck shuffled by the seed, each at least once if there is
//      time: the primary killed, a replica killed, the primary stopped (SIGSTOP)
//      past every timeout while another is promoted, the primary cut off from
//      both others (both ways, or one way only) with and without a promotion, a
//      disk that stops syncing, a promotion with nothing wrong, slow links, and
//      an old primary killed with records nobody else has; at the end, two
//      promotions at once, and a node whose disk is lost. After each, all is
//      healed and the nodes must settle.
//   3. The load ends, the nodes converge, are killed, and ChaosChecker.h holds
//      what was heard against what they hold.
//
// --phase1 runs the asynchronous pair of phase 1 through one partition and one
// promotion instead. It must FAIL: that build loses acknowledged orders there.
// --no-kills sends no kill switch: the order flow of the seeds from before they
// were sent. --phase1 never sends one.
// --quiet injects nothing, in either mode, and must PASS: the checker finds
// nothing wrong with nodes nothing happened to.
//
// The seed fixes the faults, their order and lengths and the orders sent, not
// the machine's timing: a replayed run is the same schedule, not the same run.
//
// Exit 0: PASS; 1: FAIL; 2: could not run. The verdict is DIR/summary.txt.

#include "chaos/ChaosCluster.h"

using namespace chaos;

namespace {

struct Options {
    ClusterConfig cluster;
    double seconds{300};
    bool selfTest{false}, quiet{false}, kills{true};
};

bool parse(int argc, char** argv, Options& o) {
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--self-test") {
            o.selfTest = true;
            continue;
        }
        if (a == "--quiet") {
            o.quiet = true;
            continue;
        }
        if (a == "--no-kills") {
            o.kills = false;
            continue;
        }
        if (a == "--phase1") {
            o.cluster.phase1 = true;
            continue;
        }
        if (i + 1 >= argc) return false;
        const char* v = argv[++i];
        if (a == "--engine") o.cluster.engine = v;
        else if (a == "--slow-disk") o.cluster.slowDisk = v;
        else if (a == "--out") o.cluster.out = v;
        else if (a == "--seconds") o.seconds = std::atof(v);
        else if (a == "--seed") o.cluster.seed = std::strtoull(v, nullptr, 10);
        else if (a == "--rate") o.cluster.rate = std::atof(v);
        else if (a == "--clients") o.cluster.clients = size_t(std::atoi(v));
        else if (a == "--port-base") o.cluster.portBase = uint16_t(std::atoi(v));
        else if (a == "--journal-max-mb") o.cluster.journalMaxMb = std::atoi(v);
        else if (a == "--engines") o.cluster.witness = std::atoi(v) != 3;
        else return false;
    }
    return o.selfTest || (!o.cluster.engine.empty() && !o.cluster.out.empty() && o.seconds > 0 &&
                          o.cluster.clients >= 3 && o.cluster.clients < 800 && o.cluster.rate > 0);
}

class Run {
public:
    explicit Run(Options o) : o_(std::move(o)), cluster_(o_.cluster, rec_, fail_), rng_(o_.cluster.seed) {}
    int run();

private:
    using Fault = std::pair<const char*, void (Run::*)()>;

    void startLoad();
    void phase1();
    void faults();
    void primaryKilled();
    void replicaKilled();
    void primaryStopped();
    void primaryCutOff();
    void primaryCutOffAndDeposed();
    void oneWay();
    void diskStalled();
    void promotedForNothing();
    void slowLinks();
    void divergentSuffix();
    void promotedTwiceAtOnce();
    void diskLost();

    int pick(int lo, int hi) { return std::uniform_int_distribution<int>(lo, hi)(rng_); }
    int otherWithBook(int not_) {
        std::vector<int> all;
        for (int i = 0; i < cluster_.size(); ++i)
            if (i != not_ && cluster_.node(i).hasBook) all.push_back(i);
        return all[size_t(pick(0, int(all.size()) - 1))];
    }
    // The primary, which settle() left us with.
    int primary() {
        const int p = cluster_.primary();
        return p >= 0 ? p : 0;
    }
    void hold(double sec) {   // the fault lasts, and the supervisor is awake
        for (const double end = monoSec() + sec; monoSec() < end; sleepSec(0.1)) cluster_.tend();
    }
    double isolate(int node, bool out, bool in);
    void endCutOff(int node, double from) { rec_.cutOff({node, from, monoSec()}); }
    int finish();
    void followed();
    void vacuity(const History& h, const std::vector<NodeEnd>& nodes);

    Options o_;
    Recorder rec_;
    soak::Failures fail_;
    Cluster cluster_;
    std::mt19937_64 rng_;
    Venue venue_;
    std::vector<std::unique_ptr<Client>> clients_;
    FeedListener feeds_;
    std::map<std::string, int> done_;
    uint64_t cutRecords_{0}, sentAgain_{0};
};

void Run::startLoad() {
    for (int i = 0; i < cluster_.size(); ++i)
        venue_.orderPorts.push_back(cluster_.node(i).hasBook ? cluster_.node(i).engine.gatewayPort : 0);
    venue_.symbols = o_.cluster.symbols;
    venue_.kills = o_.kills && !o_.cluster.phase1;
    venue_.ratePerClient = o_.cluster.rate / double(o_.cluster.clients);
    venue_.seed = o_.cluster.seed;
    int turn = 0;
    for (const ParticipantId p : cluster_.participants()) {
        // Every second client stays with one node, whatever becomes of it.
        const int pinned = turn % 2 == 0 ? -1 : (turn / 2) % 2;
        ++turn;
        clients_.push_back(std::make_unique<Client>(venue_, rec_, p, soak::soakSecret(p), pinned));
        clients_.back()->start();
    }
    venue_.load = true;
}

// Stop what `node` sends (`out`), what it is sent (`in`) or both; one of three
// ways a network does that. Either direction alone leaves it without a quorum
// for a new record: the others do not get it, or their acknowledgements are lost.
double Run::isolate(int node, bool out, bool in) {
    const int how = pick(0, out && in ? 2 : 1);
    cluster_.event(cluster_.node(node).name + " cut off" + (out ? " out" : "") + (in ? " in" : "") +
                   (how == 0 ? " (packets held)" : how == 1 ? " (dropped)" : " (connections cut)"));
    if (how == 2) {
        cluster_.cutLinks(node);
        return monoSec();
    }
    for (int j = 0; j < cluster_.size(); ++j) {
        if (j == node) continue;
        if (out) cluster_.shape(node, j, {how == 0 ? Flow::Hold : Flow::Drop});
        if (in) cluster_.shape(j, node, {how == 0 ? Flow::Hold : Flow::Drop});
    }
    return monoSec();
}

void Run::primaryKilled() {
    const int p = primary();
    cluster_.event("kill -9 " + cluster_.node(p).name + ", the primary");
    cluster_.kill(p);
    if (pick(0, 1)) cluster_.spawn(p);
    hold(0.5);
    cluster_.promote(otherWithBook(p), 60);
    hold(2);
}

void Run::replicaKilled() {
    const int p = primary();
    const int r = (p + pick(1, cluster_.size() - 1)) % cluster_.size();
    cluster_.event("kill -9 " + cluster_.node(r).name + ", a replica");
    cluster_.kill(r);
    hold(pick(1, 4));
}

void Run::primaryStopped() {
    const int p = primary();
    cluster_.event("SIGSTOP " + cluster_.node(p).name + ", the primary");
    cluster_.pause(p, true);
    hold(pick(1, 3));
    cluster_.promote(otherWithBook(p), 60);
    hold(11);   // past the link's 10 s, and the clients' 2
    cluster_.pause(p, false);
    cluster_.event("SIGCONT " + cluster_.node(p).name);
    hold(3);
}

void Run::primaryCutOff() {
    const int p = primary();
    const double from = isolate(p, true, true);
    hold(pick(2, 5));
    endCutOff(p, from);
}

void Run::primaryCutOffAndDeposed() {
    const int p = primary();
    const double from = isolate(p, true, true);
    hold(pick(1, 3));
    cluster_.promote(otherWithBook(p), 60);
    hold(4);
    endCutOff(p, from);
}

void Run::oneWay() {
    const int p = primary();
    const bool out = pick(0, 1);
    const double from = isolate(p, out, !out);
    hold(pick(2, 4));
    if (pick(0, 1)) {
        cluster_.promote(otherWithBook(p), 60);
        hold(3);
    }
    if (cluster_.node(p).engine.alive()) endCutOff(p, from);
}

void Run::diskStalled() {
    const int p = primary();
    const int n = pick(0, 1) ? p : (p + pick(1, cluster_.size() - 1)) % cluster_.size();
    cluster_.event("the disk of " + cluster_.node(n).name + " stops syncing");
    cluster_.stallDisk(n, true);
    hold(pick(2, 5));
    if (n == p && pick(0, 1)) cluster_.promote(otherWithBook(p), 60);
    cluster_.stallDisk(n, false);
    hold(1);
}

void Run::promotedForNothing() { cluster_.promote(otherWithBook(primary()), 60); hold(2); }

void Run::slowLinks() {
    cluster_.event("slow links: up to 60 ms each way");
    for (int i = 0; i < cluster_.size(); ++i)
        for (int j = 0; j < cluster_.size(); ++j)
            if (i != j) cluster_.shape(i, j, {Flow::Pass, pick(0, 30), pick(0, 30)});
    hold(pick(3, 6));
    if (pick(0, 1)) cluster_.promote(otherWithBook(primary()), 60);
}

// The old primary takes orders nobody else has, dies with them, and comes back
// after another was promoted: it must cut them.
void Run::divergentSuffix() {
    const int p = primary();
    const double from = isolate(p, true, true);
    hold(3);
    endCutOff(p, from);
    cluster_.event("kill -9 " + cluster_.node(p).name + " with records of its own");
    cluster_.kill(p);
    cluster_.keepJournal(p);
    cluster_.promote(otherWithBook(p), 60);
    hold(2);
    cluster_.spawn(p);
}

// Two operators, or one who was impatient: both books are asked in the same
// moment, with nobody leading and all journals level, so that each could win.
// One vote a term is all that keeps them from leading the same one. Rounds,
// because the two must meet; not in the deck, whose order the old seeds have.
void Run::promotedTwiceAtOnce() {
    constexpr int kRounds = 5;
    cluster_.event("── two promotions at once");
    for (int round = 0; round < kRounds && fail_.counts().empty(); ++round) {
        venue_.load = false;
        sleepSec(0.3);
        if (!cluster_.settle(60)) return;
        const int p = primary(), q = otherWithBook(p);
        cluster_.kill(p);
        cluster_.spawn(p);
        for (const double end = monoSec() + 30; monoSec() < end && !cluster_.view(p).replica;) sleepSec(0.05);
        std::string saidP, saidQ;
        bool wonP = false, wonQ = false;
        std::thread other([&] { wonP = cluster_.askPromote(p, saidP); });
        wonQ = cluster_.askPromote(q, saidQ);
        other.join();
        if (!wonP && !wonQ) cluster_.promote(q, 60);   // the votes were split
        venue_.load = true;
        hold(1);
    }
    ++done_["two promotions at once"];
    cluster_.settle(60);
}

// A node comes back with an empty disk while the primary is down, so the other
// two could make a quorum. What the lost disk acknowledged is then on the primary
// alone: the empty node must not elect the third, which may lack it. Each node but
// the primary in turn; not in the deck, for the same reason.
void Run::diskLost() {
    cluster_.event("── a disk is lost");
    for (int round = 1; round < cluster_.size() && fail_.counts().empty(); ++round) {
        if (!cluster_.settle(60)) return;
        const int p = primary(), r = (p + round) % cluster_.size(), other = 3 - p - r;
        cluster_.shape(p, other, {Flow::Hold});   // the third falls behind
        hold(1);
        cluster_.event("kill -9 " + cluster_.node(p).name + ", the primary");
        cluster_.kill(p);
        cluster_.kill(r);
        cluster_.loseDisk(r);
        cluster_.spawn(r);
        for (const double end = monoSec() + 30; monoSec() < end && !cluster_.view(r).diskWasEmpty;) sleepSec(0.05);
        std::string said;
        for (int k = 0; k < 3; ++k) {
            if (cluster_.askPromote(other, said))
                fail_.add("empty_disk_voted", cluster_.node(other).name + " was elected beside an empty disk");
            sleepSec(0.3);
        }
        cluster_.healLinks();
        cluster_.spawn(p);
        if (!cluster_.settle(60)) return;
        // Settled, it votes, and counts: without the third nothing is committed but by it.
        cluster_.kill(other);
        hold(2);
    }
    ++done_["disk lost"];
    cluster_.settle(60);
}

void Run::faults() {
    static constexpr Fault kDeck[] = {
        {"primary killed", &Run::primaryKilled},
        {"replica killed", &Run::replicaKilled},
        {"primary stopped", &Run::primaryStopped},
        {"primary cut off", &Run::primaryCutOff},
        {"primary cut off and deposed", &Run::primaryCutOffAndDeposed},
        {"one-way partition", &Run::oneWay},
        {"disk stalled", &Run::diskStalled},
        {"promotion with nothing wrong", &Run::promotedForNothing},
        {"slow links", &Run::slowLinks},
        {"divergent suffix", &Run::divergentSuffix},
    };
    const double end = monoSec() + o_.seconds;
    std::vector<Fault> deck;
    while (monoSec() < end && fail_.counts().empty()) {
        if (deck.empty()) {
            deck.assign(std::begin(kDeck), std::end(kDeck));
            std::shuffle(deck.begin(), deck.end(), rng_);
        }
        const Fault f = deck.back();
        deck.pop_back();
        cluster_.event(std::string("── ") + f.first);
        (this->*f.second)();
        ++done_[f.first];
        if (!cluster_.settle(60)) return;
        cutRecords_ += cluster_.takeCuts();
        hold(1);
    }
    if (fail_.counts().empty()) promotedTwiceAtOnce();
    if (fail_.counts().empty()) diskLost();
}

// node-a is cut off, goes on answering, and node-b is promoted under it.
void Run::phase1() {
    sleepSec(3);
    cluster_.event("── phase 1: node-a cut off, node-b promoted");
    cluster_.cutLinks(0);
    const double from = monoSec();
    sleepSec(4);
    for (std::string said; !cluster_.askPromote(1, said) && monoSec() < from + 30;) sleepSec(0.5);
    sleepSec(4);
    endCutOff(0, from);
    ++done_["primary cut off and deposed"];
}

// A run that broke nothing proves nothing.
void Run::vacuity(const History& h, const std::vector<NodeEnd>& nodes) {
    const auto need = [&](bool ok, const char* what) {
        if (!ok) fail_.add("proves_too_little", what);
    };
    size_t late = 0;   // sent to a node cut off, or after another's election: the danger
    for (const auto& [order, at] : h.sentAt)
        for (const CutOff& c : h.cutOffs) late += at > c.from && at < c.to;
    need(h.acks.size() > size_t(o_.seconds), "hardly any order was acknowledged");
    need(!h.reports.empty() && !h.md.empty(), "no report or no feed message was heard");
    if (o_.quiet || o_.cluster.phase1 || o_.seconds < 240) return;
    need(!o_.kills || !h.kills.empty(), "no kill switch was acknowledged");
    need(late > 0, "no order was sent while a primary was cut off");
    need(cluster_.stepDowns > 0, "no old primary ever stepped down");
    need(sentAgain_ > 0, "no unanswered order was sent again to a new primary");
    need(feeds_.subscriber().sessionsTaken() >= 5, "the subscriber followed fewer than five primaries");
    need(cutRecords_ > 0, "no old primary came back with records the others do not have");
    need(done_.size() == 12, "not every fault was injected");
    need(nodes.front().log.back().term >= 5, "fewer than five terms");
}

// The subscriber that followed every primary holds the last one's book.
void Run::followed() {
    const int p = primary();
    const auto& sub = feeds_.subscriber();
    std::string its, theirs;
    for (const double end = monoSec() + 20; monoSec() < end; sleepSec(0.2)) {
        its = cluster_.levelsOf(sub);
        if (its == (theirs = cluster_.levelsOf(p))) break;
    }
    rec_.subscriberEnds(its, theirs, sub.error());
}

int Run::finish() {
    venue_.load = false;
    // What still expires writes records: not while the nodes are compared.
    if (!o_.cluster.phase1) sleepSec(Client::kMaxLifeMs / 1000.0 + 0.5);
    if (!o_.cluster.phase1 && fail_.counts().empty() && cluster_.settle(60) && cluster_.converge(60))
        followed();
    sleepSec(1);
    if (o_.cluster.phase1 && o_.quiet && fail_.counts().empty()) cluster_.standbyLevel(60);
    venue_.stop = true;
    uint64_t unanswered = 0, resumesDeposed = 0, committed = 0;
    for (auto& c : clients_) {
        c->join();
        unanswered += c->unanswered;
        resumesDeposed += c->resumesDeposed;
        committed += c->foundCommitted;
        sentAgain_ += c->sentAgain;
    }
    const std::vector<NodeEnd> nodes = cluster_.finish();
    const History h = rec_.copy();
    vacuity(h, nodes);
    const Violations found = check(h, nodes);
    std::ofstream every(o_.cluster.out + "/violations.txt");   // the summary has five of each
    for (const auto& [kind, all] : found)
        for (const std::string& v : all) every << kind << ": " << v << "\n";
    std::ofstream out(o_.cluster.out + "/summary.txt");
    const auto harness = fail_.counts();
    const bool pass = found.empty() && harness.empty();
    out << "VERDICT: " << (pass ? "PASS" : "FAIL") << "\n";
    for (const auto& [kind, all] : found) out << "reason: " << kind << " x" << all.size() << "\n";
    for (const auto& [kind, n] : harness) out << "reason: " << kind << " x" << n << "\n";
    // Second line of every summary: how often a failover took the two steps.
    if (o_.cluster.witness && !o_.cluster.phase1)
        out << "WITNESS AHEAD: " << cluster_.witnessAhead << " of " << cluster_.failovers
            << " failovers; it led and handed its records on " << cluster_.handovers << " times\n";
    out << "seed: " << o_.cluster.seed << "\nseconds of faults: " << o_.seconds << "\nnodes: "
        << (o_.cluster.phase1 ? "phase 1 pair" : o_.cluster.witness ? "two and a witness" : "three books")
        << "\nacknowledged: " << h.acks.size() << "\nkill switches acknowledged: " << h.kills.size() << "\nunanswered: " << unanswered
        << "\n  of them found committed by their reports: " << committed << ", sent again under a later term: " << sentAgain_
        << "\nfeed sessions a subscriber followed: " << feeds_.subscriber().sessionsTaken() << ", messages it asked for again: "
        << feeds_.subscriber().recoveredMessages()
        << "\nresumes refused by a node deposed since the login: " << resumesDeposed
        << "\nreports heard: " << h.reports.size() << "\nfeed messages naming an order: " << h.md.size()
        << "\npromotions: " << cluster_.promotions << "\nstep-downs: " << cluster_.stepDowns
        << "\nvotes won with no quorum yet (asked again): " << cluster_.noQuorumYet
        << "\npromotions whose answer was lost: " << cluster_.lostAnswers
        << "\nnodes behind a checkpoint that took the primary's files: " << cluster_.copies
        << "\nslowest promotion that was answered 200: " << cluster_.slowestPromotion << " s"
        << "\nrecords an old primary had to cut: " << cutRecords_ << "\n";
    for (const NodeEnd& n : nodes)
        out << n.name << ": records " << (n.log.empty() ? 0 : n.log.front().index) << " to "
            << (n.log.empty() ? 0 : n.log.back().index) << ", term "
            << (n.log.empty() ? 0 : n.log.back().term) << "\n";
    for (const auto& [name, n] : done_) out << "fault: " << name << " x" << n << "\n";
    for (const auto& [kind, all] : found)
        for (size_t i = 0; i < std::min<size_t>(all.size(), 5); ++i) out << kind << ": " << all[i] << "\n";
    for (const std::string& d : fail_.details()) out << d << "\n";
    out.close();
    std::ifstream in(o_.cluster.out + "/summary.txt");
    for (std::string l; std::getline(in, l);) std::printf("%s\n", l.c_str());
    return pass ? 0 : 1;
}

int Run::run() {
    if (std::filesystem::exists(o_.cluster.out + "/node-a")) {
        std::fprintf(stderr, "ChaosHarness: %s holds a run: give each its own --out\n", o_.cluster.out.c_str());
        return 2;
    }
    std::filesystem::create_directories(o_.cluster.out);
    std::vector<uint16_t> ports;
    for (int i = 0; i < cluster_.size(); ++i) ports.push_back(uint16_t(o_.cluster.portBase + 10 * i + 3));
    std::string err;
    if (!feeds_.start(ports, rec_, err)) {
        std::fprintf(stderr, "ChaosHarness: %s\n", err.c_str());
        return 2;
    }
    if (cluster_.start()) {
        startLoad();
        if (o_.quiet) hold(o_.seconds);
        else if (o_.cluster.phase1) phase1();
        else if (sleepSec(2); true) faults();
    }
    return finish();
}

}  // namespace

int main(int argc, char** argv) {
    std::signal(SIGPIPE, SIG_IGN);
    Options o;
    if (!parse(argc, argv, o)) {
        std::fprintf(stderr,
                     "usage: ChaosHarness --engine PATH --slow-disk LIB --out DIR [--seconds S] [--seed N]\n"
                     "         [--engines 2|3] [--rate R] [--clients C] [--journal-max-mb MB]\n"
                     "         [--port-base B] [--phase1] [--quiet] [--no-kills]\n"
                     "       ChaosHarness --self-test [--port-base B]\n");
        return 2;
    }
    try {
        if (!o.selfTest) return Run(o).run();
        const std::string bad = selfTest() + proxySelfTest(uint16_t(o.cluster.portBase + 60));
        std::printf("%s", bad.empty() ? "PASS: every rule catches what it is for; the proxy does what it says\n"
                                      : bad.c_str());
        return bad.empty() ? 0 : 1;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "ChaosHarness: %s\n", e.what());
        return 2;
    }
}
