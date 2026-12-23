// FailoverHarness — a primary OrderEngine killed under load and its standby
// promoted, with the soak harness's clients (docs/Runbook.md §10).
//
//   1. A primary (node-a) under order flow. A standby (node-b) made from a copy
//      of its files while it runs, attached with --standby-of.
//   2. A reload that would change the shared configuration: refused.
//   3. `--behind-sec`: the standby is kill -9ed that long before the primary and
//      started again after it, so that orders are acknowledged and never
//      shipped. (Stopping it with SIGSTOP does not do: what the primary sends
//      waits in the socket's buffer, and it reads that once it goes on.) Then
//      kill -9 the primary.
//   4. S is the standby's last record. Its journal must be the primary's,
//      record for record, up to S.
//   5. POST /promote: refused without the token and without the confirmation,
//      then taken.
//   6. Every client resumes on node-b after its last report or, if it holds
//      reports of records past S, after its last one that is not. No gap, no
//      repeat, and the stream read again from 0 is the one it saw.
//   7. An acknowledged order is in node-b's streams if and only if its record
//      is at or before S. Nothing acknowledged after the promotion is missing.
//   8. More flow; the reports describe /book; node-b restarts without
//      --standby-of with the same book; node-a, rebuilt from a copy of node-b,
//      attaches to it as the standby.
//
// --inject-skip 1 takes one resting order's record out of the standby's journal
// before the promotion, as a standby that skipped a record would have it: the
// run must then FAIL (scripts/standby_failover.sh self-test).
//
// Exit 0: PASS; 1: FAIL; 2: could not run. The verdict is DIR/summary.txt.
//
// Usage: FailoverHarness --engine PATH --out DIR [--rate R] [--participants P]
//          [--load-sec S] [--behind-sec S] [--port-base B] [--seed N] [--inject-skip 0|1]

#include "soak/SoakDropCopy.h"
#include "soak/SoakFlow.h"


#include <csignal>

using namespace soak;

namespace {

constexpr double kGtdMaxLifeSec = 4;   // none may expire between the kill and the resumes

struct Config {
    std::string engine, out;
    double rate{400}, loadSec{8}, behindSec{3};
    size_t participants{4}, symbols{4};
    uint16_t portBase{30300};
    uint64_t seed{1};
    bool injectSkip{false};
};

bool parseArgs(int argc, char** argv, Config& c) {
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (i + 1 >= argc) return false;
        const char* v = argv[++i];
        if (a == "--engine") c.engine = v;
        else if (a == "--out") c.out = v;
        else if (a == "--rate") c.rate = std::atof(v);
        else if (a == "--participants") c.participants = size_t(std::atoi(v));
        else if (a == "--load-sec") c.loadSec = std::atof(v);
        else if (a == "--behind-sec") c.behindSec = std::atof(v);
        else if (a == "--port-base") c.portBase = uint16_t(std::atoi(v));
        else if (a == "--seed") c.seed = std::strtoull(v, nullptr, 10);
        else if (a == "--inject-skip") c.injectSkip = std::atoi(v) != 0;
        else return false;
    }
    return !c.engine.empty() && !c.out.empty() && c.rate > 0 && c.participants > 0 &&
           c.participants < 900 && c.loadSec >= 1 && c.behindSec >= 0;
}

// A copy of `journal`'s log records: a live file must not be opened by a tool.
std::vector<JournalEntry> logRecords(const std::string& journal, const std::string& scratch) {
    const std::string copy = scratch + "/records.wal";
    std::filesystem::copy_file(journal, copy, std::filesystem::copy_options::overwrite_existing);
    std::vector<JournalEntry> out;
    {
        Journal j(copy);
        for (const JournalEntry& e : j.readAll(true, false))
            if (e.logIndex != 0) out.push_back(e);
    }
    std::filesystem::remove(copy);
    return out;
}

// The same record in two journals: all but its place in the file and the CRC over that.
bool sameRecord(JournalEntry a, JournalEntry b) {
    a.sequenceNumber = b.sequenceNumber = 0;
    a.checksum = b.checksum = 0;
    return std::memcmp(&a, &b, sizeof a) == 0;
}

class Failover {
public:
    explicit Failover(Config c) : cfg_(std::move(c)) {}
    int run();

private:
    struct Node {
        Engine engine;
        std::string dir;
        uint16_t replicationPort{0};
        std::string file(const char* name) const { return dir + "/" + name; }
    };

