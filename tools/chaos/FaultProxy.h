#pragma once

// A TCP proxy on loopback for one replication link of the chaos suite, with a
// fault for each direction. TCP itself never reorders or loses a byte, so
// neither does this:
//   Pass    forward, after `delayMs` plus up to `jitterMs`
//   Hold    read nothing and forward nothing, what is queued included: a network
//           that loses every packet, as an open connection sees it. Goes on
//           where it stopped.
//   Drop    read and discard. The stream has a hole then, so the connection is
//           closed when the fault ends, as a peer that lost bytes must be.
// cut() closes every connection and refuses new ones until heal().
//
// Once a set*() call returns, no byte read before it is forwarded after it
// unless the new mode forwards it: the harness's "cut off from here on" is exact.

#include "../soak/SoakProcess.h"

#include <deque>
#include <mutex>
#include <random>

namespace chaos {

enum class Flow : uint8_t { Pass, Hold, Drop };
struct Shape { Flow flow{Flow::Pass}; int delayMs{0}, jitterMs{0}; };

class FaultProxy {
public:
    ~FaultProxy() {
        stop_ = true;
        if (th_.joinable()) th_.join();
        for (auto& c : conns_) c->close();
        if (listen_ >= 0) ::close(listen_);
    }

    bool start(uint16_t port, uint16_t target, uint64_t seed, std::string& err) {
        target_ = target;
        rng_.seed(seed);
        listen_ = ::socket(AF_INET, SOCK_STREAM, 0);
        ::fcntl(listen_, F_SETFD, FD_CLOEXEC);
        ::fcntl(listen_, F_SETFL, O_NONBLOCK);
        int one = 1;
        ::setsockopt(listen_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(port);
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (::bind(listen_, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 || ::listen(listen_, 16) != 0) {
            err = "proxy port " + std::to_string(port) + ": " + std::strerror(errno);
            return false;
        }
        th_ = std::thread([this] {
            while (!stop_) step();
        });
        return true;
    }

    // `fromDialer`: the direction from the node that dialled this proxy.
    void set(bool fromDialer, Shape s) {
        std::lock_guard<std::mutex> l(m_);
        Shape& now = shape_[fromDialer ? 0 : 1];
        if (now.flow == Flow::Drop && s.flow != Flow::Drop)
            for (auto& c : conns_)
                if (c->dir[fromDialer ? 0 : 1].holed) c->close();
        now = s;
    }
    void cut() {
        std::lock_guard<std::mutex> l(m_);
        cut_ = true;
        for (auto& c : conns_) c->close();
    }
    void heal() {
        set(true, {});
        set(false, {});
        std::lock_guard<std::mutex> l(m_);
        cut_ = false;
    }
    uint64_t forwarded() const { return forwarded_; }

private:
    struct Direction {   // [0] dialer to target, [1] back
        std::deque<std::pair<double, std::string>> queue;   // due, bytes
        size_t queued{0};
        bool holed{false}, ended{false};
    };
    struct Connection {
        int fd[2]{-1, -1};   // the dialer's, the target's
        Direction dir[2];
        bool open() const { return fd[0] >= 0; }
        void close() {
            for (int& f : fd) {
                if (f >= 0) ::close(f);
                f = -1;
            }
        }
    };
    static constexpr size_t kMaxQueued = 1 << 20;

    void step() {
        std::vector<pollfd> polls;
        {
            std::lock_guard<std::mutex> l(m_);
            conns_.erase(std::remove_if(conns_.begin(), conns_.end(), [](auto& c) { return !c->open(); }),
                         conns_.end());
            polls.push_back({listen_, POLLIN, 0});
            for (auto& c : conns_)
                for (int d = 0; d < 2; ++d)
                    if (reads(*c, d)) polls.push_back({c->fd[d], POLLIN, 0});
        }
        ::poll(polls.data(), nfds_t(polls.size()), 1);
        std::lock_guard<std::mutex> l(m_);
        accept();
        for (auto& c : conns_)
            for (int d = 0; d < 2 && c->open(); ++d) {
                if (reads(*c, d)) receive(*c, d);
                if (c->open()) forward(*c, d);
            }
    }

    bool reads(const Connection& c, int d) const {
        return shape_[d].flow != Flow::Hold && !c.dir[d].ended && c.dir[d].queued < kMaxQueued;
    }

    void accept() {
        const int fd = ::accept(listen_, nullptr, nullptr);
        if (fd < 0) return;
        const int up = cut_ ? -1 : soak::dialLoopback(target_, 1);
        if (up < 0) {
            ::close(fd);
            return;
        }
        int one = 1;
        ::fcntl(fd, F_SETFD, FD_CLOEXEC);
        ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
#ifdef SO_NOSIGPIPE
        ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
        for (const int f : {fd, up}) ::fcntl(f, F_SETFL, O_NONBLOCK);
        auto c = std::make_unique<Connection>();
        c->fd[0] = fd;
        c->fd[1] = up;
        conns_.push_back(std::move(c));
    }

    void receive(Connection& c, int d) {
        char buf[65536];
        const ssize_t n = ::recv(c.fd[d], buf, sizeof buf, 0);
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return;
        Direction& q = c.dir[d];
        if (n <= 0) {
            q.ended = true;   // what is queued still goes out, then the connection
            return;
        }
        if (shape_[d].flow == Flow::Drop || q.holed) {
            q.holed = true;
            return;
        }
        const int jitter = shape_[d].jitterMs > 0
                               ? std::uniform_int_distribution<int>(0, shape_[d].jitterMs)(rng_) : 0;
        double due = soak::monoSec() + (shape_[d].delayMs + jitter) / 1000.0;
        if (!q.queue.empty()) due = std::max(due, q.queue.back().first);   // in order
        q.queue.emplace_back(due, std::string(buf, size_t(n)));
        q.queued += size_t(n);
    }

    void forward(Connection& c, int d) {
        Direction& q = c.dir[d];
        if (shape_[d].flow == Flow::Hold) return;
        if (shape_[d].flow == Flow::Drop) {
            q.holed = q.holed || !q.queue.empty();
            q.queue.clear();
            q.queued = 0;
        }
        const double now = soak::monoSec();
        while (!q.queue.empty() && q.queue.front().first <= now) {
            std::string& bytes = q.queue.front().second;
            const ssize_t n = ::send(c.fd[1 - d], bytes.data(), bytes.size(), MSG_NOSIGNAL);
            if (n < 0) {
                if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) c.close();
                return;
            }
            forwarded_ += uint64_t(n);
            q.queued -= size_t(n);
            if (size_t(n) < bytes.size()) {
                bytes.erase(0, size_t(n));
                return;
            }
            q.queue.pop_front();
        }
        if (q.ended && q.queue.empty()) c.close();
    }

    uint16_t target_{0};
    int listen_{-1};
    std::atomic<bool> stop_{false};
    std::atomic<uint64_t> forwarded_{0};
    std::thread th_;
    std::mutex m_;   // everything below
    Shape shape_[2];
    bool cut_{false};
    std::vector<std::unique_ptr<Connection>> conns_;
    std::mt19937_64 rng_;
};

// Bytes through a real socket pair in each mode; empty when all is well.
inline std::string proxySelfTest(uint16_t port) {
    using soak::sleepSec;
    std::string bad, err;
    const int server = ::socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    ::setsockopt(server, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::bind(server, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 || ::listen(server, 4) != 0)
        return "cannot listen on " + std::to_string(port) + "\n";
    FaultProxy proxy;
    if (!proxy.start(uint16_t(port + 1), port, 1, err)) return err + "\n";
    int near = -1, far = -1;
    const auto redial = [&] {
        if (near >= 0) ::close(near);
        if (far >= 0) ::close(far);
        near = soak::dialLoopback(uint16_t(port + 1), 1);
        far = ::accept(server, nullptr, nullptr);
        ::fcntl(far, F_SETFL, O_NONBLOCK);
    };
    // What arrives at `fd` within a while: bytes, "" for nothing, "EOF".
    const auto arrives = [&](int fd, double sec) {
        std::string got;
        char b[64];
        for (const double end = soak::monoSec() + sec; soak::monoSec() < end; sleepSec(0.005)) {
            const ssize_t n = ::recv(fd, b, sizeof b, MSG_DONTWAIT);
            if (n > 0) got.append(b, size_t(n));
            if (n == 0) return got + "EOF";
            if (!got.empty()) break;
        }
        return got;
    };
    const auto say = [&](int fd, const char* s) { return ::send(fd, s, std::strlen(s), MSG_NOSIGNAL) > 0; };
    const auto want = [&](const char* what, bool ok) {
        if (!ok) bad += std::string("proxy: ") + what + "\n";
    };
    redial();
    want("passes", say(near, "one") && arrives(far, 2) == "one");
    proxy.set(true, {Flow::Hold});
    want("holds one direction", say(near, "two") && arrives(far, 0.3).empty());
    want("and not the other", say(far, "back") && arrives(near, 2) == "back");
    proxy.set(true, {});
    want("goes on after a hold", arrives(far, 2) == "two");
    proxy.set(true, {Flow::Pass, 200, 0});
    const double t0 = soak::monoSec();
    want("delays", say(near, "three") && arrives(far, 2) == "three" && soak::monoSec() - t0 >= 0.19);
    proxy.set(true, {Flow::Drop});
    want("drops", say(near, "four") && arrives(far, 0.3).empty());
    proxy.heal();
    want("closes a stream with a hole", arrives(far, 2) == "EOF");
    redial();
    proxy.cut();
    want("cuts", arrives(near, 2) == "EOF" && arrives(far, 2) == "EOF");
    ::close(near);
    near = soak::dialLoopback(uint16_t(port + 1), 1);
    want("refuses while cut", near < 0 || arrives(near, 2) == "EOF");
    proxy.heal();
    redial();
    want("heals", say(near, "five") && arrives(far, 2) == "five");
    ::close(near);
    ::close(far);
    ::close(server);
    return bad;
}

}  // namespace chaos
