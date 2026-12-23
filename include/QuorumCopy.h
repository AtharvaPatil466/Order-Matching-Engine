#pragma once
// QuorumCopy — the primary's files, sent to a replica that lacks records the
// primary has no more, because a checkpoint dropped them (docs/
// HighAvailability.md 5.5). It was down for that long, or its disk is new.
//
// What is sent is a prefix of the primary's journal file, from its checkpoint to
// a committed record, and then its report store, whose missing part nobody could
// make again without the dropped records. Both files only grow, and a checkpoint
// replaces the journal by another file, so they are read while the primary
// writes, without a lock of its.
//
// The replica writes them beside its own, syncs and checks them, and puts them
// in place by two renames: the store first, since a store ahead of its journal
// is what following allows for (ReportRebuild.h), the other way round is not.
// Its books cannot be exchanged under it, so the process ends there (exit code
// 75, like a deposed primary's) and starts as a replica with the new files. Its
// term file stays: it says whom the node voted for.
// ponytail: always whole files, from the first byte after a broken connection;
// send only the store's end if stores grow past what a link copies in minutes.

#include "Journal.h"
#include "JournalTail.h"
#include "ReplicationWire.h"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace OrderMatcher {

// The primary's end.
class CopySource {
public:
    // `committed` is a commit index. `storePath`: "" on a witness.
    static std::optional<CopySource> open(const std::string& journalPath, const std::string& storePath,
                                          uint64_t term, uint64_t committed, std::string& err) {
        CopySource s(journalPath);
        uint32_t digest = 0;
        repl::CopyBegin& b = s.begin_;
        b.term = term;
        if (s.journal_->at(0, b.covered.term, digest, err) == JournalTail::Got::Unreadable) return std::nullopt;
        b.covered = s.journal_->covered();
        b.through.index = std::max(committed, b.covered.index);   // a checkpoint covers what is committed
        if (s.journal_->at(b.through.index, b.through.term, digest, err) != JournalTail::Got::Ok)
            return std::nullopt;
        b.journalBytes = s.journal_->bytesThrough(b.through.index, err);
        if (b.journalBytes == 0) return std::nullopt;
        if (storePath.empty()) return s;
        // After the journal is open: the store then has every report of what the
        // journal's checkpoint dropped (the checkpoint gate, MatchingEngine.h).
        struct stat st{};
        s.store_ = ::open(storePath.c_str(), O_RDONLY | O_CLOEXEC);
        if (s.store_ < 0 || ::fstat(s.store_, &st) != 0) {
            err = "report store " + storePath + ": " + std::strerror(errno);
            return std::nullopt;
        }
        b.storeBytes = static_cast<uint64_t>(st.st_size);
        return s;
    }
    CopySource(CopySource&& o) noexcept
        : journal_(std::move(o.journal_)), store_(std::exchange(o.store_, -1)), begin_(o.begin_), sent_(o.sent_) {}
    CopySource& operator=(CopySource&&) = delete;
    ~CopySource() {
        if (store_ >= 0) ::close(store_);
    }

    const repl::CopyBegin& begin() const { return begin_; }
    bool done() const { return sent_ == total(); }
    uint64_t total() const {
        return begin_.journalBytes + (store_ >= 0 ? begin_.storeBytes : 0);
    }
    // The next CopyData. Empty when a file does not read back, `err` saying why.
    std::vector<uint8_t> next(std::string& err) {
        const bool journal = sent_ < begin_.journalBytes;
        const uint64_t at = journal ? sent_ : sent_ - begin_.journalBytes;
        const uint64_t left = (journal ? begin_.journalBytes : begin_.storeBytes) - at;
        const size_t want = static_cast<size_t>(std::min<uint64_t>(left, repl::kMaxCopyBytes));
        auto f = repl::newFrame(repl::FrameType::CopyData, want);
        const ssize_t n = ::pread(journal ? journal_->file() : store_, f.data() + repl::kFrameHeaderBytes,
                                  want, static_cast<off_t>(at));
        if (n != static_cast<ssize_t>(want)) {
            err = std::string("reading the ") + (journal ? "journal" : "report store") + " to copy it: " +
                  (n < 0 ? std::strerror(errno) : "it ends early");
            return {};
        }
        repl::sealFrame(f);
        sent_ += want;
        return f;
    }

private:
    explicit CopySource(const std::string& path) : journal_(std::make_unique<JournalTail>(path)) {}
    std::unique_ptr<JournalTail> journal_;   // holds the file open, also once it is replaced
    int             store_{-1};
    repl::CopyBegin begin_;
    uint64_t        sent_{0};
};