    void event(const std::string& what) {
        std::ofstream(cfg_.out + "/events.log", std::ios::app) << "[t+" << monoSec() << "s] " << what << "\n";
        std::printf("[failover t+%.1fs] %s\n", monoSec(), what.c_str());
        std::fflush(stdout);
    }
    bool fail(const std::string& kind, const std::string& detail) {
        sh_.fail.add(kind, detail);
        return false;
    }

    void setup();
    void setupNode(Node& n, const char* id, uint16_t ports);
    std::vector<std::string> nodeArgs(const Node& n, const Node* primary) const;
    std::string replication(Node& n) { return httpGet(n.engine.adminPort, "/replication", n.engine.token); }
    void copyFiles(const Node& from, const Node& to);
    bool attach(Node& standby, Node& primary);
    bool startPrimary();
    bool refuseReload();
    bool killPrimary();
    bool settle();
    bool skipARecord();
    void compareJournals();
    bool promote();
    bool resumeClients();
    void judgeStreams();
    bool restartAndRejoin();
    int verdict();

    Config cfg_;
    Shared sh_;
    Node a_, b_;
    Participants parts_;
    std::vector<ParticipantId> ids_;
    std::map<OrderId, uint64_t> primaryIndex_;   // of every new order's record on node-a
    std::map<ParticipantId, std::vector<OrderId>> ackedByPrimary_;
    uint64_t lastOnPrimary_{0}, lastOnStandby_{0}, term_{0};
    uint64_t acked_{0}, lost_{0}, takenBack_{0};
};

void Failover::setupNode(Node& n, const char* id, uint16_t ports) {
    n.dir = cfg_.out + "/" + id;
    std::filesystem::create_directories(n.dir);
    n.engine.bin = cfg_.engine;
    n.engine.logPath = cfg_.out + "/" + id + ".log";
    n.engine.token = "failover-admin-token-" + std::to_string(cfg_.seed);
    n.engine.gatewayPort = ports;
    n.engine.adminPort = uint16_t(ports + 1);
    n.replicationPort = uint16_t(ports + 2);
    n.engine.env = {"OB_ADMIN_TOKEN=" + n.engine.token, std::string("OB_NODE_ID=") + id,
                    "OB_CLUSTER_ID=failover"};
    writeVenue(n.dir, ids_, cfg_.symbols, sh_.minPrice, sh_.maxPrice,
               long(cfg_.rate / double(cfg_.participants)));
}

std::vector<std::string> Failover::nodeArgs(const Node& n, const Node* primary) const {
    const auto s = [](auto v) { return std::to_string(v); };
    std::vector<std::string> args = {
        "--threads", "2", "--symbols", s(cfg_.symbols), "--port", s(n.engine.adminPort),
        "--gateway-port", s(n.engine.gatewayPort), "--config", n.file("engine.conf"),
        "--journal", n.file("journal.wal"), "--report-store", n.file("reports.store"),
        "--participant-credentials", n.file("participants.conf"),
        "--replicate-listen", "127.0.0.1:" + s(n.replicationPort)};
    if (primary) {
        args.push_back("--standby-of");
        args.push_back("127.0.0.1:" + s(primary->replicationPort));
    }
    return args;
}

void Failover::setup() {
    std::filesystem::create_directories(cfg_.out + "/scratch");
    for (size_t i = 0; i < cfg_.participants; ++i) ids_.push_back(100 + i);
    setupNode(a_, "node-a", cfg_.portBase);
    setupNode(b_, "node-b", uint16_t(cfg_.portBase + 3));
    sh_.gatewayPort = a_.engine.gatewayPort;
    sh_.symbols = cfg_.symbols;
    sh_.ratePerParticipant = cfg_.rate / double(cfg_.participants);
    sh_.dayOrders = false;   // no session schedule
    sh_.gtdMinLifeSec = 1;
    sh_.gtdMaxLifeSec = kGtdMaxLifeSec;
    sh_.seed = cfg_.seed;
    sh_.keepHistory = true;
    sh_.mid.reset(new std::atomic<int64_t>[cfg_.symbols]);
    for (size_t s = 0; s < cfg_.symbols; ++s) sh_.mid[s] = sh_.midStart;
    for (const ParticipantId p : ids_)
        parts_.push_back(std::make_unique<Participant>(sh_, p, "p" + std::to_string(p), soakSecret(p)));
}

