#pragma once

// ReportRebuild — brings a report store up to its journal at boot (lane
// reports; "Report streams" in TcpGateway.h says why it can).
//
// A report is stored after the record behind it, so a crash can leave records
// whose reports nobody stored: the gateway had released them, or was about to,
// and no client had heard them. Replay makes every report again
// (MatchingEngine::ReplayListener), in the order the gateway releases them, and
// this appends the ones the store does not have, with the numbers they would
// have had. Exactly those: the store's last mark names the record through which
// it has every report, and the reports after the mark (a flush cut short) are
// the first ones of the records after it.
//
// Use, before the order port opens and the engine's workers start:
//   ReportStore store;  store.open(path, err);
//   ReportRebuild rebuild(store);
//   engine.setReplayListener(&rebuild);  bootJournal(...);
//   engine.setReplayListener(nullptr);   rebuild.finish(err);
//   gateway.enableExecutionReports();    gateway.adoptReportStore(...);
//
// A standby (Standby.h) keeps one for as long as it follows: constructed with
// `following`, it calls store() after each batch it applied, and finish() when
// it is promoted. Its streams must be the primary's, number for number, so what
// is logged below on a single node is a mismatch() there, and nothing is
// written. One case is not: a store ahead of the journal, which is what copying
// the primary's store after its journal gives. Its reports are recognised as
// the records arrive.
//
// Where a store and a journal do not belong together, nothing is guessed: the
// store is marked at the journal's end and goes on from there, logged.
//   - A store from before marks (or one only journal-less runs wrote): which
//     records it has cannot be told. What a crash just before the upgrade lost
//     stays lost, as it was then.
//   - A mark that names another journal, or is beyond this one's end: the
//     journal was replaced.
//   - Reports after the mark that are not this journal's.
//   - A new store beside a journal a checkpoint has shortened: its streams
//     would be numbered from the middle. Beside a whole journal it gets every
//     report there ever was, numbered as they always would have been.
// Not detected: a journal replaced by a copy of itself that went on by itself,
// or by one from before journals had a number (JournalFileHeader::fileId). Keep
// a store with its journal, or archive both. Nor does a standby compare the
// numbers: a copy cut short between its two renames (QuorumCopy.h) leaves the
// primary's store beside the standby's own journal, and following allows it.
//
// Nothing is written before finish() or store(), so a replay that bootJournal
// refuses leaves the store as it was.
// ponytail: a boot's reports to add wait in memory (~200 B each); normally a few,
// and for a new store the whole journal's. Flush by record if that grows too large.

#include "MatchingEngine.h"
#include "ReportStore.h"
#include "StructuredLog.h"
#include "TcpGateway.h"

#include <cstdint>
#include <string>

namespace OrderMatcher {

class ReportRebuild : public MatchingEngine::ReplayListener {
public:
    explicit ReportRebuild(ReportStore& store, bool following = false)
        : store_(store), following_(following) {}

    void onReplayBegin(uint64_t last, bool whole, uint32_t fileId) override {
        last_ = last;
        began_ = true;
        store_.setJournal(fileId);
        if (!store_.marked()) {
            const bool fresh = store_.reportsStored() == 0;
            if (fresh && whole) return;   // every report, from the first record
            if (!fresh) return startAtEnd("the store has no mark");
            return startAtEnd("a new store beside a checkpointed journal");
        }
        // An empty journal's number is not on disk before its first record.
        if (!following_ && last != 0 && fileId != 0 && store_.markedJournal() != 0 &&
            store_.markedJournal() != fileId)
            return startAtEnd("the store's reports are another journal's");
        if (!following_ && store_.markedThrough() > last)
            return startAtEnd("the journal ends before the store");
        after_ = store_.markedThrough();
        skip_ = store_.reportsAfterMark();
    }

    void onReplayRecord(uint64_t index, const JournalEntry& e) override {
        index_ = index;
        if (index > last_) last_ = index;   // a standby's journal grows
        time_ = e.timestamp;
        symbol_ = e.symbolId;
        // An order a checkpoint put back is told to nobody; its fills are
        // counted from where it stood.
        if (e.entryType == JournalEntry::Type::Snapshot &&
            (e.newQty & (SNAPSHOT_PEG_QUEUE | SNAPSHOT_LOC_QUEUE)) == 0)
            reports_.rest(e.symbolId, e.orderId, snapshotCumQty(e), e.quantity);
    }

