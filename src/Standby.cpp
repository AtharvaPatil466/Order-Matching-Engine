#include "Standby.h"

#include "Journal.h"
#include "StructuredLog.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <iostream>
#include <utility>

#include <unistd.h>

namespace OrderMatcher {

Standby::Standby(MatchingEngine& engine, ReportRebuild* reports)
    : engine_(engine), reports_(reports), commitPoint_(engine.commitPoint()),
      tail_(engine.getJournal()->path()), terms_(engine.getJournal()->path() + ".term") {}

Standby::~Standby() {   // not close(): the link is gone before its sink is
    if (reports_ && !promoted()) engine_.setCheckpointGate(nullptr);
}

bool Standby::start(Owner owner, std::string& err) {
    owner_ = std::move(owner);
    if (commitPoint_ && !owner_.vote) {
        err = "a replica of a quorum needs its vote";
        return false;
    }
    if (!terms_.load(err)) return false;
    if (reports_ && reports_->mismatch()) {
        err = std::string("the report store is not the primary's: ") + reports_->mismatch() +
              ". Copy the primary's store, after its journal, and start again";
        return false;
    }
    uint64_t last = engine_.getJournal()->lastIndex();
    if (commitPoint_) {   // the boot applied the checkpoint alone (replayJournal)
        uint32_t digest = 0;
        std::string why;
        // An empty journal says so and covers nothing.
        if (tail_.at(0, appliedTerm_, digest, why) == JournalTail::Got::Unreadable) {
            err = why;
            return false;
        }
        last = tail_.covered().index;
        appliedTerm_ = tail_.covered().term;
        engine_.setAppliedThrough(LogPosition{last, appliedTerm_});
    }
    if (reports_ && last > 0 && !reports_->store(last, /*evenIfNone=*/true, err)) return false;
    term_.store(terms_.term(), std::memory_order_release);
    applied_.store(last, std::memory_order_release);
    // A checkpoint drops the records a report could be made again from, so the
    // store is marked through them first.
    if (reports_)
        engine_.setCheckpointGate([this](uint64_t index) {
            std::string why;
            return reports_->store(index, /*evenIfNone=*/true, why);
        });
    return true;
}

LogPosition Standby::last() { return engine_.getJournal()->lastPosition(); }
uint32_t Standby::lastDigest() { return engine_.getJournal()->lastDigest(); }

bool Standby::following(std::string& err) const {
    if (leaving_.load(std::memory_order_acquire)) {
        err = "this node has stopped following";
        return false;
    }
    err = fault();
    return err.empty();
}

bool Standby::append(std::span<const JournalEntry> entries, std::string& err) {
    if (!following(err)) return false;

    const bool taken = engine_.appendReplicated(entries, err);
    if (engine_.getJournal()->halted()) return stop("the journal cannot be written: " + err, err);
    // What is durable is applied, also when the disk took only a part: the
    // primary sends the rest from last(), never this again.
    if (commitPoint_) return taken;   // commit() applies them
    const uint64_t durable = last().index;
    for (const JournalEntry& e : entries) {
        if (e.logIndex <= applied_.load(std::memory_order_relaxed) || e.logIndex > durable) continue;
        if (!apply(e, err)) return false;
    }
    std::string why;
    if (reports_ && !reports_->store(durable, /*evenIfNone=*/false, why)) return stop(why, err);
    if (!taken) return false;
    engine_.checkpointIfDue();
    if (engine_.getJournal()->halted()) return stop("the journal halted at a checkpoint", err);
    return true;
}

bool Standby::apply(const JournalEntry& e, std::string& err) {
    const uint64_t index = e.logIndex;
    if (!engine_.applyRecord(index, e))
        return stop("the books refuse record " + std::to_string(index) +
                    ", which the primary applied: the two nodes differ", err);
    if (reports_ && reports_->mismatch())
        return stop("the reports of record " + std::to_string(index) +
                    " are not the stored ones: " + reports_->mismatch(), err);
    applied_.store(index, std::memory_order_release);
    return true;
}

bool Standby::applyThrough(uint64_t index, std::string& err) {
    constexpr size_t kBatch = 1024;
    while (applied() < index) {
        std::string why;
        if (tail_.read(applied() + 1, index, kBatch, read_, why) != JournalTail::Got::Ok)
            return stop("record " + std::to_string(applied() + 1) +
                        " does not read back from its journal: " + why, err);
        for (const JournalEntry& e : read_) {
            if (!apply(e, err)) return false;
            appliedTerm_ = e.term;
        }
    }
    engine_.setAppliedThrough(LogPosition{applied(), appliedTerm_});
    return true;
}

bool Standby::commit(uint64_t index, std::string& err) {
    if (!following(err)) return false;
    const uint64_t durable = last().index;
    const uint64_t through = std::min({index, commitPoint_->committed(), durable});
    if (through <= applied()) return true;
    if (!applyThrough(through, err)) return false;
    std::string why;
    if (reports_ && !reports_->store(through, /*evenIfNone=*/false, why)) return stop(why, err);
    // Only when it drops at least as many records as it copies: just after a
    // boot nearly the whole file is still to be applied, and every batch would
    // rewrite it.
    if (through - tail_.covered().index < durable - through) return true;
    engine_.checkpointIfDue();
    // The replaced file still holds records that may be cut from the new one.
    tail_.dropIfReplaced();
    if (engine_.getJournal()->halted()) return stop("the journal halted at a checkpoint", err);
    return true;
}

bool Standby::truncateTo(uint64_t index, std::string& err) {
    if (!following(err)) return false;
    // A committed record is on a quorum, and every later primary has it (5.3).
    // One that would cut it is not to be followed. What these books hold is
    // committed too, or in the checkpoint, which the journal does not cut.
    if (index < std::min(commitPoint_->committed(), last().index))
        return stop("a cut after record " + std::to_string(index) +
                    " would drop a committed one (applied through " + std::to_string(applied()) +
                    ", committed through " + std::to_string(commitPoint_->committed()) + ")", err);
    if (engine_.truncateReplicated(index, err)) return true;
    if (engine_.getJournal()->halted()) return stop("the journal cannot be cut: " + err, err);
    return false;
}

bool Standby::beginTerm(uint64_t term, std::string& err) {
    if (!following(err)) return false;
    if (!engine_.beginTerm(term, err)) {
        if (engine_.getJournal()->halted()) return stop("the journal cannot be written: " + err, err);
        return false;
    }
    term_.store(term, std::memory_order_release);
    return true;
}

bool Standby::stopIfJournalGone(std::string& err) {
    if (!engine_.haltIfIdleJournalGone()) return false;
    (void)stop("the journal cannot be written: its file was removed or replaced", err);
    return true;
}

bool Standby::check(std::string& err) {
    if (leaving_.load(std::memory_order_acquire)) return true;   // promoted or closing
    return !stopIfJournalGone(err) && (err = fault()).empty();
}

bool Standby::stop(const std::string& why, std::string& err) {
    err = "this standby has stopped applying: " + why;
    {
        std::lock_guard<std::mutex> lock(faultMutex_);
        if (!fault_.empty()) {   // the owner's thread and the link's found the same halt
            err = fault_;
            return false;
        }
        fault_ = err;
    }
    obSink().log(obEvent("standby_stopped", LogSeverity::Error)
                     .kv("why", why)
                     .kv("applied", (unsigned long long)applied_.load()));
    std::cerr << "[Standby] STOPPED after record " << applied_.load() << ": " << why << ".\n"
              << "          It takes nothing more and cannot be promoted (docs/Runbook.md).\n";
    return false;
}

std::string Standby::fault() const {
    std::lock_guard<std::mutex> lock(faultMutex_);
    return fault_;
}

ReplicationStatus Standby::status() const {
    ReplicationStatus s = owner_.linkStatus ? owner_.linkStatus() : ReplicationStatus{};
    s.role = promoted() ? ReplicationStatus::Role::Primary : ReplicationStatus::Role::Standby;
    if (!commitPoint_) s.term = term_.load(std::memory_order_acquire);   // else QuorumNode's
    if (std::string why = fault(); !why.empty()) s.lastRefusal = std::move(why);
    return s;
}

void Standby::reached(Step step, const char* name) {
    step_ = step;
    obSink().log(obEvent("standby_promotion")
                     .kv("step", name)
                     .kv("term", (unsigned long long)newTerm_)
                     .kv("last_index", (unsigned long long)applied_.load()));
}

bool Standby::promote(uint64_t& newTerm, std::string& err) {
    std::lock_guard<std::mutex> lock(promoteMutex_);
    if (closed_) {
        err = "this node is shutting down";
        return false;
    }
    if (!advance(err)) return false;
    promoted_.store(true, std::memory_order_release);
    newTerm = newTerm_;
    return true;
}

// Every step before MarkGone, for a node of a quorum. Nothing is told here, not
// even to the report store, before the new term's first record is committed.
bool Standby::advanceByVote(std::string& err) {
    if (step_ == Step::Follow) {
        if (err = fault(); !err.empty()) return false;
        if (!owner_.vote(newTerm_, err)) return false;   // still a replica, and following
        leaving_.store(true, std::memory_order_release);
        reached(Step::TermDurable, "term_durable");
    }
    if (err = fault(); !err.empty()) return false;
    const uint64_t end = last().index;   // the term's first record
    if (!engine_.awaitCommitted(end)) {
        err = commitPoint_->deposed()
                  ? "a newer primary was elected meanwhile"
                  : "elected in term " + std::to_string(newTerm_) + ", but no quorum has record " +
                        std::to_string(end) + " yet (committed: " +
                        std::to_string(commitPoint_->committed()) + "); ask again";
        return false;
    }
    if (!applyThrough(end, err)) return false;
    engine_.setAppliedThrough(std::nullopt);   // from here every record is applied as it is written
    reached(Step::MarkGone, "term_committed");
    return true;
}

bool Standby::advance(std::string& err) {
    Journal& journal = *engine_.getJournal();
    if (commitPoint_ && step_ < Step::MarkGone && !advanceByVote(err)) return false;
    if (step_ == Step::Follow) {
        if (err = fault(); !err.empty()) return false;   // and keeps what it shows
        leaving_.store(true, std::memory_order_release);
        if (owner_.stopLink) owner_.stopLink();
        reached(Step::LinkStopped, "link_stopped");
    }
    if (step_ == Step::LinkStopped) {
        // Asked again: the append that was running may be the one that failed.
        if (stopIfJournalGone(err)) return false;
        if (err = fault(); !err.empty()) return false;
        const uint64_t next = terms_.term() + 1;
        if (!terms_.advanceTo(next, err)) return false;
        newTerm_ = next;
        term_.store(next, std::memory_order_release);
        reached(Step::TermDurable, "term_durable");
    }
    if (step_ == Step::TermDurable) {
        if (!journal.setTerm(newTerm_)) {
            err = "the journal holds a record of a term above " + std::to_string(newTerm_);
            return false;
        }
        const std::string mark = markPath(journal.path());
        if ((::unlink(mark.c_str()) != 0 && errno != ENOENT) || !Journal::syncDirOf(mark)) {
            err = "cannot remove " + mark + ": " + std::strerror(errno);
            return false;
        }
        reached(Step::MarkGone, "mark_gone");
    }
    if (step_ == Step::MarkGone) {
        if (reports_ && !reports_->finish(err)) return false;
        engine_.setReplayListener(nullptr);
        if (reports_) engine_.setCheckpointGate(nullptr);   // the order port sets its own
        engine_.finishReplay();
        reached(Step::ReplayDone, "replay_done");
    }
    if (step_ == Step::ReplayDone) {
        if (owner_.open && !owner_.open(err)) return false;
        reached(Step::Open, "open");
    }
    return true;
}

void Standby::stopLinkIfFaulted() {
    std::lock_guard<std::mutex> lock(promoteMutex_);
    if (closed_ || leaving_.load(std::memory_order_acquire)) return;
    if (std::string err; !commitPoint_) (void)stopIfJournalGone(err);
    if (fault().empty()) return;
    leaving_.store(true, std::memory_order_release);
    if (owner_.stopLink) owner_.stopLink();
}

void Standby::close() {
    std::lock_guard<std::mutex> lock(promoteMutex_);
    if (closed_) return;
    closed_ = true;
    leaving_.store(true, std::memory_order_release);
    if (step_ == Step::Follow && owner_.stopLink) owner_.stopLink();
}

}  // namespace OrderMatcher
