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
// The file is one line, "ob-term v1 term=N crc=XXXXXXXX", replaced whole
// (DurableFile.h), so a crash at any step leaves the old term or the new one.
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
        const int fd = ::open(path_.c_str(), O_RDONLY);
        if (fd < 0 && errno == ENOENT) return true;
        if (fd < 0) return fail(error, "cannot open", errno);
        char buf[128];
        const ssize_t n = ::read(fd, buf, sizeof buf);
        const int err = errno;
        ::close(fd);
        if (n < 0) return fail(error, "cannot read", err);
        const std::string text(buf, static_cast<size_t>(n));
        // Only a line this class would write is accepted, to the byte.
        unsigned long long term = 0;
        if (std::sscanf(text.c_str(), "ob-term v1 term=%20llu", &term) != 1 || term == 0 ||
            line(term) != text)
            return fail(error, "is damaged or is not a term file", 0);
        term_ = term;
        return true;
    }

    // The durable term; 0 before the first.
    uint64_t term() const { return term_; }

    // Makes `term` the node's. It may be used once this returns true. False for
    // a lower term, or when it could not be made durable: term() is then
    // unchanged, and the file holds the old term or the new, never a lower one.
    bool advanceTo(uint64_t term, std::string& error) {
        if (term == term_ && term != 0) return true;
        if (term < term_ || term == 0)
            return fail(error, ("holds term " + std::to_string(term_) + "; it cannot go to " +
                                std::to_string(term)).c_str(), 0);
        if (const char* what = replaceFileDurably(path_, line(term)))
            return fail(error, what, errno);
        term_ = term;
        return true;
    }

    const std::string& path() const { return path_; }

private:
    static std::string line(uint64_t term) {
        const std::string body = "ob-term v1 term=" + std::to_string(term);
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
};

}  // namespace OrderMatcher