// Runbook §10, "Setting up a standby": the journal, its term file, then the
// report store, which may be ahead of the journal and not behind it.
void Failover::copyFiles(const Node& from, const Node& to) {
    for (const char* f : {"journal.wal", "journal.wal.term", "reports.store"})
        std::filesystem::copy_file(from.file(f), to.file(f),
                                   std::filesystem::copy_options::overwrite_existing);
}

bool Failover::attach(Node& standby, Node& primary) {
    copyFiles(primary, standby);
    standby.engine.args = nodeArgs(standby, &primary);
    std::string err;
    if (!standby.engine.spawn(err)) return fail("standby_not_started", err);
    std::string view;
    for (const double end = monoSec() + 60; monoSec() < end; sleepSec(0.1)) {
        if (!standby.engine.alive())
            return fail("standby_exited", standby.engine.logTail(15));
        view = replication(standby);
        if (view.find("\"role\":\"standby\"") != std::string::npos &&
            view.find("\"connected\":true") != std::string::npos && jsonNum(view, "lagRecords") == 0 &&
            replication(primary).find("\"connected\":true") != std::string::npos)
            break;
        if (monoSec() + 0.2 >= end) return fail("standby_not_attached", view + "\n" + standby.engine.logTail(15));
    }
    int code = 0;
    const std::string ready = httpGet(standby.engine.adminPort, "/readyz", standby.engine.token, &code);
    if (code != 503) fail("standby_said_ready", ready);
    if (const int fd = dialLoopback(standby.engine.gatewayPort, 1); fd >= 0) {
        ::close(fd);
        fail("standby_order_port_open", "a standby accepted a connection on its order port");
    }
    return true;
}

bool Failover::startPrimary() {
    a_.engine.args = nodeArgs(a_, nullptr);
    std::string err;
    double took = 0;
    if (!a_.engine.start(err, took)) return fail("primary_boot_failed", err + "\n" + a_.engine.logTail(15));
    sh_.engineUp = true;
    ++sh_.epoch;
    for (auto& p : parts_) p->start();
    if (!waitReady(sh_, parts_, sh_.epoch, 60)) return false;
    sh_.load = true;
    event("node-a is the primary, " + std::to_string(long(cfg_.rate)) + " requests/s");
    sleepSec(cfg_.loadSec / 2);
    return true;
}

// SIGHUP with another rate limit while a standby is attached.
bool Failover::refuseReload() {
    const std::string conf = a_.file("engine.conf");
    std::string original;
    {
        std::ifstream in(conf);
        original.assign(std::istreambuf_iterator<char>(in), {});
    }
    std::ofstream(conf, std::ios::app) << "rate_limit.default_rate = 999999\n";
    ::kill(a_.engine.pid, SIGHUP);
    bool refused = false;
    for (const double end = monoSec() + 10; !refused && monoSec() < end; sleepSec(0.1))
        refused = a_.engine.logTail(40).find("reload refused, nothing changed") != std::string::npos;
    std::ofstream(conf, std::ios::trunc) << original;
    return refused || fail("reload_not_refused", a_.engine.logTail(10));
}

bool Failover::killPrimary() {
    sh_.noNewGtd = true;
    sleepSec(std::max(cfg_.loadSec / 2, kGtdMaxLifeSec + 2));
    if (!b_.engine.alive()) return fail("standby_exited", b_.engine.logTail(15));
    if (cfg_.behindSec > 0) {
        b_.engine.kill9();
        sleepSec(cfg_.behindSec);
    }
    sh_.engineUp = false;
    a_.engine.kill9();
    sh_.load = false;
    if (std::string err; cfg_.behindSec > 0 && !b_.engine.spawn(err))
        return fail("standby_not_started", err);
    if (!waitIdle(parts_, 60)) return fail("requests_stuck", "after the kill");
    for (auto& p : parts_) {
        ackedByPrimary_[p->id()] = p->ackedOrders();
        acked_ += ackedByPrimary_[p->id()].size();
    }
    event("kill -9 of node-a after " + std::to_string(acked_) + " acknowledged new orders");
    return true;
}

