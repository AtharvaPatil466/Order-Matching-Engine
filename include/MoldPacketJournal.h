#pragma once

// MoldPacketJournal — the MoldUDP64 application messages a feed has sent,
// keyed by sequence number, for the re-request services to answer from.
//
// Two backings, one API (record, replayRange, contains, size, lowestSeq,
// highestSeq):
//
//   * In memory (the default): a ring of the last maxEntries messages. A
//     subscriber further behind, or any subscriber after a restart, gets
//     "unavailable".
//   * A store (openStore): every message also goes to a file, and the file is
//     the journal: a re-request for any number the session sent and stored is
//     answered from it, however old, and across restarts.
//
// The store file: a 64-byte header naming the session ("itch-store v1
// session=<s>\n", zero padded), then one fixed 64-byte record per message, in
// sequence order:
//   [0,4)    CRC-32C of bytes [4,64)
//   [4,12)   sequence number, big-endian
//   [12,14)  payload length, big-endian, at most 50 (every ITCH 5.0 message)
//   [14,64)  payload, zero padded
// Fixed records put any number's bytes at an offset computed from the runs of
// consecutive numbers the file holds, so memory is one entry per run, not per
// message: a run ends only where the feed restarted past a gap (a crash) or
// the store stopped writing. 64 bytes a message is 64 MB per million.
// ponytail: fixed stride wastes about half the bytes on short messages;
// variable records plus a sparse index if disk matters more than simplicity.
//
// Durability: one write(2) per datagram, never an fsync. record() runs on the
// gateway's event thread, which also acks orders, so it only buffers the
// record; flushStore() writes everything buffered in one write(2), and the
// feed calls it immediately before each datagram leaves (ItchUdpPublisher's
// setBeforeSend). So a number is in the page cache before any datagram
// carrying it is sent, and a process crash loses only numbers never sent; an
// OS crash can lose the unflushed tail. Lost tail and the numbers the sequence
// lease skips after a crash are one hole either way, answered as unavailable
// (Rule 13.7), and the restart's start of day resyncs every book. A buffered
// number is not yet published as far as readers go: replayRange, contains,
// size, lowestSeq and highestSeq see it only once it is written. The buffer is
// also written once it holds MOLD_STORE_MAX_BUFFERED records, so a caller that
// never flushes cannot grow it without bound.
//
// Gaps: numbers the store does not hold (the crash hole, a lost tail,
// anything after a write failure) are never "not yet published". lowestSeq()
// is the bottom of the unbroken run that ends at highestSeq(), the newest
// number recorded; a newest number the store could not write leaves no such
// run, and lowestSeq() is highestSeq() + 1. So a request starting in a gap
// starts below lowestSeq(), which the services answer as unavailable.
// replayRange() always delivers ONE run of consecutive numbers, because a
// SoupBinTCP Sequenced Data packet carries no sequence number: the subscriber
// places each message by its position. A range starting on a held number gets
// the run from it, up to the range's end or the first gap; one starting in a
// gap gets the held run that ends the range (or nothing), and the services
// add End of Session.
//
// Open (openStore) checks the whole file: a header for another session, a
// damaged record with whole records after it, numbers out of order, or a
// newest number at or above the feed's next one refuse to open. Damaged or
// partial bytes after the last good record are a torn tail (a crash
// mid-write): cut, logged, not an error. A write that fails later (disk full)
// is cut back to the end of the last good write, logged, and the store
// appends nothing more until it is reopened: the feed keeps publishing (the
// datagram still goes out), and the numbers it could not write, that write's
// included, are answered as unavailable.
//
// Concurrency: one internal mutex guards every public method, so record() on
// the publishing thread and replayRange() on the services' connection threads
// may run concurrently. replayRange() works out what to send under the lock,
// then reads the file (one pread) and runs its callback after releasing it:
// the service's callback is a blocking TCP send, and running it under the lock
// let one subscriber that stopped reading stall record() for the whole feed.
// The file is closed when the last reader lets go of it, so closeStore() may
// run while a request is in flight.

