#pragma once

// The nodes of a chaos run, as an operator and a supervisor see them: real
// OrderEngine processes, a FaultProxy on every link, the promotions, the
// restarts, and what each node holds at the end.
//
// Ports, from --port-base B (30400): node i has its order port at B+10i, admin
// at +1, replication at +2, and its feed is heard at +3. Node i dials node j
// through the proxy at B+40+3i+j.

#include "../soak/SoakFlow.h"
#include "ChaosClient.h"
#include "FaultProxy.h"

#include <array>
#include <csignal>

namespace chaos {

constexpr int kDeposedExit = 75;   // a deposed primary's exit status: restart it

struct ClusterConfig {
    std::string engine, slowDisk, out;
    uint16_t portBase{30400};
    size_t clients{8}, symbols{4};
    double rate{400};
    uint64_t seed{1};
    bool phase1{false};      // node-a ships to node-b, asynchronously; no third node
    bool witness{true};      // node-c keeps the journal only
    int journalMaxMb{0};     // checkpoint past this; 0: only at the engine's thresholds
};

struct View {   // GET /replication
    bool up{false}, primary{false}, replica{false}, connected{false};
    bool leadingWitness{false};   // elected, and nobody trades
    bool needsCopy{false};        // the primary has checkpointed past what it holds; a witness too
    long long term{-1}, last{-1}, committed{-1};
};

class Cluster {
public:
    struct Node {
        soak::Engine engine;
        std::string name, dir;
        uint16_t replicationPort{0}, feedPort{0};
        bool hasBook{true}, stopped{false};   // SIGSTOPped
        std::vector<LogRecord> leftBehind;    // its journal when it was last deposed
        std::string file(const std::string& f) const { return dir + "/" + f; }
        std::string stall() const { return dir + "/disk-stalled"; }
    };

    Cluster(ClusterConfig c, Recorder& rec, soak::Failures& fail)
        : cfg_(std::move(c)), rec_(rec), fail_(fail), size_(cfg_.phase1 ? 2 : 3) {}
    ~Cluster() {
        polling_ = false;
        for (auto& t : pollers_) t.join();
        for (int i = 0; i < size_; ++i) kill(i);
    }

    int size() const { return size_; }
    Node& node(int i) { return nodes_[size_t(i)]; }
    const std::vector<ParticipantId>& participants() const { return ids_; }

    void event(const std::string& what) {
        std::lock_guard<std::mutex> l(logM_);
        char at[32];
        std::snprintf(at, sizeof at, "[t+%.2fs] ", monoSec());
        std::ofstream(cfg_.out + "/events.log", std::ios::app) << at << what << "\n";
        std::printf("%s%s\n", at, what.c_str());
        std::fflush(stdout);
    }

    bool start() {
        std::filesystem::create_directories(cfg_.out + "/scratch");
        for (size_t i = 0; i < cfg_.clients; ++i) ids_.push_back(100 + i);
        std::string err;
        for (int i = 0; i < size_; ++i) {
            for (int j = 0; j < size_; ++j)
                if (i != j && !link(i, j).start(proxyPort(i, j), uint16_t(base(j) + 2),
                                                cfg_.seed * 31 + uint64_t(3 * i + j), err))
                    return fail("proxy_not_started", err);
            setup(i);
        }
        if (cfg_.phase1) return startPair();
        for (int i = 0; i < size_; ++i)
            if (!spawn(i)) return false;
        poll();
        return promote(0, 60, false);
    }

    bool spawn(int i) {
        std::string err;
        if (!node(i).engine.spawn(err)) return fail("node_not_started", node(i).name + ": " + err);
        return true;
    }
    void kill(int i) {
        node(i).engine.kill9();
        node(i).stopped = false;
        std::filesystem::remove(node(i).stall());
    }
    void pause(int i, bool on) {
        if (node(i).engine.pid <= 0 || node(i).stopped == on) return;
        ::kill(node(i).engine.pid, on ? SIGSTOP : SIGCONT);
        node(i).stopped = on;
    }
    void stallDisk(int i, bool on) {
        if (on) std::ofstream(node(i).stall()) << "stalled\n";
        else std::filesystem::remove(node(i).stall());
    }