// The standby has applied all it was sent and knows its primary is gone.
bool Failover::settle() {
    long long last = -1;
    double since = monoSec();
    for (const double end = monoSec() + 60; monoSec() < end; sleepSec(0.1)) {
        const std::string view = replication(b_);
        const long long at = jsonNum(view, "ackedIndex");
        if (at != last || at < 0 || view.find("\"connected\":false") == std::string::npos) {
            last = at;
            since = monoSec();
        } else if (monoSec() - since > 1) {
            term_ = uint64_t(jsonNum(view, "term"));
            return true;
        }
    }
    return fail("standby_never_settled", replication(b_) + "\n" + b_.engine.logTail(15));
}

// Rewrite the standby's journal without the last order that rests untouched,
// closing the numbering up, and make its report store again from that: what a
// standby that skipped the record would hold, and nothing else in it would say.
bool Failover::skipARecord() {
    b_.engine.kill9();
    const std::string journal = b_.file("journal.wal"), store = b_.file("reports.store");
    const Durable d = readDurable(journal, store, cfg_.out + "/scratch", cfg_.symbols, sh_.minPrice,
                                  sh_.maxPrice, ids_);
    std::vector<JournalEntry> records = logRecords(journal, cfg_.out + "/scratch");
    size_t skip = records.size();
    // Not the last record: a journal without that is only a shorter prefix.
    for (size_t i = records.empty() ? 0 : records.size() - 1; i-- > 0 && skip == records.size();) {
        const auto it = d.orders.find(records[i].orderId);
        if (records[i].entryType == JournalEntry::Type::AddOrder && it != d.orders.end() &&
            it->second.cum == 0)
            skip = i;
    }
    if (skip == records.size()) return fail("nothing_to_skip", "no order rests");
    const uint64_t index = records[skip].logIndex;
    records.erase(records.begin() + long(skip));
    for (size_t i = skip; i < records.size(); ++i) --records[i].logIndex;
    std::filesystem::remove(journal);
    std::filesystem::remove(store);
    std::string err;
    {
        Journal j(journal);
        // appendReplicated checks each record's CRC, and numbers are under it.
        for (JournalEntry& e : records) e.checksum = computeCRC32(&e, offsetof(JournalEntry, checksum));
        if (!j.setTerm(term_) || !j.appendReplicated(records, err)) return fail("skip_not_injected", err);
    }
    event("INJECTED: record " + std::to_string(index) + " taken out of node-b's journal");
    if (!b_.engine.spawn(err)) return fail("standby_not_started", err);
    for (const double end = monoSec() + 60; monoSec() < end; sleepSec(0.1))
        if (b_.engine.alive() && jsonNum(replication(b_), "term") > 0) return true;
    return fail("standby_exited", b_.engine.logTail(15));
}

// Item 4: a prefix, record for record.
void Failover::compareJournals() {
    const auto primary = logRecords(a_.file("journal.wal"), cfg_.out + "/scratch");
    const auto standby = logRecords(b_.file("journal.wal"), cfg_.out + "/scratch");
    if (primary.empty() || standby.empty() || primary.front().logIndex != 1 ||
        standby.front().logIndex != 1) {
        fail("journal_not_whole", "a checkpoint cut one of the journals: run a shorter load");
        return;
    }
    lastOnPrimary_ = primary.back().logIndex;
    lastOnStandby_ = standby.back().logIndex;
    for (const JournalEntry& e : primary)
        if (e.entryType == JournalEntry::Type::AddOrder) primaryIndex_.emplace(OrderId{e.orderId}, uint64_t{e.logIndex});
    if (standby.size() > primary.size())
        fail("standby_ahead", "node-b holds records node-a's journal does not");
    for (size_t i = 0; i < std::min(primary.size(), standby.size()); ++i)
        if (!sameRecord(primary[i], standby[i])) {
            fail("standby_record_differs", "at index " + std::to_string(i + 1) + " of " +
                                               std::to_string(lastOnStandby_));
            break;
        }
    event("node-a's journal ends at record " + std::to_string(lastOnPrimary_) + ", node-b's at " +
          std::to_string(lastOnStandby_));
}