#include "Journal.h"        // computeCRC32
#include "StructuredLog.h"
#include "WireBytes.h"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <deque>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace OrderMatcher {

constexpr size_t MOLD_STORE_HEADER_BYTES = 64;
constexpr size_t MOLD_STORE_RECORD_BYTES = 64;
constexpr size_t MOLD_STORE_RECORD_PREFIX = 14;   // CRC, sequence, length
constexpr size_t MOLD_STORE_MAX_PAYLOAD = MOLD_STORE_RECORD_BYTES - MOLD_STORE_RECORD_PREFIX;
// Records buffered before record() writes them itself (a full datagram holds
// at most about 100).
constexpr size_t MOLD_STORE_MAX_BUFFERED = 256;

class MoldPacketJournal {
public:
    explicit MoldPacketJournal(size_t maxEntries = 4096)
        : maxEntries_(maxEntries) {}

    // Record one application message at the given sequence number.
    // Sequence numbers should be monotonically increasing. In memory,
    // duplicate or out-of-order writes are silently appended (the service
    // would surface them as duplicates on replay); a store refuses them
    // and stops appending, as it does on a write failure. With a store the
    // record is buffered until flushStore().
    void record(uint64_t seq, const void* payload, uint16_t len) {
        std::lock_guard<std::mutex> lock(mu_);
        if (store_) {
            bufferForStore(seq, payload, len);
            return;
        }
        Entry e;
        e.seq = seq;
        e.bytes.assign(reinterpret_cast<const uint8_t*>(payload),
                       reinterpret_cast<const uint8_t*>(payload) + len);
        entries_.push_back(std::move(e));
        // Trim to bound. Eviction is from the oldest end; the lowest
        // available sequence steps up after eviction.
        while (entries_.size() > maxEntries_) entries_.pop_front();
    }