    // Everything node `from` sends to node `to`, over whichever of them dialled.
    void shape(int from, int to, Shape s) {
        link(from, to).set(true, s);
        link(to, from).set(false, s);
    }
    void healLinks() {
        for (int i = 0; i < size_; ++i)
            for (int j = 0; j < size_; ++j)
                if (i != j) link(i, j).heal();
    }
    void cutLinks(int i) {
        for (int j = 0; j < size_; ++j)
            if (j != i) {
                link(i, j).cut();
                link(j, i).cut();
            }
    }

    View view(int i) {
        View v;
        Node& n = node(i);
        if (n.engine.pid <= 0 || n.stopped) return v;
        int code = 0;
        const std::string body = soak::httpGet(n.engine.adminPort, "/replication", n.engine.token, &code);
        v.up = code == 200;
        v.primary = body.find("\"role\":\"primary\"") != std::string::npos;
        v.replica = body.find("\"role\":\"replica\"") != std::string::npos;
        v.leadingWitness = body.find("\"role\":\"leading-witness\"") != std::string::npos;
        v.needsCopy = !v.primary && body.find("a copy of the primary's journal is needed") != std::string::npos;
        v.connected = body.find("\"connected\":true") != std::string::npos;
        v.term = soak::jsonNum(body, "term");
        v.last = soak::jsonNum(body, "durableIndex");
        v.committed = soak::jsonNum(body, "committedIndex");
        return v;
    }
    // The node that took orders last by term; -1 when there is none.
    int primary() {
        int best = -1;
        long long term = -1;
        for (int i = 0; i < size_; ++i)
            if (const View v = view(i); v.up && v.primary && v.term > term) {
                best = i;
                term = v.term;
            }
        return best;
    }

    // One POST /promote. True once the node says it is the primary.
    bool askPromote(int i, std::string& said) {
        int code = 0;
        Node& n = node(i);
        const double asked = monoSec();
        said = soak::httpAsk("POST", n.engine.adminPort, "/promote", n.engine.token,
                             cfg_.phase1 ? "old primary is dead" : "", &code);
        if (code == 200) {
            rec_.elected(i, uint64_t(soak::jsonNum(said, "term")), monoSec());
            ++promotions;
            slowestPromotion = std::max(slowestPromotion.load(), monoSec() - asked);
        }
        said = std::to_string(code) + " " + said;
        if (code == 0) return lostAnswer(i, said);
        noQuorumYet += said.find(", but no quorum") != std::string::npos;
        event("promote " + n.name + ": " + said);
        return code == 200;
    }
    // The connection ended without an answer. What became of the promotion is
    // the node's to say, as an operator would ask it: it may be the primary.
    bool lostAnswer(int i, const std::string& said) {
        event("promote " + node(i).name + ": " + said);
        ++lostAnswers;
        for (const double end = monoSec() + 5; monoSec() < end; sleepSec(0.2))
            if (const View v = view(i); v.up && v.primary) {
                event(node(i).name + " is the primary of term " + std::to_string(v.term) + " all the same");
                rec_.elected(i, uint64_t(v.term), monoSec());
                ++promotions;
                return true;
            }
        return false;
    }
    // The Runbook's two steps, the first: the witness leads, tells everyone who
    // asks that nobody trades, and `i` gets what it lacks. True once it has.
    bool witnessHandsOver(int i, double end) {
        Node& w = node(2);
        if (w.engine.pid <= 0 || w.stopped) return false;
        std::string said;
        if (!askPromote(2, said) && !view(2).leadingWitness) return false;
        int code = 0;
        const std::string ready = soak::httpGet(w.engine.adminPort, "/readyz", w.engine.token, &code);
        if (view(2).leadingWitness && (code != 503 || ready.find("nobody_trades") == std::string::npos))
            return fail("witness_looks_ready", std::to_string(code) + " " + ready);
        for (; monoSec() < end; sleepSec(0.05)) {
            tend();
            const View from = view(2), to = view(i);
            if (!from.leadingWitness) return false;   // another was elected over it
            if (to.up && to.replica && to.last >= from.last && from.committed >= from.last) {
                event(node(i).name + " has the witness's records");
                ++handovers;
                return true;
            }
        }
        return false;
    }
    // Ask `first`, then every other node with a book, until one is promoted.
    //
    // An order needs the primary and one more disk. When that was the witness's,
    // the only other book lacks it and must not win: then the witness leads
    // first, hands it on, and the book is asked again (docs/Runbook.md §10). It
    // is counted, once the two journals say it is so, and whether or not the old
    // primary is back somebody must be promoted within `limit`.
    bool promote(int first, double limit, bool during = true) {
        std::string said;
        failovers += during;
        bool counted = false;
        int i = first;
        for (const double end = monoSec() + limit; monoSec() < end; sleepSec(0.3)) {
            tend();
            if (node(i).hasBook && node(i).engine.pid > 0 && !node(i).stopped && view(i).replica) {
                if (askPromote(i, said)) return true;
                if (lacksWhatTheWitnessHas(i)) {
                    if (!counted) ++witnessAhead;
                    counted = true;
                    event(node(i).name + " lacks records the witness has");
                    if (witnessHandsOver(i, end)) continue;   // ask it again, at once
                }
            }
            i = (i + 1) % size_;
        }
        return fail("no_promotion", "none within " + std::to_string(int(limit)) + " s; last: " + said);
    }