bool Failover::promote() {
    const std::string dead = "old primary is dead";
    const uint16_t port = b_.engine.adminPort;
    int code = 0;
    httpAsk("POST", port, "/promote", "not-the-token", dead, &code);
    if (code != 401) fail("promote_without_token", "answered " + std::to_string(code));
    httpAsk("POST", port, "/promote", b_.engine.token, "", &code);
    if (code != 400) fail("promote_without_confirmation", "answered " + std::to_string(code));
    const std::string said = httpAsk("POST", port, "/promote", b_.engine.token, dead, &code);
    if (code != 200 || jsonNum(said, "term") != static_cast<long long>(term_ + 1))
        return fail("promote_failed", std::to_string(code) + " " + said + "\n" + b_.engine.logTail(15));
    std::string err;
    if (!b_.engine.awaitReady(err)) return fail("promoted_not_ready", err);
    event("node-b promoted: term " + std::to_string(term_ + 1));
    return true;
}

bool Failover::resumeClients() {
    sh_.gatewayPort = b_.engine.gatewayPort;
    sh_.noNewGtd = false;
    sh_.engineUp = true;
    ++sh_.epoch;
    if (!waitReady(sh_, parts_, sh_.epoch, 120)) return false;
    for (auto& p : parts_) takenBack_ += p->c.takenBack;
    event("every client resumed on node-b; reports of lost records taken back: " +
          std::to_string(takenBack_));
    sh_.load = true;
    sleepSec(cfg_.loadSec / 2);
    sh_.noNewGtd = true;
    sleepSec(kGtdMaxLifeSec + 2);   // the reports of the last expiries included
    sh_.load = false;
    if (!waitIdle(parts_, 60)) return fail("requests_stuck", "after the failover");
    sleepSec(2);
    if (const std::string bad = bookMismatch(parts_, cfg_.symbols, b_.engine.adminPort, b_.engine.token);
        !bad.empty())
        fail("book_differs_from_reports", bad);
    return true;
}

// Where `f` is not, byte for byte, the report its owner was sent. Empty if it is.
std::string firstDifference(const std::string& sent, const Frame& f) {
    const std::string now(reinterpret_cast<const char*>(&f.r), kReportBytes);
    if (sent.empty() || sent == now) return {};
    size_t at = 0;
    while (sent[at] == now[at]) ++at;
    char text[120];
    std::snprintf(text, sizeof text, "report %llu differs first at byte %zu: sent %02x, node-b has %02x",
                  static_cast<unsigned long long>(f.stream.streamSeq), at,
                  static_cast<unsigned char>(sent[at]), static_cast<unsigned char>(now[at]));
    return text;
}

// Items 6 and 7, from what node-b sends whoever asks.
void Failover::judgeStreams() {
    for (auto& p : parts_) {
        const std::string who = "participant " + std::to_string(p->id());
        std::set<OrderId> named;
        uint64_t end = 0;
        std::string err;
        std::string differs;
        const StreamTrack live = p->stream();
        const StreamTrack again = readStreamFromZero(b_.engine.gatewayPort, "audit", kDropCopySecret,
                                                     p->id(), end, err,
                                                     [&](const Frame& f) {
                                                         named.insert(f.r.orderId);
                                                         if (differs.empty())
                                                             differs = firstDifference(p->reportBytes(f.stream.streamSeq), f);
                                                     });
        if (!err.empty()) fail("stream_unreadable", who + ": " + err);
        if (again.last != live.last || again.digest != live.digest)
            fail("stream_differs", who + ": saw " + std::to_string(live.last) + " reports, node-b has " +
                                       std::to_string(again.last) + (differs.empty() ? "" : "; " + differs));
        const auto& before = ackedByPrimary_[p->id()];
        const std::vector<OrderId> all = p->ackedOrders();
        for (size_t i = 0; i < all.size(); ++i) {
            const std::string order = who + " order " + std::to_string(all[i]);
            const bool kept = named.count(all[i]) != 0;
            if (i >= before.size()) {
                if (!kept) fail("acked_order_missing", order + ", acknowledged by node-b");
                continue;
            }
            const auto at = primaryIndex_.find(gatewayOrderId(p->id(), all[i]));
            if (at == primaryIndex_.end()) {
                fail("acked_order_not_journaled", order);
                continue;
            }
            if (!kept) ++lost_;
            if (kept != (at->second <= lastOnStandby_))
                fail(kept ? "unshipped_order_kept" : "acked_order_missing",
                     order + ", record " + std::to_string(at->second) + "; node-b's last was " +
                         std::to_string(lastOnStandby_));
        }
    }
    event("acknowledged by node-a and lost: " + std::to_string(lost_) + " of " + std::to_string(acked_));
    if (cfg_.behindSec > 0 && lost_ == 0)
        fail("nothing_was_lost", "the standby's absence left no acknowledged order unshipped: the run proves less than it says");
}

