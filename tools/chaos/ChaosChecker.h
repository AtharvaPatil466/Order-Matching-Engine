#pragma once

// The checker of the chaos suite (docs/HighAvailability.md §11 "Phase 2"): what
// clients and feed listeners were told during a run, held against what every
// node holds after it. Pure: ChaosHarness --self-test plants each violation in a
// clean history and requires the rule that is meant to catch it.
//
//   acked_order_lost        an acknowledged request is not in some node's journal
//   journals_differ         two nodes hold different records at one index
//   node_behind             after the quiescent period a node's journal ends earlier
//   books_differ            two journals replay to different books, or a live book
//                           is not the one its journal replays to
//   streams_differ          a participant's report stream is not the same everywhere
//   report_not_in_stream    a client received a report the final stream does not hold
//   ack_from_deposed, report_from_deposed, md_from_deposed
//                           a node answered or told of a request sent after another
//                           node had been elected over it
//   ack_without_quorum, report_without_quorum, md_without_quorum
//                           the same for a request sent while the node was cut off
//                           from every other one, before it was let back
//   md_uncommitted          a feed message names an order no final journal holds
//   witness_spoke           a witness answered, reported, published or took a client's
//                           connection, leading or not
//   two_primaries_in_term   two nodes called themselves primary of one term
//   kill_incomplete         an order that rested when its client's kill switch was
//                           sent was still open, by its report stream, when the
//                           client's next order began: a book was not swept. (An
//                           Ack a moment early passes: GatewayPipelineTest `kill`)
//   order_twice             one new order is in a journal twice: a client sent it
//                           again when it was committed after all
//   md_session_broken       a feed used a number twice in one session, or a session
//                           of a term its node did not lead
//   subscriber_differs      a subscriber that followed the feed from primary to
//                           primary ends with another book than the last one's
//   stream_broken           a node could not resume a client after its last report,
//                           or skipped one
//
// The two groups in the middle need no luck: a record committed later, or not
// lost in the end, is still one that was told too early.

#include <algorithm>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace chaos {

using Participant = uint64_t;
using ClientOrder = std::pair<Participant, uint64_t>;   // the client's own order id

struct AckSeen    { ClientOrder order; bool isNew; int node; double sentAt, gotAt; };
struct KillSeen   { Participant who; int node; double sentAt, gotAt; };   // an Ack
struct ReportSeen { ClientOrder order; uint64_t seq, digest; int node; double gotAt; };
struct MdSeen     { ClientOrder order; int node; double gotAt; };
struct CutOff     { int node; double from, to; };             // no other node reachable
struct Elected    { int node; uint64_t term; double seenAt; };// primary of `term` by then

struct History {
    std::map<ClientOrder, double> sentAt;   // new orders
    std::vector<AckSeen> acks;
    std::vector<KillSeen> kills;
    std::vector<std::string> killsBroken;
    std::vector<ReportSeen> reports;
    std::vector<MdSeen> md;
    std::vector<CutOff> cutOffs;
    std::vector<Elected> elections;         // in the order seen
    std::vector<std::string> streamsBroken;
    std::vector<std::string> witnessTook;   // a client's connection
    std::vector<std::string> duplicates;    // a node said an order id is taken
    std::map<uint64_t, int> feedSessions;   // term in the session's name -> the node that sent it
    std::vector<std::string> feedBroken;
    std::string subscriberBook, primaryBook, subscriberError;   // at the end
};

struct LogRecord { uint64_t index, term, digest; ClientOrder order; bool addsOrder, namesOrder; };

struct NodeEnd {   // what one node holds once the run is over
    std::string name;
    bool hasBook{true};                     // false: a witness
    std::vector<LogRecord> log;             // from log.front().index on
    std::string orders;                     // every resting order its journal replays to
    std::string replayedBook, liveBook;     // the levels /book shows, from each
    std::map<Participant, std::vector<uint64_t>> streams;   // digest of report 1, 2, ...
    std::set<ClientOrder> reported;         // orders the streams name
};

using Violations = std::map<std::string, std::vector<std::string>>;

