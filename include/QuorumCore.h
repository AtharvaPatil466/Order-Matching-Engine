#pragma once
// QuorumCore — the quorum protocol of docs/HighAvailability.md §5 without its
// sockets and threads: what a node does with each message, one at a time. The
// steps are those of spec/ReplicatedJournalVote.tla (which extends
// ReplicatedJournal.tla) and carry their names in the trace. QuorumNode
// (ReplicationQuorum.h) runs one behind a lock; tests/QuorumModelTest.cpp runs
// three against each other over a network that loses, delays and reorders.
//
// Not thread-safe, but for the atomics said to be.
//
//   Follower   takes the records of the primary of its term, or waits for one
//   Candidate  has asked for votes in its term
//   Primary    its journal is the log: the engine writes it, Feeds send it
//              a witness here passes its journal on, and has nothing to add
//   Deposed    was Primary and heard a higher term. It takes nothing, commits
//              nothing and never leaves this state: its book may hold records
//              that will be cut, so the process restarts. It still votes. A
//              witness has no book, and is a Follower again at once.

#include "Journal.h"
#include "JournalTail.h"
#include "ReplicationLink.h"
#include "ReplicationWire.h"
#include "TermStore.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace OrderMatcher {

// Reads a journal's terms by index. On one thread at a time, not the writer's.
class LogTerms {
public:
    explicit LogTerms(const std::string& path) : tail_(path) {}
    // The term, and the digest (0: not known), of the record at `index`.
    JournalTail::Got at(uint64_t index, uint64_t& term, uint32_t& digest, std::string& err) {
        tail_.dropIfReplaced();   // what a checkpoint replaced may hold records cut since
        return tail_.at(index, term, digest, err);
    }
    // The last position with an index and a term not above these; the one the
    // checkpoint covers when there is none. Terms never fall along a log.
    bool lastWithin(LogPosition limit, LogPosition& out, std::string& err);
    JournalTail& tail() { return tail_; }

private:
    JournalTail tail_;
};

// A node whose disk is empty: a new cluster's, or one that lost its disk and has
// forgotten what it acknowledged and whom it voted for. It cannot tell by
// itself, so the mark <journal>.blank is made before its first term file, and
// while it is there the node votes for nobody and does not stand. It asks EVERY
// other node (heardAll()) before it takes a record. If they are all as empty as
// it is, the cluster is new and the mark goes. Otherwise it goes once this disk
// has everything the primary had when that was asked: spec/
// ReplicatedJournalReplace.tla. Call it before the journal is opened. False,
// `err` saying why, when the mark cannot be written.
bool markIfBlank(const std::string& journalPath, std::string& err);

class QuorumCore {
public:
    enum class Role : uint8_t { Follower, Candidate, Primary, Deposed };
    using Trace = std::function<void(const std::string& line)>;

    // `others`: the ids of the other voting nodes. `journalOnly`: a witness. It
    // is elected by the same rule, to hand its records to an engine that lacks
    // them. All of them must outlive this.
    QuorumCore(Journal& journal, ReplicationSink& sink, std::string self,
               std::vector<std::string> others, bool journalOnly, Trace trace = {});

    // Reads the term file. A node starts as a Follower whatever it was before.
    bool start(std::string& err);

    // Any thread:
    Role     role() const { return role_.load(std::memory_order_acquire); }
    uint64_t term() const { return term_.load(std::memory_order_acquire); }
    // Highest index known to be committed. It falls only when a witness gives
    // way, which then knows what a restarted node does.
    uint64_t commitIndex() const { return commit_.load(std::memory_order_acquire); }

    // A term someone named. A higher one is made durable and taken, and deposes
    // a primary. False when it could not be made durable (a primary is deposed
    // all the same).
    bool hear(uint64_t term, std::string& err);

    // ── A replica ──
    enum class Took : uint8_t {
        Answered,   // `reply` is for the primary: matched, or where to go on from
        Refused     // `err` says why; tell the sender with this node's term
    };
    Took take(const std::string& from, const repl::Append& m, repl::AppendReply& reply,
              std::string& err);
    // ── A node with an empty disk (markIfBlank) ──
    bool blank() const { return blank_.load(std::memory_order_acquire); }
    bool heardAll() const { return !blank() || heard_.size() == others_.size(); }
    // What another node answered: its term, its last durable record, and whether
    // its disk is empty too. False when this node's own disk fails.
    bool told(const std::string& from, uint64_t term, LogPosition last, bool blankToo, std::string& err);

