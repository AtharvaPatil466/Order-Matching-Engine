#pragma once
// Replace a small file so that a crash at any step leaves the old contents or
// the new, whole: a temporary file beside it, synced, renamed over it, and the
// directory synced (the rename is a change to the directory). For files whose
// one value must never go back: the ITCH sequence (ItchVenueFeed), the node's
// term (TermStore). One writer per file.

#include "Journal.h"   // Journal::syncDirOf

#include <cerrno>
#include <cstdio>
#include <string>
#include <string_view>

#include <fcntl.h>
#include <unistd.h>

namespace OrderMatcher {

// Returns null once `contents` is durable at `path`, else what failed, with
// errno set. After a failed directory sync the new contents are in place but a
// power cut may bring the old ones back.
inline const char* replaceFileDurably(const std::string& path, std::string_view contents) {
    // As Journal does: macOS fsync stops at the drive cache, F_FULLFSYNC is
    // the barrier (a filesystem that refuses it still gets fsync).
    const auto syncFd = [](int fd) {
#ifdef __APPLE__
        return ::fcntl(fd, F_FULLFSYNC) == 0 || ::fsync(fd) == 0;
#else
        return ::fsync(fd) == 0;
#endif
    };
    const std::string tmp = path + ".tmp";
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return "cannot create the temporary file";
    const bool written =
        ::write(fd, contents.data(), contents.size()) == static_cast<ssize_t>(contents.size()) &&
        syncFd(fd);
    const int err = errno;
    ::close(fd);
    errno = err;
    if (!written) return "cannot write";
    if (std::rename(tmp.c_str(), path.c_str()) != 0) return "cannot rename into place";
    if (!Journal::syncDirOf(path)) return "cannot sync its directory";
    return nullptr;
}

}  // namespace OrderMatcher