inline std::string text(const ClientOrder& o) {
    return "participant " + std::to_string(o.first) + " order " + std::to_string(o.second);
}

class Checker {
public:
    Checker(const History& h, const std::vector<NodeEnd>& nodes) : h_(h), nodes_(nodes) {}

    Violations run() {
        journals();
        books();
        streams();
        ackedOrders();
        toldTooEarly();
        marketData();
        terms();
        for (const std::string& r : h_.streamsBroken) add("stream_broken", r);
        for (const std::string& r : h_.witnessTook) add("witness_spoke", r);
        for (const std::string& r : h_.duplicates) add("order_twice", r);
        for (const std::string& r : h_.killsBroken) add("kill_incomplete", r);
        for (const std::string& r : h_.feedBroken) add("md_session_broken", r);
        subscriber();
        silent(h_.acks, "answered");
        silent(h_.reports, "reported");
        silent(h_.md, "published");
        return std::move(found_);
    }

private:
    void add(const std::string& kind, const std::string& what) { found_[kind].push_back(what); }
    // A witness keeps no books, so whatever it tells anyone is made up.
    template <typename Told>
    void silent(const std::vector<Told>& told, const char* what) {
        for (const Told& t : told)
            if (!nodes_[size_t(t.node)].hasBook)
                add("witness_spoke", at(t.node) + " " + what + " " + text(t.order));
    }
    std::string at(int node) const { return nodes_[size_t(node)].name; }

    void journals() {
        for (const NodeEnd& n : nodes_) {
            if (n.log.empty()) {
                add("node_behind", n.name + " holds no record");
                continue;
            }
            for (size_t i = 1; i < n.log.size(); ++i)
                if (n.log[i].index != n.log[i - 1].index + 1)
                    add("journals_differ", n.name + " has a gap after index " +
                                               std::to_string(n.log[i - 1].index));
        }
        for (size_t a = 0; a < nodes_.size(); ++a)
            for (size_t b = a + 1; b < nodes_.size(); ++b) compare(nodes_[a], nodes_[b]);
    }

    void compare(const NodeEnd& a, const NodeEnd& b) {
        if (a.log.empty() || b.log.empty()) return;
        const uint64_t from = std::max(a.log.front().index, b.log.front().index);
        const uint64_t to = std::min(a.log.back().index, b.log.back().index);
        for (uint64_t i = from; i <= to; ++i) {
            const LogRecord& x = a.log[size_t(i - a.log.front().index)];
            const LogRecord& y = b.log[size_t(i - b.log.front().index)];
            if (x.digest == y.digest && x.term == y.term) continue;
            add("journals_differ", "index " + std::to_string(i) + ": " + a.name + " term " +
                                       std::to_string(x.term) + ", " + b.name + " term " +
                                       std::to_string(y.term) + ", or another record");
            break;
        }
        if (a.log.back().index != b.log.back().index)
            add("node_behind", a.name + " ends at " + std::to_string(a.log.back().index) + ", " +
                                   b.name + " at " + std::to_string(b.log.back().index));
    }

    void books() {
        const NodeEnd* first = nullptr;
        for (const NodeEnd& n : nodes_) {
            if (!n.hasBook) continue;
            if (n.liveBook != n.replayedBook)
                add("books_differ", n.name + ": its live book is not its journal's:\n  live     " +
                                        n.liveBook.substr(0, 200) + "\n  replayed " +
                                        n.replayedBook.substr(0, 200));
            if (first && n.orders != first->orders)
                add("books_differ", first->name + " and " + n.name);
            if (!first) first = &n;
        }
    }

