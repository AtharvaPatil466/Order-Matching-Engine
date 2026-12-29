#pragma once

// ReportStore — every execution report the order port released, per
// participant, numbered and on disk, for a session that comes back to resume
// from (lane dropcopy; the wire side is "Report streams" in TcpGateway.h).
//
// The pattern is MoldPacketJournal's store (fixed CRC'd records, torn tail
// cut, a damaged record with whole records after it refused), with its own
// format: a report is ~170 bytes, not a 50-byte ITCH message, and replay is by
// participant, not by one global number.
//
// The file: a 64-byte header ("ob-report-store v1 record=<R> response=<B>\n",
// zero padded), then one R-byte record per report in the order they were
// released:
//   [0,4)        CRC-32C of bytes [4,R)
//   [4,12)       participant
//   [12,20)      its stream number: 1, 2, ... per participant, gap-free
//   [20,20+B)    the GatewayResponse as sent, up to errorMessage (B bytes;
//                a report carries no message)
// Host byte order: only the process that wrote a store reads it. A build whose
// GatewayResponse has another layout names other R and B, and refuses the file.
//
// Marks. A store that follows a journal ends every flush with one more record,
// whose participant is kMarkParticipant and whose response's sequenceId is a
// journal index X: every report of the records through X is stored. Its orderId
// is the journal's number (JournalFileHeader::fileId; 0: not known), since an
// index alone fits any journal that is long enough. A restart
// makes again the reports after the last mark, less the ones that follow it
// (a flush cut short), and stores the rest (ReportRebuild.h). A mark is an
// ordinary record of a stream nobody can ask for, so a build from before marks
// reads the file, and this one reads a file without any.
//
// Memory: one 4-byte record number per stored report (a participant's stream
// is an array of them), so 10 million reports is 40 MB. Marks are only counted.
// ponytail: whole index in memory; a sparse per-participant index plus a scan
// if a store must outgrow RAM.
//
// Durability: append() only buffers; a flush writes everything buffered in one
// pwrite and syncs it (Journal::syncFd: fdatasync, F_FULLFSYNC on macOS). A
// flush is three steps so the sync can run off the owner's thread:
// beginFlush() takes what is buffered, syncBegun() writes and syncs it, and
// endFlush() indexes it; appends in between go to the next flush. flush() is
// the three in a row. The gateway begins one when the previous one has ended
// and reports released meanwhile are waiting, and sends none of a flush's
// reports before its end. A report not yet through endFlush is not stored:
// last() and read() see it only after. A write or sync that fails cuts the
// file back to its last good record and fails the store: it appends nothing
// more until reopened, and the gateway withholds every report from then on. So
// does a sync after which the path no longer names this file (removed, or
// replaced): a restart would not find what it wrote. One stat a sync, on the
// thread that syncs.
//
// Threads: the owner's (the gateway's event thread) does everything except
// syncBegun(), which one other thread (the gateway's store-sync thread) may
// run between a beginFlush() and its endFlush(), and fileIsThere(), any thread.
// syncBegun() touches only the bytes the
// flush took, the file past the stored end and failed(); the handoff between
// the two threads orders it. The counters are atomic for /metrics.

#include "Journal.h"     // computeCRC32, Journal::syncFd, Journal::syncDirOf
#include "StructuredLog.h"
#include "TcpGateway.h"  // GatewayResponse, GatewayReportStream

#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <algorithm>
#include <unordered_map>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace OrderMatcher {

class ReportStore {
public:
    static constexpr size_t kHeaderBytes = 64;
    static constexpr size_t kPrefixBytes = 20;   // CRC, participant, stream number
    static constexpr size_t kResponseBytes = offsetof(GatewayResponse, errorMessage);
    static constexpr size_t kRecordBytes = (kPrefixBytes + kResponseBytes + 7) / 8 * 8;
    static constexpr ParticipantId kMarkParticipant = ~ParticipantId{0};

