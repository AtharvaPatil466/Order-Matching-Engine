#pragma once
// TermStore — the node's term, durable (docs/HighAvailability.md 5.3).
//
// The term counts primaries: each one writes its records under a term higher
// than any before it, and a node refuses records of a lower one. That fences a
// deposed primary only if a node never goes back: a term is used only once it
// is durable, a restart reads it back, and it is never worked out from the
// journal, which may hold no record of the newest term. A single node runs at
// term 1 for ever; what raises it is a promotion (phase 1).
//
// With a quorum (phase 2) the file also says whom this node voted for in that
// term, in the same write: a vote is durable before it is answered, and a node
// that restarts neither votes again in the term nor forgets whom it chose.
//
// The file is one line, "ob-term v1 term=N crc=XXXXXXXX", or with a vote
// "ob-term v2 term=N vote=ID crc=XXXXXXXX", replaced whole (DurableFile.h), so
// a crash at any step leaves the old term or the new one. A phase 1 build
// refuses a v2 file. A term without a vote says only that none is known: a
// phase 1 promotion wrote its term so, and that node was the primary of it.
// The CRC is there because a damaged digit would read as a lower term. A file
// that cannot be read or does not check makes load() fail: the caller must not
// start. One process per file; not thread-safe.

#include "DurableFile.h"
#include "Journal.h"   // computeCRC32

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>

#include <fcntl.h>
#include <unistd.h>

namespace OrderMatcher {

class TermStore {
public:
    explicit TermStore(std::string path) : path_(std::move(path)) {}

    // Reads the file. True with term() 0 when there is none: a node that has
    // never had a term. False, `error` naming the file, when there is one that
    // cannot be trusted.
    bool load(std::string& error) {
        term_ = 0;
        votedFor_.clear();
        const int fd = ::open(path_.c_str(), O_RDONLY);
        if (fd < 0 && errno == ENOENT) return true;
        if (fd < 0) return fail(error, "cannot open", errno);
        char buf[256];
        const ssize_t n = ::read(fd, buf, sizeof buf);
        const int err = errno;
        ::close(fd);
        if (n < 0) return fail(error, "cannot read", err);
        const std::string text(buf, static_cast<size_t>(n));
        // Only a line this class would write is accepted, to the byte.
        unsigned long long term = 0;
        int version = 0;
        std::string vote;
        if (std::sscanf(text.c_str(), "ob-term v%1d term=%20llu", &version, &term) == 2 &&
            version == 2) {
            const size_t from = text.find(" vote="), to = text.rfind(" crc=");
            if (from != std::string::npos && to != std::string::npos && from + 6 < to)
                vote = text.substr(from + 6, to - from - 6);
        }
        if (term == 0 || line(term, vote) != text)
            return fail(error, "is damaged or is not a term file", 0);
        term_ = term;
        votedFor_ = vote;
        return true;
    }

    // The durable term; 0 before the first.
    uint64_t term() const { return term_; }
    // The node this one voted for in term(); "" when no vote is known.
    const std::string& votedFor() const { return votedFor_; }

    // Makes `term` the node's. It may be used once this returns true. False for
    // a lower term, or when it could not be made durable: term() is then
    // unchanged, and the file holds the old term or the new, never a lower one.
    // `vote`: for whom this node votes in it, printable and at most 64 bytes.
    // Durable with the term or not at all. False for a vote in a term it
    // already holds, other than the one it gave.
    bool advanceTo(uint64_t term, std::string& error, const std::string& vote = {}) {
        if (term == term_ && term != 0 && (vote.empty() || vote == votedFor_)) return true;
        if (term == term_ && term != 0)
            return fail(error, ("holds term " + std::to_string(term_) + ", in which this node's vote " +
                                (votedFor_.empty() ? "is not known" : "went to " + votedFor_)).c_str(), 0);
        if (term < term_ || term == 0)
            return fail(error, ("holds term " + std::to_string(term_) + "; it cannot go to " +
                                std::to_string(term)).c_str(), 0);
        if (const char* what = replaceFileDurably(path_, line(term, vote)))
            return fail(error, what, errno);
        term_ = term;
        votedFor_ = vote;
        return true;
    }

    // The vote in the term held, which has none on record. The caller must know
    // that none was given: a file without a vote does not say so.
    bool recordVote(const std::string& vote, std::string& error) {
        if (term_ == 0 || vote.empty() || !votedFor_.empty())
            return fail(error, "takes one vote in the term it holds", 0);
        if (const char* what = replaceFileDurably(path_, line(term_, vote)))
            return fail(error, what, errno);
        votedFor_ = vote;
        return true;
    }

    const std::string& path() const { return path_; }

private:
    static std::string line(uint64_t term, const std::string& vote) {
        const std::string body = (vote.empty() ? "ob-term v1 term=" : "ob-term v2 term=") +
                                 std::to_string(term) + (vote.empty() ? "" : " vote=" + vote);
        char crc[16];
        std::snprintf(crc, sizeof crc, " crc=%08x\n", computeCRC32(body.data(), body.size()));
        return body + crc;
    }

    bool fail(std::string& error, const char* what, int err) const {
        error = "term file " + path_ + ": " + what;
        if (err != 0) error += std::string(": ") + std::strerror(err);
        return false;
    }

    std::string path_;
    uint64_t    term_{0};
    std::string votedFor_;
};

}  // namespace OrderMatcher