    // The supervisor: a node that stepped down (exit 75) is started again. Any
    // other exit is a finding.
    void tend() {
        for (int i = 0; i < size_; ++i) {
            Node& n = node(i);
            if (n.engine.pid <= 0 || n.stopped || n.engine.alive()) continue;
            const int st = n.engine.lastExit;
            if (!WIFEXITED(st) || WEXITSTATUS(st) != kDeposedExit) {
                fail("node_died", n.name + ", wait status " + std::to_string(st) + "\n" +
                                      n.engine.logTail(12));
            } else {
                event(n.name + " stepped down and is restarted");
                ++stepDowns;
                keepJournal(i);
            }
            spawn(i);
        }
    }
    // The Runbook's "Replacing a node by hand": the primary has checkpointed past
    // what a node holds, and no node sends a checkpoint yet (phase 4), so it can
    // never catch up alone. Its disk is whole, so it keeps its own term and vote.
    // Counted, and the checker holds the node to all that it holds the others to.
    bool replaceWhoNeedsACopy() {
        const int p = primary();
        if (p < 0) return true;
        for (int i = 0; i < size_; ++i) {
            const View v = view(i);
            if (!v.needsCopy || v.term != view(p).term) continue;
            Node &from = node(p), &to = node(i);
            event(to.name + " is behind a checkpoint and is replaced with a copy of " + from.name);
            kill(i);
            std::vector<std::string> files{"journal.wal"};   // first, as the Runbook says
            if (to.hasBook) files.push_back("reports.store");
            for (const std::string& f : files)
                std::filesystem::copy_file(from.file(f), to.file(f),
                                           std::filesystem::copy_options::overwrite_existing);
            std::ofstream(to.file("trace.jsonl"), std::ios::app)
                << "{\"ts\":" << uint64_t(monoSec() * 1e9) << ",\"a\":\"Copy\",\"n\":\"" << to.name
                << "\",\"t\":" << v.term << ",\"from\":\"" << from.name << "\"}\n";
            ++copies;
            if (!spawn(i)) return false;
        }
        return true;
    }
    // What `i` holds before the others make it cut anything.
    void keepJournal(int i) { node(i).leftBehind = log(i); }
    // How many of those records the primary does not have, so were cut. Asked
    // after each fault: a checkpoint drops what a later look would need.
    uint64_t takeCuts() {
        const int p = primary();
        uint64_t cuts = 0;
        for (Node& n : nodes_) {
            if (n.leftBehind.empty() || p < 0) continue;
            const std::vector<LogRecord> kept = log(p);
            for (const LogRecord& r : n.leftBehind) {
                if (kept.empty() || r.index < kept.front().index || r.index > kept.back().index) continue;
                const LogRecord& k = kept[size_t(r.index - kept.front().index)];
                cuts += k.term != r.term || k.digest != r.digest;
            }
            n.leftBehind.clear();
        }
        return cuts;
    }