    ReportStore() = default;
    ~ReportStore() { if (fd_ >= 0) ::close(fd_); }
    ReportStore(const ReportStore&) = delete;
    ReportStore& operator=(const ReportStore&) = delete;

    // Open the store at `path`, creating it if it does not exist, and index it.
    // False, with `error` naming the path and what is wrong, when it cannot be
    // used: not a report store, another layout, a damaged record with whole
    // records after it, or a stream out of order. A torn tail is cut and logged.
    bool open(const std::string& path, std::string& error) {
        const auto fail = [&](const std::string& what, int err = 0) {
            error = "report store " + path + ": " + what +
                    (err ? std::string(": ") + std::strerror(err) : std::string());
            if (fd_ >= 0) ::close(fd_);
            fd_ = -1;
            return false;
        };
        if (fd_ >= 0) return fail("already open");
        struct stat st{};
        const bool existed = ::stat(path.c_str(), &st) == 0;
        fd_ = ::open(path.c_str(), O_RDWR | O_CREAT, 0644);
        if (fd_ < 0) return fail("cannot open", errno);
        if (!existed && !Journal::syncDirOf(path)) return fail("cannot sync its directory", errno);
        path_ = path;
        std::string what;
        if (!checkHeader(what)) return fail(what, errno);
        if (!scan(what)) return fail(what, errno);
        return true;
    }

    bool isOpen() const { return fd_ >= 0; }
    bool failed() const { return failed_.load(std::memory_order_relaxed); }

    // Buffer `r` as `p`'s next report; its stream number, or 0 once the store
    // has failed (the report is then not stored).
    uint64_t append(ParticipantId p, const GatewayResponse& r) {
        if (fd_ < 0 || failed()) return 0;
        Stream& s = streams_[p];
        const uint64_t seq = s.stored + s.pending + 1;
        ++s.pending;
        const size_t at = buffered_.size();
        buffered_.resize(at + kRecordBytes, 0);
        uint8_t* rec = buffered_.data() + at;
        const uint64_t who = p;
        std::memcpy(rec + 4, &who, sizeof who);
        std::memcpy(rec + 12, &seq, sizeof seq);
        std::memcpy(rec + kPrefixBytes, &r, kResponseBytes);
        clearReportPadding(rec + kPrefixBytes);
        const uint32_t crc = computeCRC32(rec + 4, kRecordBytes - 4);
        std::memcpy(rec, &crc, sizeof crc);
        return seq;
    }

    // Write and sync what append() buffered since the last flush. True when it
    // is all stored (or there was nothing); false when the store has failed.
    bool flush() {
        if (!beginFlush()) return !failed();
        return endFlush(syncBegun());
    }

    // Take everything buffered for one write and sync. False, taking nothing,
    // when nothing is buffered or the store has failed. Not while a flush is
    // in flight. `through`, if not 0, is marked: the buffered reports end the
    // reports of journal records through it.
    bool beginFlush(uint64_t through = 0) {
        if (buffered_.empty()) return false;
        if (failed()) return dropBuffered(), false;
        if (through != 0) appendMark(through);
        inFlight_.swap(buffered_);
        return true;
    }

    // The number of the journal this store follows, for its marks to name.
    void setJournal(uint32_t fileId) { journal_ = fileId; }
    uint32_t journal() const { return journal_; }
    // The one the last stored mark names. 0: none, or a mark from before numbers.
    uint64_t markedJournal() const { return markedJournal_; }