    void streams() {
        for (const NodeEnd& n : nodes_) {
            if (!n.hasBook) continue;
            for (const NodeEnd& m : nodes_) {
                if (&m == &n || !m.hasBook) continue;
                for (const auto& [p, stream] : n.streams) {
                    const auto other = m.streams.find(p);
                    if (&n < &m && (other == m.streams.end() || other->second != stream))
                        add("streams_differ", "participant " + std::to_string(p) + ": " + n.name +
                                                  " holds " + std::to_string(stream.size()) + ", " +
                                                  m.name + " " +
                                                  std::to_string(other == m.streams.end()
                                                                     ? 0 : other->second.size()) +
                                                  " reports, or others");
                }
            }
            for (const ReportSeen& r : h_.reports) {
                const auto s = n.streams.find(r.order.first);
                if (s == n.streams.end() || r.seq == 0 || r.seq > s->second.size() ||
                    s->second[size_t(r.seq - 1)] != r.digest)
                    add("report_not_in_stream", text(r.order) + ", report " + std::to_string(r.seq) +
                                                    " received from " + at(r.node) +
                                                    ", is not on " + n.name);
            }
        }
    }

    // Every feed session is of a term its node led, and following them ends at the book.
    void subscriber() {
        for (const auto& [term, node] : h_.feedSessions)
            if (std::none_of(h_.elections.begin(), h_.elections.end(), [&, t = term, n = node](const Elected& e) {
                    return e.term == t && e.node == n;
                }))
                add("md_session_broken", at(node) + " published a session of term " + std::to_string(term) +
                                             ", which it did not lead");
        if (h_.subscriberBook != h_.primaryBook)
            add("subscriber_differs", "\n  subscriber " + h_.subscriberBook.substr(0, 300) +
                                          "\n  primary    " + h_.primaryBook.substr(0, 300));
        if (!h_.subscriberError.empty()) add("subscriber_differs", h_.subscriberError);
    }

    void ackedOrders() {
        for (const NodeEnd& n : nodes_) {
            std::set<ClientOrder> added, named;
            for (const LogRecord& r : n.log) {
                if (r.addsOrder && !added.insert(r.order).second)
                    add("order_twice", text(r.order) + " is in the journal of " + n.name + " twice");
                if (r.namesOrder) named.insert(r.order);
            }
            // A checkpoint drops records; the streams never do. A witness whose
            // journal was cut that way is held to the others by its indexes.
            const bool whole = !n.log.empty() && n.log.front().index == 1;
            if (!whole && !n.hasBook) continue;
            for (const AckSeen& a : h_.acks) {
                const bool kept = whole ? (a.isNew ? added : named).count(a.order) != 0
                                        : n.reported.count(a.order) != 0;
                if (!kept)
                    add("acked_order_lost", text(a.order) + (a.isNew ? "" : " (its cancel)") +
                                                ", acknowledged by " + at(a.node) +
                                                ", is not on " + n.name);
            }
        }
    }

    bool deposedBy(int node, double sent) const {   // the last election before `sent` was another's
        const Elected* last = nullptr;
        for (const Elected& e : h_.elections)
            if (e.seenAt < sent && (!last || e.term > last->term)) last = &e;
        return last && last->node != node;
    }

    void judge(const char* what, const ClientOrder& order, int node, double sent, double got) {
        // A node elected after the request was sent may well tell of it.
        const bool since = std::any_of(h_.elections.begin(), h_.elections.end(), [&](const Elected& e) {
            return e.node == node && e.seenAt >= sent;
        });
        if (deposedBy(node, sent) && !since)
            add(std::string(what) + "_from_deposed", text(order) + " by " + at(node) + ", sent at " +
                                                         std::to_string(sent));
        for (const CutOff& c : h_.cutOffs)
            if (c.node == node && sent > c.from && got < c.to)
                add(std::string(what) + "_without_quorum", text(order) + " by " + at(node) + ", sent at " +
                                                               std::to_string(sent) + ", told at " +
                                                               std::to_string(got));
    }

    void toldTooEarly() {
        for (const AckSeen& a : h_.acks) judge("ack", a.order, a.node, a.sentAt, a.gotAt);
        // Sent only with orders resting, so each has cancels a quorum must take.
        for (const KillSeen& k : h_.kills) judge("ack", {k.who, 0}, k.node, k.sentAt, k.gotAt);
        const auto each = [&](const char* what, const auto& seen) {
            for (const auto& s : seen)
                if (const auto sent = h_.sentAt.find(s.order); sent != h_.sentAt.end())
                    judge(what, s.order, s.node, sent->second, s.gotAt);
        };
        each("report", h_.reports);
        each("md", h_.md);
    }