// Item 8, and Runbook §10 "Rebuilding the old primary".
bool Failover::restartAndRejoin() {
    const auto books = [&] {
        std::string all;
        for (size_t s = 0; s < cfg_.symbols; ++s)
            all += httpGet(b_.engine.adminPort, "/book?symbolId=" + std::to_string(s), b_.engine.token);
        return all;
    };
    const std::string before = books();
    sh_.engineUp = false;
    double took = 0;
    if (!b_.engine.stop(60, took)) fail("stop_not_clean", b_.engine.logTail(15));
    b_.engine.args = nodeArgs(b_, nullptr);
    std::string err;
    if (!b_.engine.start(err, took)) return fail("restart_failed", err + "\n" + b_.engine.logTail(15));
    if (books() != before) fail("restart_changed_the_book", "node-b without --standby-of");
    if (jsonNum(replication(b_), "term") != static_cast<long long>(term_ + 1))
        fail("restart_lost_the_term", replication(b_));
    if (!attach(a_, b_)) return false;
    event("node-a, rebuilt from node-b, is its standby");
    a_.engine.stop(60, took);
    b_.engine.stop(60, took);
    return true;
}

int Failover::run() {
    if (std::filesystem::exists(cfg_.out + "/node-a")) {
        std::fprintf(stderr, "FailoverHarness: %s holds a run: give each its own --out\n", cfg_.out.c_str());
        return 2;
    }
    setup();
    const bool ran = startPrimary() && attach(b_, a_) && refuseReload() && killPrimary() && settle() &&
                     (!cfg_.injectSkip || skipARecord());
    if (ran) {
        compareJournals();
        auto d = std::make_shared<Durable>(readDurable(b_.file("journal.wal"), b_.file("reports.store"),
                                                       cfg_.out + "/scratch", cfg_.symbols, sh_.minPrice,
                                                       sh_.maxPrice, ids_));
        if (!d->error.empty()) fail("durable_read_failed", d->error);
        d->failover = true;
        {
            std::lock_guard<std::mutex> l(sh_.crashM);
            sh_.crashEpoch = sh_.epoch + 1;
            sh_.durable = d;
        }
        if (promote()) {
            if (resumeClients()) judgeStreams();
            restartAndRejoin();
        }
    }
    sh_.stop = true;
    for (auto& p : parts_) p->join();
    a_.engine.kill9();
    b_.engine.kill9();
    return verdict();
}

int Failover::verdict() {
    const auto counts = sh_.fail.counts();
    std::ofstream out(cfg_.out + "/summary.txt");
    out << "VERDICT: " << (counts.empty() ? "PASS" : "FAIL") << "\n";
    for (const auto& [kind, n] : counts) out << "reason: " << kind << " x" << n << "\n";
    out << "node-a last record: " << lastOnPrimary_ << "\nnode-b last record at the promotion: "
        << lastOnStandby_ << "\nnew orders node-a acknowledged: " << acked_
        << "\nof them lost, all past that record: " << lost_
        << "\nreports of lost records clients took back: " << takenBack_ << "\n";
    for (const std::string& d : sh_.fail.details()) out << d << "\n";
    out.close();
    std::ifstream in(cfg_.out + "/summary.txt");
    for (std::string l; std::getline(in, l);) std::printf("%s\n", l.c_str());
    return counts.empty() ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
    std::signal(SIGPIPE, SIG_IGN);
    Config c;
    if (!parseArgs(argc, argv, c)) {
        std::fprintf(stderr, "usage: FailoverHarness --engine PATH --out DIR [--rate R] [--participants P]\n"
                             "         [--load-sec S] [--behind-sec S] [--port-base B] [--seed N]\n"
                             "         [--inject-skip 0|1]\n");
        return 2;
    }
    try {
        return Failover(c).run();
    } catch (const std::exception& e) {   // a file the harness itself could not copy
        std::fprintf(stderr, "FailoverHarness: %s\n", e.what());
        return 2;
    }
}