    // Store a mark now, with whatever is buffered before it.
    bool mark(uint64_t through) {
        appendMark(through);
        return flush();
    }
    // The last stored mark, and how many reports were stored after it.
    bool marked() const { return marked_; }
    uint64_t markedThrough() const { return markedThrough_; }
    uint64_t reportsAfterMark() const { return afterMark_; }
    // The `n`th (from 0) report after the last mark; false if it does not read back.
    bool readAfterMark(uint64_t n, ParticipantId& p, GatewayResponse& out) const {
        uint8_t rec[kRecordBytes];
        const off_t at = end_ - static_cast<off_t>((afterMark_ - n) * kRecordBytes);
        uint64_t seq = 0;
        if (n >= afterMark_ ||
            ::pread(fd_, rec, sizeof rec, at) != static_cast<ssize_t>(sizeof rec) ||
            !wholeRecord(rec, p, seq))
            return false;
        out = GatewayResponse{};
        std::memcpy(static_cast<void*>(&out), rec + kPrefixBytes, kResponseBytes);
        return true;
    }
    // Forget what append() buffered and no flush has taken.
    void discardBuffered() { dropBuffered(); }

    // Write and sync what beginFlush() took; any one thread. False when the
    // store has failed: the file is cut back to its last stored record.
    bool syncBegun() {
        const ssize_t n = ::pwrite(fd_, inFlight_.data(), inFlight_.size(), end_);
        const bool written = n == static_cast<ssize_t>(inFlight_.size());
        const bool synced = written && Journal::syncFd(fd_);
        if (synced && fileIsThere()) return true;
        const int err = (n < 0 || written) ? errno : ENOSPC;
        // A part-written record left in place would sit in front of the next
        // run's records: a corrupt store, not a torn tail.
        const bool cut = ::ftruncate(fd_, end_) == 0;
        if (!synced) fail(written ? "sync" : "write", std::strerror(err), cut);
        return false;
    }

    // Whether a restart would find this store under its name. If not, it has
    // failed: before anything that only this file makes safe to drop.
    bool fileIsThere() {
        int err = 0;
        if (Journal::isNamed(fd_, path_, err)) return true;
        fail("find", err ? std::strerror(err) : "another file has its name", false);
        return false;
    }

    // Index what syncBegun() stored (`synced`), or drop it and everything
    // appended since (it failed). True when the flush is stored.
    bool endFlush(bool synced) {
        if (!synced) return dropBuffered(), false;
        syncs_.fetch_add(1, std::memory_order_relaxed);
        uint32_t recordNo = static_cast<uint32_t>((end_ - kHeaderBytes) / kRecordBytes);
        for (size_t at = 0; at < inFlight_.size(); at += kRecordBytes, ++recordNo) {
            uint64_t who = 0;
            std::memcpy(&who, inFlight_.data() + at + 4, sizeof who);
            Stream& s = streams_[who];
            s.add(who, recordNo);
            --s.pending;
            noteStored(who, inFlight_.data() + at);
        }
        end_ += static_cast<off_t>(inFlight_.size());
        bytes_.store(static_cast<uint64_t>(end_), std::memory_order_relaxed);
        inFlight_.clear();
        return true;
    }

    // The last stored number of `p`'s stream; 0 when it has none.
    uint64_t last(ParticipantId p) const {
        const auto it = streams_.find(p);
        return it == streams_.end() ? 0 : it->second.stored;
    }

    // Up to `max` of `p`'s stored reports from number `from` on, in order:
    // emit(const GatewayResponse&, const GatewayReportStream&) for each. Stops
    // at a record that does not read back as written (logged), so the caller
    // sees fewer than it asked for. Returns how many it emitted.
    template <typename Emit>
    size_t read(ParticipantId p, uint64_t from, size_t max, Emit&& emit) const {
        const auto it = streams_.find(p);
        if (it == streams_.end() || from == 0 || from > it->second.records.size()) return 0;
        const std::vector<uint32_t>& recs = it->second.records;
        const size_t n = std::min<size_t>(max, recs.size() - (from - 1));
        uint8_t rec[kRecordBytes];
        for (size_t i = 0; i < n; ++i) {
            const uint64_t seq = from + i;
            const off_t at = static_cast<off_t>(kHeaderBytes) +
                             static_cast<off_t>(recs[seq - 1]) * static_cast<off_t>(kRecordBytes);
            uint64_t who = 0, got = 0;
            if (::pread(fd_, rec, sizeof rec, at) != static_cast<ssize_t>(sizeof rec) ||
                !wholeRecord(rec, who, got) || who != p || got != seq) {
                obSink().log(obEvent("report_store_record_damaged", LogSeverity::Error)
                                 .kv("path", path_)
                                 .kv("participant", static_cast<unsigned long long>(p))
                                 .kv("seq", static_cast<unsigned long long>(seq)));
                return i;
            }
            GatewayResponse r{};
            // The prefix of a standard-layout struct; errorMessage stays zero.
            std::memcpy(static_cast<void*>(&r), rec + kPrefixBytes, kResponseBytes);
            emit(r, GatewayReportStream{p, seq});
        }
        return n;
    }