    void marketData() {
        std::set<ClientOrder> added;
        for (const NodeEnd& n : nodes_) {
            if (n.log.empty() || n.log.front().index != 1) continue;
            for (const LogRecord& r : n.log)
                if (r.addsOrder) added.insert(r.order);
        }
        if (added.empty())   // every journal was checkpointed: what the streams name
            for (const NodeEnd& n : nodes_) added.insert(n.reported.begin(), n.reported.end());
        for (const MdSeen& m : h_.md)
            if (!added.count(m.order))
                add("md_uncommitted", text(m.order) + " on the feed of " + at(m.node));
    }

    void terms() {
        std::map<uint64_t, int> primary;
        for (const Elected& e : h_.elections)
            if (const auto [it, isNew] = primary.emplace(e.term, e.node); !isNew && it->second != e.node)
                add("two_primaries_in_term", "term " + std::to_string(e.term) + ": " +
                                                 at(it->second) + " and " + at(e.node));
    }

    const History& h_;
    const std::vector<NodeEnd>& nodes_;
    Violations found_;
};

inline Violations check(const History& h, const std::vector<NodeEnd>& nodes) {
    return Checker(h, nodes).run();
}

// ── Self-test ───────────────────────────────────────────────────────────────

struct Case {
    History h;
    std::vector<NodeEnd> nodes;
};

// Three nodes, orders 1..4 of participant 7; node-a is primary of term 1,
// node-b of term 2 from t=10; node-a is cut off from t=5 to t=20.
inline Case cleanCase() {
    Case c;
    const auto order = [](uint64_t id) { return ClientOrder{7, id}; };
    std::vector<LogRecord> log;
    for (uint64_t i = 1; i <= 4; ++i)
        log.push_back({i, i <= 2 ? 1u : 2u, 100 + i, order(i), true, true});
    for (const char* name : {"node-a", "node-b", "node-c"}) {
        NodeEnd n;
        n.name = name;
        n.hasBook = std::string(name) != "node-c";
        n.log = log;
        if (n.hasBook) {
            n.replayedBook = n.liveBook = "book";
            n.streams[7] = {201, 202, 203, 204};
            for (uint64_t i = 1; i <= 4; ++i) n.reported.insert(order(i));
        }
        c.nodes.push_back(n);
    }
    c.h.elections = {{0, 1, 0.5}, {1, 2, 10}};
    c.h.cutOffs = {{0, 5, 20}};
    c.h.feedSessions = {{1, 0}, {2, 1}};
    c.h.subscriberBook = c.h.primaryBook = "book";
    for (uint64_t i = 1; i <= 4; ++i) {
        const int node = i <= 2 ? 0 : 1;
        const double sent = i <= 2 ? double(i) : 10.0 + double(i);
        c.h.sentAt[order(i)] = sent;
        c.h.acks.push_back({order(i), true, node, sent, sent + 0.1});
        c.h.reports.push_back({order(i), i, 200 + i, node, sent + 0.1});
        c.h.md.push_back({order(i), node, sent + 0.1});
    }
    return c;
}

// Empty when every rule catches what it is for and nothing else in it.
// A deposed node refuses all it is asked, a resume with the rest, and says to go
// elsewhere: that is its duty, and says nothing of the reports it holds.
inline bool refusedAsDeposed(const std::string& error) {
    return error.find("no longer the primary") != std::string::npos;
}