    // Replay messages in [startSeq, startSeq + count). For each
    // sequence that's still in the journal, the callback is invoked
    // with (seq, payload, len). Returns the count of messages
    // actually delivered (will be < count if some have been evicted
    // or are not yet recorded). With a store, one run of consecutive
    // numbers (see the header comment).
    //
    // Pass count == 0 to replay from startSeq to the end of the
    // journal (with a store, at most 65535 messages). The callback runs
    // without the journal lock held.
    size_t replayRange(uint64_t startSeq, uint16_t count,
                       std::function<void(uint64_t, const uint8_t*, size_t)> cb) const {
        std::vector<Entry> range;
        StoreRun run;
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (store_) run = storeRun(startSeq, count);
            else range = copyRange(startSeq, count);
        }
        if (run.file) return replayFromStore(run, cb);
        for (const auto& e : range) cb(e.seq, e.bytes.data(), e.bytes.size());
        return range.size();
    }

    // Back the journal with the file at `path` for MoldUDP64 session
    // `session`, creating it if it does not exist. `nextSeq` is the number
    // the feed sends next: a store already holding it or anything above
    // would answer for numbers the feed is about to send again. False, with
    // `error` naming the path and what is wrong, when the file cannot be
    // used; the journal is then unchanged.
    bool openStore(const std::string& path, const std::string& session, uint64_t nextSeq,
                   std::string& error) {
        std::lock_guard<std::mutex> lock(mu_);
        const auto fail = [&](const std::string& what, int err = 0) {
            error = "retransmission store " + path + ": " + what +
                    (err ? std::string(": ") + std::strerror(err) : std::string());
            return false;
        };
        if (store_) return fail("this journal already has a store open");
        const int fd = ::open(path.c_str(), O_RDWR | O_CREAT, 0644);
        if (fd < 0) return fail("cannot open", errno);
        auto file = std::make_shared<const StoreFile>(fd);
        std::string what;
        if (!checkHeader(fd, session, what)) return fail(what, errno);
        StoreScan scan;
        if (!scanRecords(fd, path, scan, what)) return fail(what, errno);
        if (scan.newest >= nextSeq)
            return fail("holds numbers up to " + std::to_string(scan.newest) +
                        ", but the feed sends " + std::to_string(nextSeq) +
                        " next and would send them again; remove it together with the "
                        "sequence file to start a new session");
        store_ = std::move(file);
        storePath_ = path;
        segments_ = std::move(scan.segments);
        storeEnd_ = scan.end;
        stored_ = scan.count;
        newest_ = scan.newest;
        bufferedNewest_ = 0;
        storeWrites_ = 0;
        storeFailed_ = false;
        return true;
    }

    // Writes what record() buffered since the last call, in one write(2).
    // The feed calls it immediately before each datagram leaves. A no-op
    // without a store or with nothing buffered.
    void flushStore() {
        std::lock_guard<std::mutex> lock(mu_);
        if (store_) writeBuffered();
    }

    // write(2) calls made on the store since it was opened.
    uint64_t storeWrites() const {
        std::lock_guard<std::mutex> lock(mu_);
        return storeWrites_;
    }

    // Writes what is buffered, then back to memory only (empty). The file
    // closes once no request is reading it.
    void closeStore() {
        std::lock_guard<std::mutex> lock(mu_);
        if (store_) writeBuffered();
        store_.reset();
        segments_.clear();
        storeEnd_ = 0;
        stored_ = 0;
        newest_ = 0;
        bufferedNewest_ = 0;
        storeWrites_ = 0;
        storeFailed_ = false;
    }

    // The store could not take a message and appends nothing more until
    // reopened.
    bool storeFailed() const {
        std::lock_guard<std::mutex> lock(mu_);
        return storeFailed_;
    }

    bool contains(uint64_t seq) const {
        std::lock_guard<std::mutex> lock(mu_);
        if (store_) return segmentHolding(seq) != nullptr;
        if (entries_.empty()) return false;
        return seq >= entries_.front().seq && seq <= entries_.back().seq;
    }

    size_t size() const {
        std::lock_guard<std::mutex> lock(mu_);
        return store_ ? stored_ : entries_.size();
    }

    // The bottom of the unbroken run ending at highestSeq(); 0 when empty.
    uint64_t lowestSeq() const {
        std::lock_guard<std::mutex> lock(mu_);
        if (store_) {
            if (newest_ == 0) return 0;
            if (segments_.empty() || segments_.back().last != newest_) return newest_ + 1;
            return segments_.back().first;
        }
        return entries_.empty() ? 0 : entries_.front().seq;
    }

    // The newest number recorded (with a store, written or found unwritable,
    // held or not; a buffered one is not yet); 0 when empty.
    uint64_t highestSeq() const {
        std::lock_guard<std::mutex> lock(mu_);
        if (store_) return newest_;
        return entries_.empty() ? 0 : entries_.back().seq;
    }