// The replica's end.
class CopyTarget {
public:
    // `storePath`: "" on a witness, which keeps no reports and stops after the journal.
    CopyTarget(std::string journalPath, std::string storePath, const repl::CopyBegin& begin)
        : journal_(std::move(journalPath)), store_(std::move(storePath)), begin_(begin) {}
    ~CopyTarget() {
        if (fd_ >= 0) ::close(fd_);
        discard(journal_, store_);
    }
    CopyTarget(const CopyTarget&) = delete;
    CopyTarget& operator=(const CopyTarget&) = delete;

    // What a copy that was cut short left behind.
    static void discard(const std::string& journalPath, const std::string& storePath) {
        ::unlink(copyOf(journalPath).c_str());
        if (!storePath.empty()) ::unlink(copyOf(storePath).c_str());
    }

    const repl::CopyBegin& begin() const { return begin_; }
    uint64_t received() const { return got_; }
    bool whole() const { return got_ == total(); }

    bool write(const std::vector<uint8_t>& bytes, std::string& err) {
        size_t at = 0;
        while (at < bytes.size() && !whole()) {
            const bool journal = got_ < begin_.journalBytes;
            const uint64_t end = journal ? begin_.journalBytes : total();
            const size_t n = static_cast<size_t>(std::min<uint64_t>(bytes.size() - at, end - got_));
            if (fd_ < 0 && !open(copyOf(journal ? journal_ : store_), err)) return false;
            const ssize_t w = ::write(fd_, bytes.data() + at, n);
            if (w < 0 && errno == EINTR) continue;
            if (w <= 0) return failed(w < 0 ? errno : ENOSPC, err);
            got_ += static_cast<uint64_t>(w);
            at += static_cast<size_t>(w);
            if (got_ == end && !close(err)) return false;
        }
        if (at == bytes.size()) return true;
        err = "it sent more than it said it would";
        return false;
    }

    // Is this the journal it was said to be? Reads it whole.
    bool check(std::string& err) const {
        Journal copy(copyOf(journal_));
        const LogPosition last = copy.lastPosition();
        if (!copy.recoveryFailed() && copy.formatVersion() == JOURNAL_FORMAT_CURRENT &&
            last.index == begin_.through.index && last.term == begin_.through.term)
            return true;
        err = "the copied journal is not whole: it ends at record " + std::to_string(last.index) +
              ", not " + std::to_string(begin_.through.index);
        return false;
    }

    // The node must write neither file from here on.
    bool install(std::string& err) {
        for (const std::string* path : {&store_, &journal_}) {
            if (path->empty()) continue;
            if (::rename(copyOf(*path).c_str(), path->c_str()) != 0 || !Journal::syncDirOf(*path)) {
                err = "putting the copy of " + *path + " in place: " + std::strerror(errno);
                return false;
            }
        }
        return true;
    }

private:
    static std::string copyOf(const std::string& path) { return path + ".copy"; }
    uint64_t total() const { return begin_.journalBytes + (store_.empty() ? 0 : begin_.storeBytes); }
    bool open(const std::string& path, std::string& err) {
        fd_ = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        return fd_ >= 0 || failed(errno, err);
    }
    bool close(std::string& err) {
        if (!Journal::syncFd(fd_)) return failed(errno, err);
        ::close(std::exchange(fd_, -1));
        return true;
    }
    static bool failed(int why, std::string& err) {
        err = std::string("writing the copy: ") + std::strerror(why);
        return false;
    }

    std::string     journal_, store_;
    repl::CopyBegin begin_;
    uint64_t        got_{0};
    int             fd_{-1};
};

}  // namespace OrderMatcher