    // ── The primary's files in place of records it has no more (QuorumCopy.h) ──
    // May they replace this node's? Asked before the first byte is taken, and
    // again when all are there.
    bool mayCopy(const std::string& from, const repl::CopyBegin& c, std::string& err);
    // They are about to: nothing more is taken from anyone, and nothing written.
    void leaveForCopy(const std::string& from, const repl::CopyBegin& c);
    bool lastDurable(LogPosition& out, std::string& err);

    // Is its journal still the file a restart would find? Not asked of an engine
    // that leads, which writes the journal itself, nor of a node that has
    // stopped: a copy of the primary's files takes the journal's place then.
    bool journalIsThere(std::string& err);
    // Hand the sink what is committed and it has not had. After the reply.
    bool applyCommitted(std::string& err);

    // ── A voter ── True once the vote is durable: only then answer it.
    bool vote(const std::string& candidate, uint64_t term, LogPosition last, std::string& why);

    // ── A candidate ──
    // Moves to the next term, durably, and votes for itself in it.
    bool campaign(uint64_t& term, LogPosition& last, std::string& err);
    // A vote arrived. True while this node has a quorum of them.
    bool granted(const std::string& voter, uint64_t term);
    // With a quorum: begins the term and becomes Primary.
    bool win(std::string& err);
    void giveUp();   // a Candidate that did not win is a Follower of its term

    // ── A primary ──
    void acked(const std::string& replica, const repl::AppendReply& reply);
    // Recomputes the commit index; acked() does it too.
    void advance();
    uint64_t ackedBy(const std::string& replica) const;
    // How far its journal may be sent and counted: what is durable. Of a
    // witness's own records only the one that starts its term: it takes no
    // orders, so another could only be a mistake, and stays here.
    uint64_t shippable() const;

    // Why this node takes nothing more from anyone; "" while it is well.
    const std::string& fault() const { return fault_; }
    size_t quorum() const { return (others_.size() + 1) / 2 + 1; }
    bool   knows(const std::string& node) const { return others_.count(node) != 0; }
    void   trace(const char* action, const std::string& fields = {});

private:
    bool cure(const char* why, std::string& err);
    bool moveTo(uint64_t term, const std::string& vote, std::string& err);
    bool fail(std::string why, std::string& err);

    Journal&              journal_;
    ReplicationSink&      sink_;
    const std::string     self_;
    const std::set<std::string> others_;
    const bool            journalOnly_;
    Trace                 trace_;
    TermStore             terms_;
    LogTerms              log_;
    std::atomic<Role>     role_{Role::Follower};
    std::atomic<uint64_t> term_{0};
    std::atomic<uint64_t> commit_{0};
    uint64_t              matched_{0};     // a replica's: the primary of term_ has it through here
    uint64_t              applied_{0};     // what the sink has had of commit_
    uint64_t              termStart_{0};   // a primary's first record of term_
    uint64_t              traced_{0};      // its journal, through here
    bool                  unvoted_{false}; // it learned of term_ in this process and voted for nobody in it
    std::atomic<bool>     blank_{false};
    std::set<std::string> heard_, empty_;  // while blank: who told its term; who has nothing
    uint64_t              goal_{0};        // while blank: 1 + the primary's last record when it was met
    std::set<std::string> votes_;
    std::map<std::string, uint64_t> acked_;   // in term_
    std::string           fault_;
};

// What a primary sends one replica over one connection, on that connection's
// thread. It finds where the two journals agree, one question at a time, and
// then sends every durable record after it without waiting for answers.
class QuorumFeed {
public:
    // `theirs`: the replica's last record.
    QuorumFeed(const std::string& journalPath, LogPosition theirs) : log_(journalPath), at_(theirs) {}

    // Copy: what it lacks is here no more; send it the files (`err` says what).
    enum class Next : uint8_t { Message, Nothing, Failed, Copy };
    // `durable` is read before `commit`: a commit index past it is of records
    // this message does not vouch for.
    Next next(uint64_t term, uint64_t commit, uint64_t durable, size_t max, repl::Append& out,
              std::string& err);
    // An empty message: what is committed, and that this end lives.
    bool heartbeat(uint64_t term, uint64_t commit, uint64_t durable, repl::Append& out) const;
    void answer(const repl::AppendReply& reply);
    // Held open, a file that a checkpoint replaced keeps its disk space.
    void dropIfReplaced() { log_.tail().dropIfReplaced(); }
    // Of what was sent, the end.
    LogPosition sent() const { return at_; }

private:
    LogTerms    log_;
    LogPosition at_;
    bool        settled_{false};   // at_ is a record of this journal
    bool        asked_{false};
    bool        matched_{false};   // the replica has at_
};

}  // namespace OrderMatcher