    // Everything healed and running, one primary, the others attached and level.
    bool settle(double limit) {
        healLinks();
        for (int i = 0; i < size_; ++i) {
            stallDisk(i, false);
            pause(i, false);
            if (node(i).engine.pid <= 0 && !spawn(i)) return false;
        }
        const double end = monoSec() + limit;
        std::string seen;
        for (double noPrimarySince = monoSec(); monoSec() < end; sleepSec(0.1)) {
            tend();
            if (primary() >= 0) noPrimarySince = monoSec();
            if (monoSec() - noPrimarySince > 1) {
                if (!promote(int(cfg_.seed + promotions) % size_, end - monoSec(), false)) return false;
                noPrimarySince = monoSec();
            }
            if (level(seen)) return true;
            if (!replaceWhoNeedsACopy()) return false;
        }
        return fail("not_settled", seen);
    }

    // One primary, and every node at its last record with no more than what is in flight apart.
    bool level(std::string& seen) {
        seen.clear();
        int primaries = 0;
        long long low = -1, high = -1;
        bool up = true;
        for (int i = 0; i < size_; ++i) {
            const View v = view(i);
            up = up && v.up;
            primaries += v.primary;
            low = low < 0 ? v.committed : std::min(low, v.committed);
            high = std::max(high, v.last);
            seen += node(i).name + (v.up ? v.primary ? " primary" : " replica" : " down") + " term " +
                    std::to_string(v.term) + " last " + std::to_string(v.last) + " committed " +
                    std::to_string(v.committed) + "; ";
        }
        constexpr long long kInFlight = 200;
        return up && primaries == 1 && low >= 0 && high - low <= kInFlight;
    }

    // The pair of phase 1, after the load: the standby has stored the last report.
    // It is asynchronous, so until then it may be behind with nothing wrong.
    bool standbyLevel(double limit) {
        std::string body;
        for (const double end = monoSec() + limit; monoSec() < end; sleepSec(0.2)) {
            body = soak::httpGet(node(0).engine.adminPort, "/replication", node(0).engine.token);
            if (body.find("\"connected\":true") != std::string::npos && soak::jsonNum(body, "lagRecords") == 0)
                return true;
        }
        return fail("not_converged", body);
    }

    // After the load: every record on every node and known committed.
    bool converge(double limit) {
        std::string seen;
        for (const double end = monoSec() + limit; monoSec() < end; sleepSec(0.2)) {
            tend();
            std::set<long long> marks;
            seen.clear();
            for (int i = 0; i < size_; ++i) {
                const View v = view(i);
                marks.insert(v.last);
                marks.insert(v.committed);
                seen += node(i).name + " last " + std::to_string(v.last) + " committed " +
                        std::to_string(v.committed) + "; ";
            }
            if (marks.size() == 1 && *marks.begin() > 0) return true;
        }
        return fail("not_converged", seen);
    }

