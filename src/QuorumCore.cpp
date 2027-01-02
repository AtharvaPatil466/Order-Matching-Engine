// The quorum protocol, one message at a time (include/QuorumCore.h).

#include "QuorumCore.h"

#include "StructuredLog.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>

#include <sys/stat.h>
#include <unistd.h>

namespace OrderMatcher {

namespace {

std::string num(uint64_t v) { return std::to_string(v); }
std::string text(LogPosition p) { return num(p.index) + " of term " + num(p.term); }

}  // namespace

// ── Terms by index ──────────────────────────────────────────────────────────

bool LogTerms::lastWithin(LogPosition limit, LogPosition& out, std::string& err) {
    uint64_t term = 0;
    uint32_t digest = 0;
    // Reads the file's header, or finds it empty: covered() is right after it.
    if (at(limit.index, term, digest, err) == JournalTail::Got::Unreadable) return false;
    const LogPosition floor = tail_.covered();
    out = floor;
    if (limit.index <= floor.index) return true;
    uint64_t lo = floor.index, hi = limit.index;   // lo is within, or the floor
    while (lo < hi) {
        const uint64_t mid = lo + (hi - lo + 1) / 2;
        if (at(mid, term, digest, err) != JournalTail::Got::Ok) return false;
        if (term <= limit.term) {
            lo = mid;
            out = {mid, term};
        } else {
            hi = mid - 1;
        }
    }
    return true;
}

// ── An empty disk ───────────────────────────────────────────────────────────

namespace {
std::string blankMark(const std::string& journalPath) { return journalPath + ".blank"; }
}  // namespace

bool markIfBlank(const std::string& journalPath, std::string& err) {
    struct stat st{};
    if ((::stat(journalPath.c_str(), &st) == 0 && st.st_size > 0) ||
        ::access((journalPath + ".term").c_str(), F_OK) == 0)
        return true;
    if (const char* what = replaceFileDurably(blankMark(journalPath), "ob-blank v1\n")) {
        err = blankMark(journalPath) + ": " + what + ": " + std::strerror(errno);
        return false;
    }
    return true;
}

bool QuorumCore::cure(const char* why, std::string& err) {
    const std::string mark = blankMark(journal_.path());
    if ((::unlink(mark.c_str()) != 0 && errno != ENOENT) || !Journal::syncDirOf(mark)) {
        err = "cannot remove " + mark + ": " + std::strerror(errno);
        return false;
    }
    blank_.store(false, std::memory_order_release);
    std::fprintf(stderr, "[Quorum] %s votes from here on: %s.\n", self_.c_str(), why);
    obSink().log(obEvent("quorum.votes_again").kv("node", self_).kv("why", why));
    return true;
}

bool QuorumCore::told(const std::string& from, uint64_t term, LogPosition last, bool blankToo,
                      std::string& err) {
    if (!blank() || !knows(from)) return true;
    if (!hear(term, err)) return false;
    if (last.index == 0) empty_.insert(from);
    else empty_.erase(from);
    // All that the lost disk helped to acknowledge is on another node's too, so
    // there was nothing. One of them may have stood already: what this node voted
    // in a term above the first stays unknown.
    if (empty_.size() == others_.size()) {
        unvoted_ = this->term() == 1;
        return cure("no other node has a record either, so none is lost", err);
    }
    if (!blankToo) heard_.insert(from);
    if (heardAll())
        std::fprintf(stderr, "[Quorum] %s has an empty disk in a cluster that is not new. It votes once it "
                             "has what the primary has.\n", self_.c_str());
    return true;
}

// ── Any node ────────────────────────────────────────────────────────────────

QuorumCore::QuorumCore(Journal& journal, ReplicationSink& sink, std::string self,
                       std::vector<std::string> others, bool journalOnly, Trace trace)
    : journal_(journal), sink_(sink), self_(std::move(self)), others_(others.begin(), others.end()),
      journalOnly_(journalOnly), trace_(std::move(trace)), terms_(journal.path() + ".term"),
      log_(journal.path()) {}

bool QuorumCore::start(std::string& err) {
    if (journal_.formatVersion() != JOURNAL_FORMAT_CURRENT) {
        err = "the journal is in format v" + num(journal_.formatVersion()) + ", which has no terms";
        return false;
    }
    if (!terms_.load(err)) return false;
    const LogPosition last = journal_.lastPosition();
    if (terms_.term() == 0 && !(last.term <= 1 && terms_.advanceTo(1, err))) {
        if (err.empty()) err = "the journal's last record is " + text(last) + " and there is no term file";
        return false;
    }
    if (!journal_.setTerm(terms_.term())) {
        err = "the journal's last record is " + text(last) + ", above this node's term " +
              num(terms_.term());
        return false;
    }
    term_.store(terms_.term(), std::memory_order_release);
    blank_.store(::access(blankMark(journal_.path()).c_str(), F_OK) == 0, std::memory_order_release);
    trace("Restart", ",\"len\":" + num(journal_.durableIndex()));
    return true;
}

void QuorumCore::trace(const char* action, const std::string& fields) {
    if (trace_)
        trace_("{\"a\":\"" + std::string(action) + "\",\"n\":\"" + self_ + "\",\"t\":" + num(term()) +
               fields + "}");
}

bool QuorumCore::fail(std::string why, std::string& err) {
    err = fault_ = std::move(why);
    std::fprintf(stderr, "[Quorum] %s takes nothing more: %s.\n", self_.c_str(), err.c_str());
    obSink().log(obEvent("quorum.fault", LogSeverity::Error).kv("node", self_).kv("why", err));
    return false;
}

// Term and vote are durable before either is used. A primary is deposed first,
// whether or not its disk then takes the term: it starts as a follower anyway.
bool QuorumCore::moveTo(uint64_t term, const std::string& vote, std::string& err) {
    if (role() == Role::Primary && journalOnly_) {
        role_.store(Role::Follower, std::memory_order_release);
        commit_.store(0, std::memory_order_release);
        trace("StepDown", ",\"saw\":" + num(term));
        std::fprintf(stderr, "[Quorum] the witness %s gives way in term %llu to term %llu.\n", self_.c_str(),
                     static_cast<unsigned long long>(term_.load()), static_cast<unsigned long long>(term));
        obSink().log(obEvent("quorum.witness_gave_way", LogSeverity::Warn)
                         .kv("node", self_)
                         .kv("term", static_cast<unsigned long long>(term_.load()))
                         .kv("newer_term", static_cast<unsigned long long>(term)));
    } else if (role() == Role::Primary) {
        role_.store(Role::Deposed, std::memory_order_release);
        trace("StepDown", ",\"saw\":" + num(term));
        std::fprintf(stderr, "[Quorum] %s is DEPOSED: it was primary of term %llu and term %llu exists.\n",
                     self_.c_str(), static_cast<unsigned long long>(term_.load()),
                     static_cast<unsigned long long>(term));
        obSink().log(obEvent("quorum.deposed", LogSeverity::Error)
                         .kv("node", self_)
                         .kv("term", static_cast<unsigned long long>(term_.load()))
                         .kv("newer_term", static_cast<unsigned long long>(term)));
    }
    if (!terms_.advanceTo(term, err, vote)) return false;
    // The engine still writes a deposed primary's journal, under its old term.
    if (role() != Role::Deposed) {
        if (!journal_.setTerm(term)) return fail("its journal holds a term above " + num(term), err);
        role_.store(Role::Follower, std::memory_order_release);
    }
    term_.store(term, std::memory_order_release);
    unvoted_ = vote.empty() && !blank();   // a lost disk may have voted in it
    matched_ = goal_ = 0;
    votes_.clear();
    return true;
}

bool QuorumCore::hear(uint64_t term, std::string& err) {
    if (term <= this->term()) return true;
    if (!moveTo(term, {}, err)) return false;
    trace("Hear");
    return true;
}

// The end of what this node could not lose now. Not lastPosition(): on a
// primary that is the engine's.
bool QuorumCore::lastDurable(LogPosition& out, std::string& err) {
    uint32_t digest = 0;
    out = {role() == Role::Primary ? shippable() : journal_.durableIndex(), 0};
    const bool ok = log_.at(out.index, out.term, digest, err) == JournalTail::Got::Ok;
    log_.tail().close();   // a primary may not ask again for months, and checkpoints replace the file
    return ok;
}

// ── A replica ───────────────────────────────────────────────────────────────

QuorumCore::Took QuorumCore::take(const std::string& from, const repl::Append& m,
                                  repl::AppendReply& reply, std::string& err) {
    const auto refuse = [&err](std::string why) {
        err = std::move(why);
        return Took::Refused;
    };
    if (m.term < term())
        return refuse("term differs: the sender's is " + num(m.term) + ", this node's " + num(term()) +
                      ": a newer primary was promoted");
    if (!fault_.empty()) return refuse(fault_);
    if (!hear(m.term, err)) return Took::Refused;
    if (role() != Role::Follower)
        return refuse(role() == Role::Deposed
                          ? "this node was deposed and has to restart"
                          : "this node has the votes of term " + num(term()) + " or asked for them");

    if (!heardAll()) return refuse("this node's disk is empty and not every node has told it its term yet");

    const LogPosition last = sink_.last();
    const uint64_t end = m.previous.index + m.records.size();
    const auto lacks = [&](LogPosition at) {
        reply = {term(), false, at};
        trace("Receive", ",\"from\":\"" + from + "\",\"i\":0,\"rt\":0,\"pi\":" + num(m.previous.index) +
                             ",\"pt\":" + num(m.previous.term) + ",\"cut\":0,\"dur\":" + num(last.index));
        return Took::Answered;
    };
    // Through its commit index, and its checkpoint, a node's journal is every
    // later primary's, so nothing there needs comparing.
    uint64_t term1 = 0;
    uint32_t digest = 0;
    if (m.previous.index > last.index) return lacks(last);
    const auto got = log_.at(m.previous.index, term1, digest, err);
    if (got == JournalTail::Got::Unreadable) return Took::Refused;
    const uint64_t covered = log_.tail().covered().index;
    if (got == JournalTail::Got::Ok) {
        if (term1 != m.previous.term) {
            if (m.previous.index <= commitIndex() || m.previous.index <= covered)
                return fail("committed record " + num(m.previous.index) + " is of term " + num(term1) +
                                " here and of term " + num(m.previous.term) + " at the primary " + from, err),
                       Took::Refused;
            LogPosition at;
            if (!log_.lastWithin({m.previous.index - 1, m.previous.term}, at, err)) return Took::Refused;
            return lacks(at);
        }
        if (digest != 0 && m.previousDigest != 0 && digest != m.previousDigest)
            return fail("record " + text(m.previous) + " is not the one the primary " + from +
                            " has there: the two journals were written apart", err),
                   Took::Refused;
    }
    LogPosition at = m.previous;
    if (!Journal::continuesLog(at, m.term, m.records, err)) return Took::Refused;

    // Records this node has stay. The first that differs, and all after it, go.
    size_t have = 0;
    uint64_t cut = 0;
    for (; have < m.records.size() && m.records[have].logIndex <= last.index; ++have) {
        const JournalEntry& e = m.records[have];
        if (e.logIndex <= covered) continue;
        if (log_.at(e.logIndex, term1, digest, err) != JournalTail::Got::Ok) return Took::Refused;
        if (term1 == e.term) continue;
        cut = e.logIndex;
        break;
    }
    if (cut != 0) {
        if (cut <= commitIndex())
            return fail("the primary " + from + " would cut record " + num(cut) +
                            ", and this node knows " + num(commitIndex()) + " to be committed", err),
                   Took::Refused;
        std::fprintf(stderr, "[Quorum] %s cuts records %llu to %llu: the primary %s of term %llu does "
                             "not have them.\n", self_.c_str(), static_cast<unsigned long long>(cut),
                     static_cast<unsigned long long>(last.index), from.c_str(),
                     static_cast<unsigned long long>(m.term));
        if (!sink_.truncateTo(cut - 1, err)) return Took::Refused;
    }
    bool whole = true;
    if (have < m.records.size())
        whole = sink_.append(std::span(m.records).subspan(have), err);
    const uint64_t durable = sink_.last().index;
    matched_ = std::max(matched_, std::min(end, durable));
    const uint64_t known = std::min({m.commitIndex, end, durable});
    if (known > commitIndex()) commit_.store(known, std::memory_order_release);
    trace("Receive", ",\"from\":\"" + from + "\",\"i\":" + num(std::min(end, durable)) + ",\"rt\":" +
                         num(m.records.empty() ? m.previous.term : m.records.back().term) +
                         ",\"pi\":" + num(m.previous.index) + ",\"pt\":" + num(m.previous.term) +
                         ",\"cut\":" + num(cut) + ",\"dur\":" + num(durable) +
                         ",\"ci\":" + num(commitIndex()));
    if (!whole) return Took::Refused;
    if (blank()) {
        // What the lost disk acknowledged, and this primary may still count, is
        // no further than its journal is now.
        if (goal_ == 0) goal_ = m.durableIndex + 1;
        std::string why;
        if (matched_ + 1 >= goal_ && !cure("it has all that the primary had when it came back", why))
            std::fprintf(stderr, "[Quorum] %s does not vote yet: %s.\n", self_.c_str(), why.c_str());
    }
    reply = {term(), true, {matched_, 0}};
    trace("Ack", ",\"to\":\"" + from + "\",\"i\":" + num(matched_));
    return Took::Answered;
}

bool QuorumCore::mayCopy(const std::string& from, const repl::CopyBegin& c, std::string& err) {
    if (c.term < term()) {
        err = "term differs: the sender's is " + num(c.term) + ", this node's " + num(term());
        return false;
    }
    if (!fault_.empty()) return (err = fault_), false;
    if (!hear(c.term, err)) return false;
    if (role() != Role::Follower) return (err = "this node is no replica now"), false;
    if (!heardAll()) return (err = "not every node has told this empty one its term yet"), false;
    // What is committed here is the primary's too, so it lacks nothing of it.
    if (c.through.index < commitIndex() || c.covered.index <= matched_)
        return fail("the primary " + from + " offers its files through record " + num(c.through.index) +
                        ", and this node has what is committed through " + num(commitIndex()), err);
    return true;
}

void QuorumCore::leaveForCopy(const std::string& from, const repl::CopyBegin& c) {
    std::string err;
    (void)fail("the files of the primary " + from + " through record " + num(c.through.index) +
                   " take the place of its own, and it has to restart", err);
}

bool QuorumCore::journalIsThere(std::string& err) {
    const bool engineLeads = !journalOnly_ && (role() == Role::Primary || role() == Role::Deposed);
    return engineLeads || !fault_.empty() || sink_.check(err);
}

bool QuorumCore::applyCommitted(std::string& err) {
    if (role() != Role::Follower || !fault_.empty()) return fault_.empty() || ((err = fault_), false);
    const uint64_t through = commitIndex();
    if (through <= applied_) return true;
    if (!sink_.commit(through, err)) return fail("it cannot apply what is committed: " + err, err);
    applied_ = through;
    trace("Apply", ",\"i\":" + num(through));
    return true;
}

// ── A voter ─────────────────────────────────────────────────────────────────

bool QuorumCore::vote(const std::string& candidate, uint64_t term, LogPosition last, std::string& why) {
    const auto answer = [&](bool yes) {
        trace("Vote", ",\"for\":\"" + candidate + "\",\"rq\":" + num(term) + ",\"granted\":" +
                          (yes ? "true" : "false") + ",\"li\":" + num(last.index) + ",\"lt\":" +
                          num(last.term));
        return yes;
    };
    if (!fault_.empty()) return (why = fault_), answer(false);
    if (blank()) {
        why = "its disk is empty, and it may have voted before it was: it votes once it has the primary's records";
        return answer(false);
    }
    if (term < this->term()) {
        why = "this node is in term " + num(this->term()) + ", above " + num(term);
        return answer(false);
    }
    // At most one vote a term. A vote not known to be this candidate's may be
    // another's, or this node may be the term's own primary. Only the process
    // that learned of the term, and gave no vote since, knows that there is none.
    if (term == this->term() && terms_.votedFor() != candidate && !unvoted_) {
        why = "this node's vote in term " + num(term) +
              (terms_.votedFor().empty() ? " is not known" : " went to " + terms_.votedFor());
        return answer(false);
    }
    LogPosition mine;
    if (!lastDurable(mine, why)) return answer(false);
    if (last.term < mine.term || (last.term == mine.term && last.index < mine.index)) {
        std::string err;
        (void)hear(term, err);   // a primary is deposed by it even so
        why = "its journal ends at " + text(last) + " and this node's at " + text(mine) +
              ": what it lacks may be committed";
        return answer(false);
    }
    if (term > this->term()) {
        if (!moveTo(term, candidate, why)) return answer(false);
    } else if (unvoted_) {
        if (!terms_.recordVote(candidate, why)) return answer(false);
        unvoted_ = false;
    }
    return answer(true);
}

// ── A candidate ─────────────────────────────────────────────────────────────

bool QuorumCore::campaign(uint64_t& term, LogPosition& last, std::string& err) {
    if (!fault_.empty()) return (err = fault_), false;
    if (blank()) {
        err = "this node's disk is empty: it can lead once it has the primary's records";
        return false;
    }
    if (role() != Role::Follower) {
        err = role() == Role::Deposed ? "this node was deposed and has to restart"
                                      : "this node is not a replica";
        return false;
    }
    if (!lastDurable(last, err) || !moveTo(this->term() + 1, self_, err)) return false;
    role_.store(Role::Candidate, std::memory_order_release);
    votes_ = {self_};
    term = this->term();
    trace("Campaign", ",\"li\":" + num(last.index) + ",\"lt\":" + num(last.term));
    return true;
}

bool QuorumCore::granted(const std::string& voter, uint64_t term) {
    if (role() != Role::Candidate || term != this->term()) return false;
    if (knows(voter)) votes_.insert(voter);
    return votes_.size() >= quorum();
}

bool QuorumCore::win(std::string& err) {
    if (role() != Role::Candidate || votes_.size() < quorum()) {
        err = "no quorum of votes in term " + num(term());
        return false;
    }
    std::string voters;
    for (const std::string& v : votes_) voters += (voters.empty() ? "\"" : ",\"") + v + "\"";
    termStart_ = sink_.last().index + 1;
    acked_.clear();   // a witness may have led before
    trace("Elect", ",\"voters\":[" + voters + "],\"len\":" + num(termStart_ - 1));
    // What a failed attempt left in the journal is not known to be durable, so
    // this node may not vouch for it to another primary either.
    if (!sink_.beginTerm(term(), err) || journal_.durableIndex() < termStart_)
        return fail("the record that starts term " + num(term()) + " is not durable: " + err, err);
    traced_ = termStart_ - 1;
    role_.store(Role::Primary, std::memory_order_release);
    advance();
    return true;
}

void QuorumCore::giveUp() {
    if (role() == Role::Candidate) role_.store(Role::Follower, std::memory_order_release);
}

// ── A primary ───────────────────────────────────────────────────────────────

void QuorumCore::acked(const std::string& replica, const repl::AppendReply& reply) {
    if (role() != Role::Primary || reply.term != term() || !reply.matched || !knows(replica)) return;
    uint64_t& there = acked_[replica];
    there = std::max(there, std::min(reply.at.index, shippable()));
    advance();
}

uint64_t QuorumCore::ackedBy(const std::string& replica) const {
    const auto it = acked_.find(replica);
    return it == acked_.end() ? 0 : it->second;
}

uint64_t QuorumCore::shippable() const {
    const uint64_t durable = journal_.durableIndex();
    return journalOnly_ ? std::min(durable, termStart_) : durable;
}

void QuorumCore::advance() {
    if (role() != Role::Primary) return;
    const uint64_t durable = shippable();
    if (durable > traced_) {
        trace("Write", ",\"i\":" + num(durable) + ",\"rt\":" + num(term()));
        trace("Sync", ",\"i\":" + num(durable));
        traced_ = durable;
    }
    std::vector<uint64_t> held{durable};
    for (const std::string& o : others_) held.push_back(ackedBy(o));
    std::sort(held.rbegin(), held.rend());
    const uint64_t onQuorum = held[quorum() - 1];
    // Only a record of its own term is committed by counting (Raft 5.4.2): an
    // older one that a quorum holds can still be replaced.
    if (onQuorum < termStart_ || onQuorum <= commitIndex()) return;
    commit_.store(onQuorum, std::memory_order_release);
    trace("Commit", ",\"i\":" + num(onQuorum));
}

// ── What a primary sends ────────────────────────────────────────────────────

QuorumFeed::Next QuorumFeed::next(uint64_t term, uint64_t commit, uint64_t durable, size_t max,
                                  repl::Append& out, std::string& err) {
    const auto needsCopy = [&] {
        err = "a copy of the primary's journal is needed: a checkpoint dropped the records the replica "
              "lacks; primary's journal continues from " + num(log_.tail().covered().index) +
              ", replica's agrees at most through " + num(at_.index);
        return Next::Copy;
    };
    out = repl::Append{};
    out.term = term;
    out.commitIndex = commit;
    out.durableIndex = durable;
    if (!settled_) {
        LogPosition at;
        if (!log_.lastWithin({std::min(at_.index, durable), at_.term}, at, err)) return Next::Failed;
        if (at_.index < log_.tail().covered().index) return needsCopy();
        at_ = at;
        settled_ = true;
    }
    if (!matched_) {
        if (asked_) return Next::Nothing;
        uint64_t theTerm = 0;
        switch (log_.at(at_.index, theTerm, out.previousDigest, err)) {
        case JournalTail::Got::Unreadable: return Next::Failed;
        case JournalTail::Got::Behind:     return needsCopy();
        case JournalTail::Got::Ok:         break;
        }
        out.previous = at_;
        asked_ = true;
        return Next::Message;
    }
    if (at_.index >= durable) return Next::Nothing;
    log_.tail().dropIfReplaced();
    switch (log_.tail().read(at_.index + 1, durable, max, out.records, err)) {
    case JournalTail::Got::Unreadable: return Next::Failed;
    case JournalTail::Got::Behind:     return needsCopy();
    case JournalTail::Got::Ok:         break;
    }
    out.previous = at_;
    at_ = {out.records.back().logIndex, out.records.back().term};
    return Next::Message;
}

bool QuorumFeed::heartbeat(uint64_t term, uint64_t commit, uint64_t durable, repl::Append& out) const {
    if (!matched_) return false;   // its question is still out, and one answer moves at_
    out = repl::Append{};
    out.term = term;
    out.previous = at_;
    out.commitIndex = commit;
    out.durableIndex = durable;
    return true;
}

void QuorumFeed::answer(const repl::AppendReply& reply) {
    matched_ = reply.matched;
    if (reply.matched || at_.index == 0) return;
    at_ = {std::min(reply.at.index, at_.index - 1), reply.at.term};
    settled_ = asked_ = false;
}

}  // namespace OrderMatcher
