#pragma once
// How a thread that waits on sockets is told to stop.

#include <atomic>
#include <cerrno>
#include <chrono>

#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace OrderMatcher {

// A pipe that ends every poll() once raise() is called.
class StopSignal {
public:
    ~StopSignal() { closeAll(); }
    bool open() {
        closeAll();
        stopped_.store(false);
        return ::pipe(fds_) == 0;
    }
    void raise() {
        stopped_.store(true);
        const char c = 0;
        while (fds_[1] >= 0 && ::write(fds_[1], &c, 1) < 0 && errno == EINTR) {}
    }
    bool raised() const { return stopped_.load(); }
    int  fd() const { return fds_[0]; }
    // True once raised, within `d`.
    bool waitFor(std::chrono::milliseconds d) const {
        pollfd p{fds_[0], POLLIN, 0};
        ::poll(&p, 1, static_cast<int>(d.count()));
        return raised();
    }
    // The next connection to `listenFd`, blocking as a new socket is, or -1:
    // raised, or accept() failed. Closing the listener under a blocked accept()
    // instead wakes it on some systems and is promised by none.
    int accept(int listenFd, sockaddr* peer = nullptr, socklen_t* len = nullptr) const {
        ::fcntl(listenFd, F_SETFL, ::fcntl(listenFd, F_GETFL) | O_NONBLOCK);
        pollfd p[2] = {{listenFd, POLLIN, 0}, {fds_[0], POLLIN, 0}};
        ::poll(p, 2, -1);
        if (raised()) return -1;
        const int fd = ::accept(listenFd, peer, len);
        if (fd >= 0) ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL) & ~O_NONBLOCK);   // macOS inherits it
        else if (errno == EMFILE || errno == ENFILE) waitFor(std::chrono::milliseconds(100));   // no spin
        return fd;
    }

private:
    void closeAll() {
        for (int& fd : fds_) {
            if (fd >= 0) ::close(fd);
            fd = -1;
        }
    }
    int fds_[2] = {-1, -1};
    std::atomic<bool> stopped_{false};
};

}  // namespace OrderMatcher