    // The live books first, then kill -9 all of them (a clean stop would write a
    // checkpoint) and read their files.
    std::vector<NodeEnd> finish() {
        std::vector<NodeEnd> out(static_cast<size_t>(size_));
        for (int i = 0; i < size_; ++i)
            if (node(i).hasBook) out[size_t(i)].liveBook = liveBook(i);
        for (int i = 0; i < size_; ++i) kill(i);
        for (int i = 0; i < size_; ++i) {
            NodeEnd& e = out[size_t(i)];
            e.name = node(i).name;
            e.hasBook = node(i).hasBook;
            e.log = log(i);
            if (e.hasBook) replay(i, e);
        }
        return out;
    }

    std::atomic<uint64_t> promotions{0}, stepDowns{0}, witnessAhead{0}, handovers{0};
    std::atomic<uint64_t> failovers{0};     // promotions asked for during a fault
    std::atomic<double> slowestPromotion{0};   // seconds; the vote and a quorum for the term's first record
    std::atomic<uint64_t> copies{0};        // nodes replaced: a checkpoint had passed them
    std::atomic<uint64_t> lostAnswers{0};   // of POST /promote
    std::atomic<uint64_t> noQuorumYet{0};   // answers "won the vote, but no quorum has its first record"

private:
    bool lacksWhatTheWitnessHas(int i) {
        if (!cfg_.witness) return false;
        const std::vector<LogRecord> theirs = log(i), kept = log(2);
        if (kept.empty()) return false;
        if (theirs.empty()) return true;
        const LogRecord &a = theirs.back(), &b = kept.back();
        return b.term != a.term ? b.term > a.term : b.index > a.index;
    }
    bool fail(const std::string& kind, const std::string& what) {
        event("FAIL " + kind + ": " + what);
        fail_.add(kind, what);
        return false;
    }
    uint16_t base(int i) const { return uint16_t(cfg_.portBase + 10 * i); }
    uint16_t proxyPort(int from, int to) const { return uint16_t(cfg_.portBase + 40 + 3 * from + to); }
    FaultProxy& link(int dialer, int target) { return links_[size_t(3 * dialer + target)]; }

    void setup(int i) {
        Node& n = node(i);
        n.name = std::string("node-") + char('a' + i);
        n.dir = cfg_.out + "/" + n.name;
        n.hasBook = i != 2 || !cfg_.witness;
        n.replicationPort = uint16_t(base(i) + 2);
        n.feedPort = uint16_t(base(i) + 3);
        std::filesystem::create_directories(n.dir);
        soak::writeVenue(n.dir, ids_, cfg_.symbols, 50000, 150000, long(cfg_.rate));
        n.engine.bin = cfg_.engine;
        n.engine.logPath = cfg_.out + "/" + n.name + ".log";
        n.engine.token = "chaos-admin-token-" + std::to_string(cfg_.seed);
        n.engine.gatewayPort = base(i);
        n.engine.adminPort = uint16_t(base(i) + 1);
        n.engine.env = {"OB_ADMIN_TOKEN=" + n.engine.token, "OB_NODE_ID=" + n.name,
                        "OB_CLUSTER_ID=chaos", "OB_REPLICATION_TRACE=" + n.file("trace.jsonl"),
                        "CHAOS_DISK_STALL=" + n.stall(),
#ifdef __APPLE__
                        "DYLD_INSERT_LIBRARIES=" + cfg_.slowDisk};
#else
                        "LD_PRELOAD=" + cfg_.slowDisk};
#endif
        n.engine.args = args(i);
    }