private:
    struct Entry {
        uint64_t              seq{0};
        std::vector<uint8_t>  bytes;
    };

    // Owns the descriptor; shared with in-flight reads.
    struct StoreFile {
        explicit StoreFile(int f) : fd(f) {}
        ~StoreFile() { ::close(fd); }
        StoreFile(const StoreFile&) = delete;
        StoreFile& operator=(const StoreFile&) = delete;
        int fd;
    };

    // Consecutive numbers [first, last], stored from byte `offset` on.
    struct Segment {
        uint64_t first{0};
        uint64_t last{0};
        off_t    offset{0};
    };

    // What one replayRange() reads from the store.
    struct StoreRun {
        std::shared_ptr<const StoreFile> file;
        uint64_t first{0};
        uint64_t count{0};
        off_t    offset{0};
    };

    struct StoreScan {
        std::vector<Segment> segments;
        off_t    end{0};      // where the next record goes
        size_t   count{0};
        uint64_t newest{0};
    };

    // The entries replayRange() delivers. Caller holds mu_.
    std::vector<Entry> copyRange(uint64_t startSeq, uint16_t count) const {
        if (entries_.empty()) return {};

        // Bound the request to what we can actually answer, expressed as
        // an INCLUSIVE upper sequence so the window never wraps near the
        // top of the 64-bit space. A naive half-open end (back().seq + 1
        // or startSeq + count) wraps to a small value when the operand is
        // at/near UINT64_MAX, which silently replays nothing.
        constexpr uint64_t kMaxSeq = std::numeric_limits<uint64_t>::max();
        uint64_t lastWanted;
        if (count == 0) {
            // "To end of journal" — inclusive of the newest entry, even
            // when that newest sequence is UINT64_MAX itself.
            lastWanted = entries_.back().seq;
        } else {
            // startSeq + (count - 1), clamped so an oversized window at
            // the top of the space saturates instead of wrapping.
            uint64_t span = static_cast<uint64_t>(count) - 1;
            lastWanted = (startSeq > kMaxSeq - span) ? kMaxSeq : startSeq + span;
        }

        std::vector<Entry> range;
        // By binary search: this runs under the lock the publishing thread
        // records through, and a request may cost no more than its answer.
        auto it = std::lower_bound(entries_.begin(), entries_.end(), startSeq,
                                   [](const Entry& e, uint64_t seq) { return e.seq < seq; });
        for (; it != entries_.end() && it->seq <= lastWanted; ++it) range.push_back(*it);
        return range;
    }

    static std::string storeHeader(const std::string& session) {
        std::string h = "itch-store v1 session=" + session + "\n";
        h.resize(MOLD_STORE_HEADER_BYTES, '\0');
        return h;
    }

    // A whole record's sequence and length; false when it is damaged.
    static bool readRecord(const uint8_t* rec, uint64_t& seq, uint16_t& len) {
        uint32_t crc;
        std::memcpy(&crc, rec, sizeof crc);
        seq = readU64BE(rec + 4);
        len = readU16BE(rec + 12);
        return crc == computeCRC32(rec + 4, MOLD_STORE_RECORD_BYTES - 4) && seq != 0 &&
               len <= MOLD_STORE_MAX_PAYLOAD;
    }

    // The store's header is this session's, or the file is new (or its
    // creation was cut short) and gets it.
    static bool checkHeader(int fd, const std::string& session, std::string& what) {
        const std::string want = storeHeader(session);
        char got[MOLD_STORE_HEADER_BYTES];
        errno = 0;
        const ssize_t n = ::pread(fd, got, sizeof got, 0);
        if (n < 0) return (what = "cannot read its header"), false;
        if (n == static_cast<ssize_t>(sizeof got) && want.compare(0, sizeof got, got, sizeof got) == 0)
            return true;
        if (n < static_cast<ssize_t>(sizeof got) && want.compare(0, static_cast<size_t>(n), got,
                                                                 static_cast<size_t>(n)) == 0) {
            if (::pwrite(fd, want.data(), want.size(), 0) == static_cast<ssize_t>(want.size()))
                return true;
            return (what = "cannot write its header"), false;
        }
        errno = 0;
        const std::string text(got, static_cast<size_t>(n));
        const std::string head = "itch-store v1 session=";
        const size_t nl = text.find('\n');
        if (text.compare(0, head.size(), head) != 0 || nl == std::string::npos)
            return (what = "is not a retransmission store"), false;
        const std::string theirs = text.substr(head.size(), nl - head.size());
        if (theirs == session) return (what = "has a corrupt header"), false;
        what = "belongs to session " + theirs + ", not " + session +
               "; remove it together with the sequence file to start a new session";
        return false;
    }

    // Every whole record from the header on, checked; the torn tail cut.
    static bool scanRecords(int fd, const std::string& path, StoreScan& scan, std::string& what) {
        struct stat st{};
        errno = 0;
        if (::fstat(fd, &st) != 0) return (what = "cannot stat"), false;
        const off_t body = static_cast<off_t>(MOLD_STORE_HEADER_BYTES);
        const off_t rec = static_cast<off_t>(MOLD_STORE_RECORD_BYTES);
        const off_t whole = st.st_size > body ? (st.st_size - body) / rec : 0;
        constexpr off_t kChunk = 4096;   // records per read
        std::vector<uint8_t> buf(static_cast<size_t>(kChunk * rec));
        off_t damaged = -1;              // the first damaged record's offset
        for (off_t i = 0; i < whole; i += kChunk) {
            const off_t n = std::min(kChunk, whole - i);
            const off_t at = body + i * rec;
            errno = 0;
            if (::pread(fd, buf.data(), static_cast<size_t>(n * rec), at) != n * rec)
                return (what = "cannot read"), false;
            for (off_t k = 0; k < n; ++k) {
                uint64_t seq = 0;
                uint16_t len = 0;
                if (!readRecord(buf.data() + k * rec, seq, len)) {
                    if (damaged < 0) damaged = at + k * rec;
                    continue;
                }
                errno = 0;
                if (damaged >= 0)
                    return (what = "is corrupt: the record at byte " + std::to_string(damaged) +
                                   " is damaged and whole records follow it"),
                           false;
                if (seq <= scan.newest)
                    return (what = "is corrupt: number " + std::to_string(seq) + " at byte " +
                                   std::to_string(at + k * rec) + " follows " +
                                   std::to_string(scan.newest)),
                           false;
                extend(scan.segments, seq, at + k * rec);
                scan.newest = seq;
                ++scan.count;
            }
        }
        scan.end = damaged >= 0 ? damaged : body + whole * rec;
        if (st.st_size <= scan.end) return true;
        errno = 0;
        if (::ftruncate(fd, scan.end) != 0) return (what = "cannot cut its torn tail"), false;
        obSink().log(obEvent("mold_store_torn_tail", LogSeverity::Warn)
                         .kv("path", path)
                         .kv("bytes_cut", static_cast<long long>(st.st_size - scan.end)));
        return true;
    }

    static void extend(std::vector<Segment>& segments, uint64_t seq, off_t offset) {
        if (!segments.empty() && segments.back().last + 1 == seq) {
            ++segments.back().last;
        } else {
            segments.push_back({seq, seq, offset});
        }
    }

    // Caller holds mu_.
    void bufferForStore(uint64_t seq, const void* payload, uint16_t len) {
        const uint64_t previous = std::max(newest_, bufferedNewest_);
        bufferedNewest_ = std::max(bufferedNewest_, seq);
        if (storeFailed_) return;
        if (len > MOLD_STORE_MAX_PAYLOAD) return failStore("a message longer than a record", 0);
        if (seq <= previous) return failStore("a number out of order", 0);
        uint8_t rec[MOLD_STORE_RECORD_BYTES] = {};
        writeU64BE(rec + 4, seq);
        writeU16BE(rec + 12, len);
        std::memcpy(rec + MOLD_STORE_RECORD_PREFIX, payload, len);
        const uint32_t crc = computeCRC32(rec + 4, sizeof rec - 4);
        std::memcpy(rec, &crc, sizeof crc);
        buffered_.insert(buffered_.end(), rec, rec + sizeof rec);
        if (buffered_.size() >= MOLD_STORE_MAX_BUFFERED * MOLD_STORE_RECORD_BYTES) writeBuffered();
    }

    // Everything buffered, in one write(2); from here readers see those
    // numbers (written or, after a failure, unavailable). Caller holds mu_.
    void writeBuffered() {
        newest_ = std::max(newest_, bufferedNewest_);
        if (buffered_.empty()) return;
        if (storeFailed_) return buffered_.clear();
        const ssize_t n = ::pwrite(store_->fd, buffered_.data(), buffered_.size(), storeEnd_);
        ++storeWrites_;
        if (n != static_cast<ssize_t>(buffered_.size())) {
            const int err = n < 0 ? errno : ENOSPC;
            buffered_.clear();
            // A part-written record left in place would sit in front of the
            // next store's records: a corrupt file, not a torn tail.
            const bool cut = n <= 0 || ::ftruncate(store_->fd, storeEnd_) == 0;
            return failStore(cut ? "cannot write" : "cannot write, or cut the part written", err);
        }
        for (size_t at = 0; at < buffered_.size(); at += MOLD_STORE_RECORD_BYTES) {
            extend(segments_, readU64BE(buffered_.data() + at + 4), storeEnd_ + static_cast<off_t>(at));
            ++stored_;
        }
        storeEnd_ += static_cast<off_t>(buffered_.size());
        buffered_.clear();
    }

    // Caller holds mu_.
    void failStore(const char* what, int err) {
        storeFailed_ = true;
        obSink().log(obEvent("mold_store_failed", LogSeverity::Error)
                         .kv("path", storePath_)
                         .kv("reason", what)
                         .kv("errno", err ? std::strerror(err) : "")
                         .kv("unavailable_from", static_cast<unsigned long long>(newest_)));
    }

    // The run holding `seq`, or nullptr. Caller holds mu_.
    const Segment* segmentHolding(uint64_t seq) const {
        auto it = std::upper_bound(segments_.begin(), segments_.end(), seq,
                                   [](uint64_t v, const Segment& s) { return v < s.first; });
        if (it == segments_.begin()) return nullptr;
        --it;
        return seq <= it->last ? &*it : nullptr;
    }

    // One run of consecutive held numbers for [startSeq, startSeq + count):
    // from startSeq when it is held, else the run that ends the range.
    // Caller holds mu_.
    StoreRun storeRun(uint64_t startSeq, uint16_t count) const {
        if (segments_.empty()) return {};
        constexpr uint64_t kMaxSeq = std::numeric_limits<uint64_t>::max();
        const uint64_t span = (count == 0 ? std::numeric_limits<uint16_t>::max() : count) - 1u;
        const uint64_t top = startSeq > kMaxSeq - span ? kMaxSeq : startSeq + span;
        const Segment* s = segmentHolding(startSeq);
        uint64_t first = startSeq;
        uint64_t last = 0;
        if (s) {
            last = std::min(top, s->last);
        } else {
            last = std::min(top, segments_.back().last);
            s = last >= startSeq ? segmentHolding(last) : nullptr;
            if (!s) return {};
            first = s->first;   // above startSeq, which is not held
        }
        const off_t offset = s->offset + static_cast<off_t>((first - s->first) * MOLD_STORE_RECORD_BYTES);
        return {store_, first, last - first + 1, offset};
    }

    // At most 65535 records (4 MB) in one pread; the services ask for far
    // fewer (ITCH_RETRANSMIT_MAX_REPLAY).
    size_t replayFromStore(const StoreRun& run,
                           const std::function<void(uint64_t, const uint8_t*, size_t)>& cb) const {
        std::vector<uint8_t> buf(static_cast<size_t>(run.count) * MOLD_STORE_RECORD_BYTES);
        const ssize_t got = ::pread(run.file->fd, buf.data(), buf.size(), run.offset);
        const size_t whole = got > 0 ? static_cast<size_t>(got) / MOLD_STORE_RECORD_BYTES : 0;
        for (size_t i = 0; i < whole; ++i) {
            const uint8_t* rec = buf.data() + i * MOLD_STORE_RECORD_BYTES;
            uint64_t seq = 0;
            uint16_t len = 0;
            if (!readRecord(rec, seq, len) || seq != run.first + i) {
                // Changed under us since it was checked: never send it.
                obSink().log(obEvent("mold_store_record_damaged", LogSeverity::Error)
                                 .kv("expected", static_cast<unsigned long long>(run.first + i)));
                return i;
            }
            cb(seq, rec + MOLD_STORE_RECORD_PREFIX, len);
        }
        return whole;
    }

    mutable std::mutex     mu_;
    std::deque<Entry>      entries_;
    size_t                 maxEntries_;

    // The store; all empty when there is none.
    std::shared_ptr<const StoreFile> store_;
    std::string            storePath_;
    std::vector<Segment>   segments_;
    off_t                  storeEnd_{0};
    size_t                 stored_{0};
    uint64_t               newest_{0};      // the newest number written (or unwritable), held or not
    std::vector<uint8_t>   buffered_;       // records not yet written: pending numbers
    uint64_t               bufferedNewest_{0};
    uint64_t               storeWrites_{0};
    bool                   storeFailed_{false};
};

}  // namespace OrderMatcher