    void onTrade(const Trade& t) override {
        add(reports_.fill(t, t.buyOrderId, Side::Buy, time_));
        add(reports_.fill(t, t.sellOrderId, Side::Sell, time_));
    }
    void onOrderUpdate(const OrderUpdate& u) override { add(reports_.update(u, symbol_, time_)); }

    // A standby's: why its reports cannot be the primary's; null while they are.
    const char* mismatch() const { return mismatch_; }

    // A standby's, once records through `through` are applied: store the reports
    // they caused, synced, and mark the store there. Without any it writes
    // nothing, unless `evenIfNone` asks for the mark. False, with `error`, when
    // it cannot be written.
    bool store(uint64_t through, bool evenIfNone, std::string& error) {
        if (mismatch_) return (error = mismatch_), false;
        // Behind a store that was copied ahead: it has these already.
        if (skip_ != 0 || (store_.marked() && store_.markedThrough() >= through)) return true;
        if (added_ == marked_ && !evenIfNone) return true;
        if (!store_.mark(through)) return (error = "report store: cannot be written"), false;
        marked_ = added_;
        return true;
    }

    // Store what is missing and mark the store at the journal's end. False,
    // with `error`, when it cannot be written. A no-op if nothing was replayed.
    // A promoted standby's too: whatever its store has beyond its journal was
    // told by the old primary, and the numbers after it are not used again.
    bool finish(std::string& error) {
        if (!began_) return true;
        following_ = false;
        if (skip_ != 0) startAtEnd("reports after the store's last mark are not in the journal");
        if ((added_ != 0 || !store_.marked() || store_.markedThrough() != last_ ||
             store_.markedJournal() != store_.journal() || store_.reportsAfterMark() != 0) &&
            !store_.mark(last_)) {
            error = "report store: cannot write the reports a restart made again";
            return false;
        }
        return true;
    }

    uint64_t added() const { return added_; }

private:
    void startAtEnd(const char* why) {
        if (following_) {
            mismatch_ = why;
            return;
        }
        obSink().log(obEvent("report_store_marked_at_journal_end", LogSeverity::Warn)
                         .kv("why", why)
                         .kv("stored", (unsigned long long)store_.reportsStored())
                         .kv("marked_through", (unsigned long long)store_.markedThrough())
                         .kv("journal_last", (unsigned long long)last_));
        store_.discardBuffered();
        after_ = last_;
        skip_ = added_ = 0;
    }

    void add(const ExecutionReports::Report& r) {
        if (index_ <= after_ || mismatch_) return;
        if (skip_ == 0) {
            if (store_.append(r.participant, r.resp) != 0) ++added_;
            return;
        }
        ParticipantId p = 0;
        GatewayResponse stored{};
        if (!store_.readAfterMark(store_.reportsAfterMark() - skip_, p, stored) ||
            p != r.participant || !same(stored, r.resp))
            return startAtEnd("reports after the store's last mark are not this journal's");
        --skip_;
    }

    // What a client reads of a report, field by field: padding is not compared.
    static bool same(const GatewayResponse& a, const GatewayResponse& b) {
        return a.type == b.type && a.orderId == b.orderId && a.rejectReason == b.rejectReason &&
               a.sequenceId == b.sequenceId && a.trade.tradeId == b.trade.tradeId &&
               a.trade.quantity == b.trade.quantity && a.trade.price == b.trade.price &&
               a.orderUpdate.status == b.orderUpdate.status &&
               a.orderUpdate.filledQty == b.orderUpdate.filledQty &&
               a.orderUpdate.remainingQty == b.orderUpdate.remainingQty &&
               a.orderUpdate.timestamp == b.orderUpdate.timestamp;
    }

    ReportStore& store_;
    ExecutionReports reports_;
    uint64_t last_{0};      // the journal's last index
    uint64_t after_{0};     // reports of records past this one are looked at
    uint64_t skip_{0};      // of those, how many the store still has
    uint64_t added_{0};
    uint64_t marked_{0};    // of those, how many a mark covers (store())
    uint64_t index_{0};     // the record being replayed, and its time
    uint64_t time_{0};
    SymbolId symbol_{0};    // its book, whose events it causes
    bool began_{false};
    bool following_{false};
    const char* mismatch_{nullptr};
};

}  // namespace OrderMatcher