    std::vector<std::string> args(int i) {
        const auto s = [](auto v) { return std::to_string(v); };
        const auto at = [&](uint16_t port) { return "127.0.0.1:" + s(port); };
        Node& n = node(i);
        std::vector<std::string> a = {
            "--threads", "2", "--symbols", s(cfg_.symbols), "--port", s(n.engine.adminPort),
            "--gateway-port", s(n.engine.gatewayPort), "--config", n.file("engine.conf"),
            "--journal", n.file("journal.wal"), "--participant-credentials", n.file("participants.conf"),
            "--replicate-listen", at(n.replicationPort)};
        if (cfg_.journalMaxMb > 0) a.insert(a.end(), {"--journal-max-mb", s(cfg_.journalMaxMb)});
        if (n.hasBook)
            a.insert(a.end(), {"--report-store", n.file("reports.store"), "--itch-dest", at(n.feedPort),
                               "--itch-seq-file", n.file("itch.seq"), "--itch-session", FeedListener::kSession,
                               "--itch-retransmit-port", s(n.feedPort + 1)});
        else
            a.push_back("--journal-only");
        if (cfg_.phase1) {
            if (i == 1) a.insert(a.end(), {"--standby-of", at(proxyPort(1, 0))});
            return a;
        }
        std::string peers;
        for (int j = 0; j < size_; ++j)
            if (j != i) peers += (peers.empty() ? "" : ",") + std::string("node-") + char('a' + j) + "=" +
                                 at(proxyPort(i, j));
        a.insert(a.end(), {"--peers", peers});
        return a;
    }

    // Runbook §10: the standby is a copy of the running primary.
    bool startPair() {
        std::string err;
        if (!spawn(0) || !node(0).engine.awaitReady(err)) return fail("primary_not_ready", err);
        for (const char* f : {"journal.wal", "journal.wal.term", "reports.store"})
            std::filesystem::copy_file(node(0).file(f), node(1).file(f));
        if (!spawn(1)) return false;
        poll();
        for (const double end = monoSec() + 60; monoSec() < end; sleepSec(0.1))
            if (const View v = view(1); v.up && v.connected) return true;
        return fail("standby_not_attached", node(1).engine.logTail(12));
    }

    // One thread a node, because a stopped process leaves its caller waiting.
    void poll() {
        polling_ = true;
        for (int i = 0; i < size_; ++i)
            pollers_.emplace_back([this, i] {
                const uint16_t port = node(i).engine.adminPort;
                const std::string token = node(i).engine.token;
                const uint16_t orders = node(i).hasBook ? 0 : node(i).engine.gatewayPort;
                while (polling_) {
                    const std::string body = soak::httpGet(port, "/replication", token);
                    const long long term = soak::jsonNum(body, "term");
                    const bool leads = body.find("\"role\":\"leading-witness\"") != std::string::npos;
                    if ((leads || body.find("\"role\":\"primary\"") != std::string::npos) && term >= 0)
                        rec_.elected(i, uint64_t(term), monoSec());
                    if (orders) {   // a client would find nobody there, leading or not
                        if (const int fd = soak::dialLoopback(orders, 1); fd >= 0) {
                            ::close(fd);
                            rec_.witnessTook(node(i).name + " took a connection on its order port");
                        }
                    }
                    sleepSec(0.05);
                }
            });
    }

    std::vector<LogRecord> log(int i) {
        std::vector<LogRecord> out;
        for (JournalEntry e : soak::logRecords(node(i).file("journal.wal"), cfg_.out + "/scratch")) {
            e.sequenceNumber = 0;   // its place in this file, not in the log
            e.checksum = 0;
            LogRecord r{};
            r.index = e.logIndex;
            r.term = e.term;
            r.digest = soak::fnv(1469598103934665603ull, &e, sizeof e);
            r.order = {gatewayOrderOwner(e.orderId), clientOrderId(e.orderId)};
            r.addsOrder = e.entryType == JournalEntry::Type::AddOrder;
            r.namesOrder = !r.addsOrder && e.orderId != 0 && e.entryType != JournalEntry::Type::Counters;
            out.push_back(r);
        }
        return out;
    }