    uint64_t reportsStored() const { return stored_.load(std::memory_order_relaxed); }
    uint64_t bytes() const { return bytes_.load(std::memory_order_relaxed); }
    uint64_t syncs() const { return syncs_.load(std::memory_order_relaxed); }

private:
    struct Stream {
        std::vector<uint32_t> records;   // record number of stream number i + 1
        uint64_t stored{0};              // the last stored number
        uint64_t pending{0};             // appended, not yet flushed

        // Nobody reads a mark by number, and there is one a flush.
        void add(uint64_t who, uint32_t recordNo) {
            ++stored;
            if (who != kMarkParticipant) records.push_back(recordNo);
        }
    };

    static std::string header() {
        std::string h = "ob-report-store v1 record=" + std::to_string(kRecordBytes) +
                        " response=" + std::to_string(kResponseBytes) + "\n";
        h.resize(kHeaderBytes, '\0');
        return h;
    }

    // Said once. `fd`: a file without a name can be copied from it (Runbook 8).
    void fail(const char* operation, const char* why, bool cut) {
        if (failed_.exchange(true, std::memory_order_relaxed)) return;
        obSink().log(obEvent("report_store_failed", LogSeverity::Error)
                         .kv("path", path_)
                         .kv("operation", operation)
                         .kv("errno", why)
                         .kv("fd", static_cast<long long>(fd_))
                         .kv("cut", static_cast<long long>(cut)));
    }

    static bool wholeRecord(const uint8_t* rec, uint64_t& who, uint64_t& seq) {
        uint32_t crc = 0;
        std::memcpy(&crc, rec, sizeof crc);
        std::memcpy(&who, rec + 4, sizeof who);
        std::memcpy(&seq, rec + 12, sizeof seq);
        return crc == computeCRC32(rec + 4, kRecordBytes - 4) && seq != 0;
    }

    void appendMark(uint64_t through) {
        GatewayResponse m{};
        m.sequenceId = through;
        m.orderId = journal_;
        (void)append(kMarkParticipant, m);
    }

    // One record is stored: a report counts, a mark moves the store's position.
    void noteStored(uint64_t who, const uint8_t* rec) {
        if (who != kMarkParticipant) {
            stored_.fetch_add(1, std::memory_order_relaxed);
            ++afterMark_;
            return;
        }
        std::memcpy(&markedThrough_, rec + kPrefixBytes + offsetof(GatewayResponse, sequenceId),
                    sizeof markedThrough_);
        std::memcpy(&markedJournal_, rec + kPrefixBytes + offsetof(GatewayResponse, orderId),
                    sizeof markedJournal_);
        marked_ = true;
        afterMark_ = 0;
    }

    void dropBuffered() {
        buffered_.clear();
        inFlight_.clear();
        for (auto& [p, s] : streams_) s.pending = 0;
    }

