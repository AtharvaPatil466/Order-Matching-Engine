#pragma once
// JournalTail — reads a live journal's records by log index, from its file, on
// a thread that is not the writer's and with no lock of the writer's.
//
// The writer appends to the file and a checkpoint renames another one over it,
// so a read trusts nothing it has not checked: every record must pass its CRC
// and carry the index asked for, and a read that fails starts once more from
// the path. The caller asks only for records through Journal::durableIndex():
// one past it may be cut out again.

#include "Journal.h"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include <sys/stat.h>
#include <unistd.h>

namespace OrderMatcher {

class JournalTail {
public:
    enum class Got : uint8_t {
        Ok,
        Behind,      // a checkpoint dropped it: covered() is where the file starts
        Unreadable   // `err` says why
    };

    explicit JournalTail(std::string path) : path_(std::move(path)) {}
    ~JournalTail() { close(); }
    JournalTail(const JournalTail&) = delete;
    JournalTail& operator=(const JournalTail&) = delete;

    // Up to `max` records from index `from`, at least one, none past `through`.
    Got read(uint64_t from, uint64_t through, size_t max, std::vector<JournalEntry>& out,
             std::string& err) {
        for (int attempt = 0; attempt < 2; ++attempt) {
            if (!ensureOpen(err)) return Got::Unreadable;
            if (from <= covered_.index) return Got::Behind;
            if (readHere(from, std::min<uint64_t>(max, through - from + 1), out)) return Got::Ok;
            close();   // replaced or emptied under us, perhaps: once more
        }
        err = "journal " + path_ + ": record " + std::to_string(from) +
              " is missing or damaged, and it was durable";
        return Got::Unreadable;
    }

    // The term of the record at `index`, and what it says (Journal::
    // recordDigest); 0 for the one a checkpoint covers, which is gone.
    Got at(uint64_t index, uint64_t& term, uint32_t& digest, std::string& err) {
        digest = 0;
        term = 0;
        const bool opened = ensureOpen(err);
        if (!opened && !(empty_ && index == 0)) return Got::Unreadable;
        if (index < covered_.index) return Got::Behind;
        if (index == covered_.index) {
            term = covered_.term;
            return Got::Ok;
        }
        std::vector<JournalEntry> one;
        const Got got = read(index, index, 1, one, err);
        if (got != Got::Ok) return got;
        term = one.front().term;
        digest = Journal::recordDigest(one.front());
        return Got::Ok;
    }

    // Where the open file's checkpoint left off.
    LogPosition covered() const { return covered_; }

    // How many bytes of the open file hold its checkpoint and the records through
    // `index`, which are durable; 0 when they are not there, `err` saying why.
    // They never change: records are added after them, and a checkpoint or a cut
    // makes another file. Read them with file().
    uint64_t bytesThrough(uint64_t index, std::string& err) {
        if (!ensureOpen(err)) return 0;
        struct stat st{};
        if (::fstat(::fileno(file_), &st) == 0 && index >= covered_.index) {
            const uint64_t held = (static_cast<uint64_t>(st.st_size) - sizeof(JournalFileHeader)) /
                                  sizeof(JournalEntry);
            const bool any = firstLogRecord_ != kUnknown || findFirstLogRecord(::fileno(file_));
            const uint64_t want = (any ? firstLogRecord_ : held) + (index - covered_.index);
            if (want <= held) return static_cast<uint64_t>(offsetOf(want));
        }
        err = "journal " + path_ + " does not hold record " + std::to_string(index);
        return 0;
    }
    int file() const { return file_ ? ::fileno(file_) : -1; }

    // Let go of a file a checkpoint has replaced: held open, it keeps its disk.
    void dropIfReplaced() {
        struct stat mine{}, now{};
        if (file_ && ::fstat(::fileno(file_), &mine) == 0 && ::stat(path_.c_str(), &now) == 0 &&
            (mine.st_ino != now.st_ino || mine.st_dev != now.st_dev))
            close();
    }

    void close() {
        if (file_) std::fclose(file_);
        file_ = nullptr;
        covered_ = {};
        firstLogRecord_ = kUnknown;
    }

private:
    static constexpr uint64_t kUnknown = UINT64_MAX;

    bool ensureOpen(std::string& err) {
        if (file_) return true;
        empty_ = false;
        file_ = std::fopen(path_.c_str(), "rb");
        if (!file_) {
            empty_ = errno == ENOENT;
            err = "journal " + path_ + ": cannot open: " + std::strerror(errno);
            return false;
        }
        const Journal::Framing f = Journal::framingOf(file_);
        struct stat st{};
        if (::fstat(::fileno(file_), &st) == 0 && st.st_size == 0) {
            empty_ = true;
            err = "journal " + path_ + " holds nothing yet";
        } else if (f.isV3) {
            err = "journal " + path_ + " is in a format before v4, whose records have no term; "
                  "a checkpoint rewrites it";
        } else if (!f.headerValid || f.header.formatVersion != JOURNAL_FORMAT_CURRENT) {
            err = "journal " + path_ + ": its header is damaged or of a newer format";
        } else {
            covered_ = f.covered();
            return true;
        }
        std::fclose(file_);
        file_ = nullptr;
        return false;
    }

    static off_t offsetOf(uint64_t record) {
        return static_cast<off_t>(sizeof(JournalFileHeader) + record * sizeof(JournalEntry));
    }

    bool readHere(uint64_t from, uint64_t want, std::vector<JournalEntry>& out) {
        out.clear();
        const int fd = ::fileno(file_);
        if (firstLogRecord_ == kUnknown && !findFirstLogRecord(fd)) return false;
        raw_.resize(static_cast<size_t>(want) * sizeof(JournalEntry));
        const ssize_t n = ::pread(fd, raw_.data(), raw_.size(),
                                  offsetOf(firstLogRecord_ + (from - covered_.index - 1)));
        const size_t whole = n > 0 ? static_cast<size_t>(n) / sizeof(JournalEntry) : 0;
        for (size_t i = 0; i < whole; ++i) {
            JournalEntry e{};
            if (!Journal::decodeRecord(raw_.data() + i * sizeof(JournalEntry), false, e) ||
                e.logIndex != from + i)
                break;
            out.push_back(e);
        }
        return !out.empty();
    }

    // The checkpoint's own records, whose index is 0, come first, and nothing
    // in the file says how many there are.
    bool findFirstLogRecord(int fd) {
        struct stat st{};
        if (::fstat(fd, &st) != 0 || st.st_size < offsetOf(1)) return false;
        const uint64_t records =
            (static_cast<uint64_t>(st.st_size) - sizeof(JournalFileHeader)) / sizeof(JournalEntry);
        uint64_t lo = 0, hi = records;
        while (lo < hi) {
            const uint64_t mid = lo + (hi - lo) / 2;
            uint64_t index = 0;
            if (::pread(fd, &index, sizeof index,
                        offsetOf(mid) + static_cast<off_t>(offsetof(JournalEntry, logIndex))) !=
                static_cast<ssize_t>(sizeof index))
                return false;
            if (index == 0) lo = mid + 1;
            else hi = mid;
        }
        if (lo == records) return false;
        firstLogRecord_ = lo;
        return true;
    }

    std::string       path_;
    FILE*             file_{nullptr};
    LogPosition       covered_{};
    uint64_t          firstLogRecord_{kUnknown};   // its position among the file's records
    bool              empty_{false};               // the last open found no file, or nothing in it
    std::vector<char> raw_;
};

}  // namespace OrderMatcher