inline std::string selfTest() {
    std::string bad;
    if (const Case c = cleanCase(); !check(c.h, c.nodes).empty())
        bad += "a clean run is refused: " + check(c.h, c.nodes).begin()->first + "\n";
    const auto must = [&](const char* kind, auto plant) {
        Case c = cleanCase();
        plant(c);
        const Violations v = check(c.h, c.nodes);
        if (!v.count(kind)) bad += std::string("missed ") + kind + "\n";
    };
    const ClientOrder late{7, 5};
    must("acked_order_lost", [&](Case& c) { c.h.acks.push_back({late, true, 0, 1, 2}); });
    must("acked_order_lost", [&](Case& c) { c.nodes[2].log.pop_back(); });   // the witness alone
    must("acked_order_lost", [&](Case& c) {   // checkpointed journals: the streams say
        for (NodeEnd& n : c.nodes) n.log.erase(n.log.begin());
        c.nodes[1].reported.erase({7, 1});
    });
    must("journals_differ", [](Case& c) { c.nodes[2].log[1].digest = 9; });
    must("journals_differ", [](Case& c) { c.nodes[2].log[1].term = 9; });
    must("journals_differ", [](Case& c) { c.nodes[2].log.erase(c.nodes[2].log.begin() + 1); });
    must("node_behind", [](Case& c) { c.nodes[2].log.pop_back(); });
    must("node_behind", [](Case& c) { c.nodes[2].log.clear(); });
    must("books_differ", [](Case& c) { c.nodes[1].orders = "x"; });
    must("books_differ", [](Case& c) { c.nodes[1].liveBook = "x"; });
    must("streams_differ", [](Case& c) { c.nodes[1].streams[7][3] = 9; });
    must("streams_differ", [](Case& c) { c.nodes[1].streams.clear(); });
    must("report_not_in_stream", [&](Case& c) { c.h.reports.push_back({late, 5, 205, 0, 2}); });
    must("report_not_in_stream", [](Case& c) { c.h.reports[0].digest = 9; });
    // Sent to node-a after node-b's election, and in the final journal all the same.
    must("ack_from_deposed", [](Case& c) { c.h.acks[2].node = 0; });
    must("report_from_deposed", [](Case& c) { c.h.reports[2].node = 0; });
    must("md_from_deposed", [](Case& c) { c.h.md[2].node = 0; });
    // Sent to node-a at t=6, inside its cut-off and before any election, and kept.
    const auto cutOff = [](Case& c) { c.h.sentAt[{7, 2}] = c.h.acks[1].sentAt = 6; };
    must("ack_without_quorum", [&](Case& c) { cutOff(c); c.h.acks[1].gotAt = 7; });
    must("report_without_quorum", [&](Case& c) { cutOff(c); c.h.reports[1].gotAt = 7; });
    must("md_without_quorum", [&](Case& c) { cutOff(c); c.h.md[1].gotAt = 7; });
    must("md_uncommitted", [&](Case& c) { c.h.md.push_back({late, 0, 2}); });
    must("witness_spoke", [](Case& c) { c.h.acks[3].node = 2; });
    must("witness_spoke", [](Case& c) { c.h.reports[3].node = 2; });
    must("witness_spoke", [](Case& c) { c.h.md[3].node = 2; });
    must("witness_spoke", [](Case& c) { c.h.witnessTook.push_back("node-c took a connection"); });
    must("two_primaries_in_term", [](Case& c) { c.h.elections.push_back({0, 2, 11}); });
    must("stream_broken", [](Case& c) { c.h.streamsBroken.push_back("x"); });
    must("order_twice", [](Case& c) {
        for (NodeEnd& n : c.nodes) n.log.push_back({5, 2, 101, {7, 1}, true, true});
    });
    must("order_twice", [](Case& c) { c.h.duplicates.push_back("x"); });
    must("kill_incomplete", [](Case& c) { c.h.killsBroken.push_back("x"); });
    must("ack_from_deposed", [](Case& c) { c.h.kills.push_back({7, 0, 13, 21}); });
    must("ack_without_quorum", [](Case& c) { c.h.kills.push_back({7, 0, 6, 7}); });
    must("md_session_broken", [](Case& c) { c.h.feedSessions[2] = 0; });
    must("md_session_broken", [](Case& c) { c.h.feedBroken.push_back("x"); });
    must("subscriber_differs", [](Case& c) { c.h.subscriberBook = "x"; });
    must("subscriber_differs", [](Case& c) { c.h.subscriberError = "x"; });
    if (!refusedAsDeposed("this node is no longer the primary; reconnect") ||
        refusedAsDeposed("resume point 9 is beyond the end of participant 7's stream (5)"))
        bad += "a deposed node's refusal is not told from a lost stream\n";
    return bad;
}

}  // namespace chaos