    // The header is ours, or the file is new (or its creation was cut short)
    // and gets it, synced.
    bool checkHeader(std::string& what) {
        const std::string want = header();
        char got[kHeaderBytes];
        errno = 0;
        const ssize_t n = ::pread(fd_, got, sizeof got, 0);
        if (n < 0) return (what = "cannot read its header"), false;
        if (n == static_cast<ssize_t>(sizeof got) && want.compare(0, sizeof got, got, sizeof got) == 0)
            return true;
        if (want.compare(0, static_cast<size_t>(n), got, static_cast<size_t>(n)) == 0) {
            if (::pwrite(fd_, want.data(), want.size(), 0) == static_cast<ssize_t>(want.size()) &&
                Journal::syncFd(fd_))
                return true;
            return (what = "cannot write its header"), false;
        }
        errno = 0;
        const std::string text(got, static_cast<size_t>(n));
        if (text.compare(0, 19, "ob-report-store v1 ") != 0)
            return (what = "is not a report store"), false;
        what = "was written by a build with another report layout (" +
               text.substr(0, text.find('\n')) + "; this build: " +
               want.substr(0, want.find('\n')) + "); archive it and start a new one";
        return false;
    }

    // Every whole record, checked and indexed; a torn tail cut.
    bool scan(std::string& what) {
        struct stat st{};
        errno = 0;
        if (::fstat(fd_, &st) != 0) return (what = "cannot stat"), false;
        const off_t body = static_cast<off_t>(kHeaderBytes);
        const off_t rec = static_cast<off_t>(kRecordBytes);
        const off_t whole = st.st_size > body ? (st.st_size - body) / rec : 0;
        constexpr off_t kChunk = 4096;   // records per read
        std::vector<uint8_t> buf(static_cast<size_t>(kChunk * rec));
        off_t damaged = -1;              // the first damaged record's number
        for (off_t i = 0; i < whole; i += kChunk) {
            const off_t n = std::min(kChunk, whole - i);
            errno = 0;
            if (::pread(fd_, buf.data(), static_cast<size_t>(n * rec), body + i * rec) != n * rec)
                return (what = "cannot read"), false;
            for (off_t k = 0; k < n; ++k) {
                uint64_t who = 0, seq = 0;
                if (!wholeRecord(buf.data() + k * rec, who, seq)) {
                    if (damaged < 0) damaged = i + k;
                    continue;
                }
                errno = 0;
                if (damaged >= 0)
                    return (what = "is corrupt: record " + std::to_string(damaged) +
                                   " is damaged and whole records follow it"),
                           false;
                Stream& s = streams_[who];
                if (seq != s.stored + 1)
                    return (what = "is corrupt: record " + std::to_string(i + k) +
                                   " is participant " + std::to_string(who) + "'s number " +
                                   std::to_string(seq) + ", expected " +
                                   std::to_string(s.stored + 1)),
                           false;
                s.add(who, static_cast<uint32_t>(i + k));
                noteStored(who, buf.data() + k * rec);
            }
        }
        end_ = body + (damaged >= 0 ? damaged : whole) * rec;
        bytes_.store(static_cast<uint64_t>(end_), std::memory_order_relaxed);
        if (st.st_size <= end_) return true;
        errno = 0;
        if (::ftruncate(fd_, end_) != 0 || !Journal::syncFd(fd_))
            return (what = "cannot cut its torn tail"), false;
        obSink().log(obEvent("report_store_torn_tail", LogSeverity::Warn)
                         .kv("path", path_)
                         .kv("bytes_cut", static_cast<long long>(st.st_size - end_)));
        return true;
    }

    int fd_{-1};
    std::string path_;
    off_t end_{0};                                   // where the next record goes
    std::vector<uint8_t> buffered_;                  // appended, not yet flushed
    std::vector<uint8_t> inFlight_;                  // taken by beginFlush, not yet ended
    std::unordered_map<ParticipantId, Stream> streams_;
    bool marked_{false};                             // any mark stored
    uint64_t markedThrough_{0};
    uint64_t markedJournal_{0};      // and the journal it names
    uint32_t journal_{0};            // see setJournal()
    uint64_t afterMark_{0};                          // reports stored since it
    std::atomic<bool> failed_{false};
    std::atomic<uint64_t> stored_{0};
    std::atomic<uint64_t> bytes_{0};
    std::atomic<uint64_t> syncs_{0};
};

}  // namespace OrderMatcher