    using Side10 = std::map<Price, std::pair<Quantity, uint32_t>>;
    static std::string levels(const char* side, const soak::Levels& ls) {
        std::string s = side;
        for (const auto& [price, qty, count] : ls)
            s += " " + std::to_string(price) + "x" + std::to_string(qty) + "/" + std::to_string(count);
        return s + "\n";
    }

public:
    // The levels /book shows, without their order counts.
    std::string levelsOf(int i) {
        std::string all;
        for (size_t s = 0; s < cfg_.symbols; ++s) {
            const std::string body = soak::httpGet(node(i).engine.adminPort,
                                                   "/book?symbolId=" + std::to_string(s), node(i).engine.token);
            for (const char* side : {"bids", "asks"}) {
                all += side;
                for (const auto& [price, qty, count] : soak::parseSide(body, side))
                    all += " " + std::to_string(price) + "x" + std::to_string(qty);
                all += "\n";
            }
        }
        return all;
    }
    // The same of a subscriber's.
    std::string levelsOf(const OrderMatcher::testing::ItchFeedClient& c) const {
        std::string all;
        const auto top = [&](const char* side, auto from, auto to) {
            all += side;
            for (int n = 0; from != to && n < 10; ++from, ++n)
                all += " " + std::to_string(from->first) + "x" + std::to_string(from->second);
            all += "\n";
        };
        for (size_t s = 0; s < cfg_.symbols; ++s) {
            const auto bids = c.depth(SymbolId(s), Side::Buy), asks = c.depth(SymbolId(s), Side::Sell);
            top("bids", bids.rbegin(), bids.rend());
            top("asks", asks.begin(), asks.end());
        }
        return all;
    }

private:
    std::string liveBook(int i) {
        std::string all;
        for (size_t s = 0; s < cfg_.symbols; ++s) {
            const std::string body = soak::httpGet(node(i).engine.adminPort,
                                                   "/book?symbolId=" + std::to_string(s), node(i).engine.token);
            all += levels("bids", soak::parseSide(body, "bids")) + levels("asks", soak::parseSide(body, "asks"));
        }
        return all;
    }

    void replay(int i, NodeEnd& e) {
        const soak::Durable d = soak::readDurable(node(i).file("journal.wal"), node(i).file("reports.store"),
                                                  cfg_.out + "/scratch", cfg_.symbols, 50000, 150000, ids_);
        if (!d.error.empty()) fail("journal_unreadable", node(i).name + ": " + d.error);
        std::vector<Side10> bids(cfg_.symbols), asks(cfg_.symbols);
        for (const auto& [id, o] : d.orders) {
            auto& level = (o.side == Side::Buy ? bids : asks)[o.symbol][o.price];
            level.first += o.leaves;
            ++level.second;
            e.orders += std::to_string(id) + ":" + std::to_string(o.symbol) + ":" + std::to_string(o.price) +
                        ":" + std::to_string(o.leaves) + ":" + std::to_string(o.cum) + "\n";
        }
        const auto top = [](auto from, auto to) {
            soak::Levels ls;
            for (; from != to && ls.size() < 10; ++from)
                ls.emplace_back(from->first, from->second.first, from->second.second);
            return ls;
        };
        for (size_t s = 0; s < cfg_.symbols; ++s)
            e.replayedBook += levels("bids", top(bids[s].rbegin(), bids[s].rend())) +
                              levels("asks", top(asks[s].begin(), asks[s].end()));
        // The store as the node left it, after what a restart would make again.
        ReportStore store;
        std::string err;
        if (!store.open(node(i).file("reports.store"), err)) {
            fail("store_unreadable", err);
            return;
        }
        for (const ParticipantId p : ids_) {
            auto& stream = e.streams[p];
            store.read(p, 1, store.last(p), [&](const GatewayResponse& r, const GatewayReportStream& at) {
                stream.push_back(reportDigest(at.streamSeq, r));
                e.reported.insert({p, r.orderId});
            });
        }
    }

    ClusterConfig cfg_;
    Recorder& rec_;
    soak::Failures& fail_;
    const int size_;
    std::array<Node, 3> nodes_;
    std::array<FaultProxy, 9> links_;
    std::vector<ParticipantId> ids_;
    std::vector<std::thread> pollers_;
    std::atomic<bool> polling_{false};
    std::mutex logM_;
};

}  // namespace chaos
