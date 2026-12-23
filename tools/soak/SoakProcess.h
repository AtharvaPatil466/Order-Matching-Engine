#pragma once

// The soak harness's view of OrderEngine from outside: start it as the Runbook
// deploys it, kill it, stop it, read its admin port with the token, sample the
// process (RSS, fds, threads), and, after a kill -9, read what is durable: the
// journal replayed into a book and the report store's stream ends.

#include "Journal.h"
#include "MatchingEngine.h"
#include "OrderBook.h"
#include "ReportRebuild.h"
#include "ReportStore.h"

#include <arpa/inet.h>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <map>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <set>
#include <string>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

#ifdef __APPLE__
#include <libproc.h>
#endif

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

extern char** environ;

namespace soak {

using namespace OrderMatcher;

inline double monoSec() {
    using namespace std::chrono;
    static const auto t0 = steady_clock::now();
    return duration<double>(steady_clock::now() - t0).count();
}

inline void sleepSec(double s) { std::this_thread::sleep_for(std::chrono::duration<double>(s)); }

// A TCP socket to 127.0.0.1:port, close-on-exec so the engine never inherits it.
inline int dialLoopback(uint16_t port, int timeoutSec) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    ::fcntl(fd, F_SETFD, FD_CLOEXEC);
    int one = 1;
    ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
#ifdef SO_NOSIGPIPE
    ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
    timeval tv{timeoutSec, 0};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

// `method` `path` with the admin token; the body, and the status in `status` (0: no answer,
// and the text says why). Without `status` no answer is an empty body.
inline std::string httpAsk(const char* method, uint16_t port, const std::string& path,
                           const std::string& token, const std::string& send, int* status) {
    if (status) *status = 0;
    const int fd = dialLoopback(port, 30);   // a promotion replays nothing, but syncs
    if (fd < 0 && !status) return {};
    if (fd < 0) return std::string("no answer: cannot connect: ") + std::strerror(errno);
    const std::string req = std::string(method) + " " + path + " HTTP/1.0\r\nAuthorization: Bearer " +
                            token + "\r\nContent-Length: " + std::to_string(send.size()) +
                            "\r\nConnection: close\r\n\r\n" + send;
    std::string reply, why = "not all sent";
    if (::send(fd, req.data(), req.size(), MSG_NOSIGNAL) == static_cast<ssize_t>(req.size())) {
        char buf[8192];
        for (;;) {
            const ssize_t n = ::recv(fd, buf, sizeof buf, 0);
            if (n > 0) reply.append(buf, size_t(n));
            else if (n == 0 || errno != EINTR) {
                why = n == 0 ? "closed" : std::strerror(errno);
                break;
            }
        }
    }
    ::close(fd);
    if (reply.empty()) return status ? "no answer: " + why : std::string{};
    if (status && reply.rfind("HTTP/1.", 0) == 0) *status = std::atoi(reply.c_str() + 9);
    const size_t body = reply.find("\r\n\r\n");
    return body == std::string::npos ? std::string{} : reply.substr(body + 4);
}

inline std::string httpGet(uint16_t port, const std::string& path, const std::string& token,
                           int* status = nullptr) {
    return httpAsk("GET", port, path, token, "", status);
}

// "name":123 in a JSON body; -1 when absent.
inline long long jsonNum(const std::string& body, const std::string& name) {
    const std::string key = "\"" + name + "\":";
    const size_t at = body.find(key);
    return at == std::string::npos ? -1 : std::strtoll(body.c_str() + at + key.size(), nullptr, 10);
}

// A Prometheus sample `name value` (unlabelled); -1 when absent.
inline long long promNum(const std::string& body, const std::string& name) {
    for (size_t at = body.find(name); at != std::string::npos; at = body.find(name, at + 1)) {
        const bool lineStart = at == 0 || body[at - 1] == '\n';
        if (lineStart && body.compare(at + name.size(), 1, " ") == 0)
            return std::strtoll(body.c_str() + at + name.size() + 1, nullptr, 10);
    }
    return -1;
}

// ── The engine process's footprint ──────────────────────────────────────────
struct ProcStats {
    long long rssKb{-1}, fds{-1}, threads{-1};
};

inline ProcStats procStats(pid_t pid) {
    ProcStats s;
#ifdef __APPLE__
    proc_taskinfo ti{};
    if (proc_pidinfo(pid, PROC_PIDTASKINFO, 0, &ti, sizeof ti) == int(sizeof ti)) {
        s.rssKb = static_cast<long long>(ti.pti_resident_size / 1024);
        s.threads = ti.pti_threadnum;
    }
    const int bytes = proc_pidinfo(pid, PROC_PIDLISTFDS, 0, nullptr, 0);
    if (bytes > 0) {
        std::vector<proc_fdinfo> fds(size_t(bytes) / sizeof(proc_fdinfo));
        const int got = proc_pidinfo(pid, PROC_PIDLISTFDS, 0, fds.data(), bytes);
        if (got >= 0) s.fds = got / int(sizeof(proc_fdinfo));
    }
#else
    std::ifstream status("/proc/" + std::to_string(pid) + "/status");
    for (std::string line; std::getline(status, line);) {
        if (line.rfind("VmRSS:", 0) == 0) s.rssKb = std::atoll(line.c_str() + 6);
        if (line.rfind("Threads:", 0) == 0) s.threads = std::atoll(line.c_str() + 8);
    }
    if (DIR* d = ::opendir(("/proc/" + std::to_string(pid) + "/fd").c_str())) {
        long long n = 0;
        while (const dirent* e = ::readdir(d))
            if (e->d_name[0] != '.') ++n;
        ::closedir(d);
        s.fds = n;
    }
#endif
    return s;
}

inline long long fileBytes(const std::string& path) {
    struct stat st{};
    return ::stat(path.c_str(), &st) == 0 ? static_cast<long long>(st.st_size) : -1;
}

// ── The engine process ──────────────────────────────────────────────────────
class Engine {
public:
    std::string bin, logPath, token;
    std::vector<std::string> args;
    std::vector<std::string> env;   // NAME=value, on top of the harness's env minus OB_*
    uint16_t gatewayPort{0}, adminPort{0};
    pid_t pid{-1};
    int lastExit{-1};   // wait status of the last exit we reaped

    // Fork/exec with stdout and stderr appended to logPath. A standby is up from
    // here on and never ready; a primary, awaitReady().
    bool spawn(std::string& err) {
        std::vector<std::string> envStore;
        for (char** e = environ; *e; ++e)
            if (std::strncmp(*e, "OB_", 3) != 0) envStore.emplace_back(*e);
        for (const auto& e : env) envStore.push_back(e);
        std::vector<char*> envp, argv{const_cast<char*>(bin.c_str())};
        for (auto& e : envStore) envp.push_back(e.data());
        envp.push_back(nullptr);
        for (auto& a : args) argv.push_back(a.data());
        argv.push_back(nullptr);
        const int logFd = ::open(logPath.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (logFd < 0) {
            err = "cannot open " + logPath + ": " + std::strerror(errno);
            return false;
        }
        rlimit rl{};
        const int maxFd = ::getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur < 65536
                              ? int(rl.rlim_cur) : 65536;
        pid = ::fork();
        if (pid == 0) {   // async-signal-safe calls only until exec
            ::dup2(logFd, 1);
            ::dup2(logFd, 2);
            for (int fd = 3; fd < maxFd; ++fd) ::close(fd);
            ::execve(argv[0], argv.data(), envp.data());
            ::_exit(127);
        }
        ::close(logFd);
        if (pid < 0) {
            err = std::string("fork: ") + std::strerror(errno);
            return false;
        }
        return true;
    }

    // spawn(), then true once /readyz answers 200 and the order port accepts.
    // `bootSec`: how long that took.
    bool start(std::string& err, double& bootSec) {
        const double t0 = monoSec();
        if (!spawn(err) || !awaitReady(err)) return false;
        bootSec = monoSec() - t0;
        return true;
    }

    bool awaitReady(std::string& err) {
        const double t0 = monoSec();
        for (double deadline = t0 + 300; monoSec() < deadline; sleepSec(0.1)) {
            if (!alive()) {
                err = "OrderEngine exited during boot (status " + std::to_string(lastExit) +
                      "); see " + logPath;
                return false;
            }
            int code = 0;
            httpGet(adminPort, "/readyz", token, &code);
            if (code != 200) continue;
            const int fd = dialLoopback(gatewayPort, 2);
            if (fd < 0) continue;
            ::close(fd);
            return true;
        }
        kill9();
        err = "OrderEngine was not ready within 300 s";
        return false;
    }

    bool alive() {
        if (pid <= 0) return false;
        int st = 0;
        if (::waitpid(pid, &st, WNOHANG) == pid) {
            lastExit = st;
            pid = -1;
            return false;
        }
        return true;
    }

    void kill9() {
        if (pid <= 0) return;
        ::kill(pid, SIGKILL);
        int st = 0;
        ::waitpid(pid, &st, 0);
        lastExit = st;
        pid = -1;
    }

    // SIGTERM and wait; true on exit status 0. A stop that takes over
    // `limitSec` is killed and reported false.
    bool stop(double limitSec, double& tookSec) {
        if (pid <= 0) return false;
        const double t0 = monoSec();
        ::kill(pid, SIGTERM);
        while (monoSec() - t0 < limitSec) {
            if (!alive()) {
                tookSec = monoSec() - t0;
                return WIFEXITED(lastExit) && WEXITSTATUS(lastExit) == 0;
            }
            sleepSec(0.05);
        }
        kill9();
        tookSec = monoSec() - t0;
        return false;
    }

    std::string logTail(size_t lines) const {
        std::ifstream in(logPath);
        std::vector<std::string> all;
        for (std::string l; std::getline(in, l);) all.push_back(l);
        std::string out;
        for (size_t i = all.size() > lines ? all.size() - lines : 0; i < all.size(); ++i)
            out += "    | " + all[i] + "\n";
        return out;
    }
};

// A copy of `journal`'s log records: a live file must not be opened by a tool.
inline std::vector<JournalEntry> logRecords(const std::string& journal, const std::string& scratch) {
    const std::string copy = scratch + "/records.wal";
    std::filesystem::copy_file(journal, copy, std::filesystem::copy_options::overwrite_existing);
    std::vector<JournalEntry> out;
    {
        Journal j(copy);
        for (const JournalEntry& e : j.readAll(true, false))
            if (e.logIndex != 0) out.push_back(e);
    }
    std::filesystem::remove(copy);
    return out;
}

// ── What survived a kill -9 ─────────────────────────────────────────────────
struct DurableOrder {
    SymbolId symbol{0};
    Side side{Side::Buy};
    Price price{0};
    Quantity leaves{0};
    Quantity cum{0};
};

struct Durable {
    std::map<OrderId, DurableOrder> orders;   // book ids, as the journal replays them
    std::set<OrderId> journaled;              // every order id an AddOrder or Snapshot names
    std::map<ParticipantId, uint64_t> storeLast;   // as the crash left the store
    std::map<ParticipantId, uint64_t> streamEnd;   // once the restart has caught it up
    // The state is a standby's, promoted after its primary died: what the
    // primary acknowledged and never shipped is not in it, by design.
    bool failover{false};
    uint64_t regenerated{0};
    std::string error;
};

// Replay a copy of `journal` into a fresh engine (bands as configured) and
// read a copy of `store`. Copies, because a live tool must not write either.
inline Durable readDurable(const std::string& journal, const std::string& store,
                           const std::string& scratch, size_t symbols, Price minPrice,
                           Price maxPrice, const std::vector<ParticipantId>& participants) {
    namespace fs = std::filesystem;
    Durable d;
    const std::string jc = scratch + "/durable.wal", sc = scratch + "/durable.store";
    std::error_code ec;
    fs::copy_file(journal, jc, fs::copy_options::overwrite_existing, ec);
    if (!ec) fs::copy_file(store, sc, fs::copy_options::overwrite_existing, ec);
    if (ec) {
        d.error = "copying the journal and store: " + ec.message();
        return d;
    }
    {
        Journal j(jc);
        for (const JournalEntry& e : j.readAll(true, false))
            if (e.entryType == JournalEntry::Type::AddOrder ||
                e.entryType == JournalEntry::Type::Snapshot)
                d.journaled.insert(OrderId{e.orderId});
    }
    {
        MatchingEngine eng;
        for (size_t s = 0; s < symbols; ++s) {
            eng.addSymbol(SymbolId(s));
            eng.getOrderBook(SymbolId(s))->setPriceRange(minPrice, maxPrice);
        }
        if (!eng.enableJournal(jc)) {
            d.error = "the journal copy could not be opened";
            return d;
        }
        // The restart is to make again what the store lacks: do the same to the
        // copy, for where each stream must then end.
        ReportStore rs;
        std::string err;
        if (!rs.open(sc, err)) {
            d.error = err;
            return d;
        }
        for (ParticipantId p : participants) d.storeLast[p] = rs.last(p);
        ReportRebuild rebuild(rs);
        eng.setReplayListener(&rebuild);
        eng.start();
        eng.replayJournal();
        eng.setReplayListener(nullptr);
        if (!rebuild.finish(err)) {
            d.error = err;
            return d;
        }
        d.regenerated = rebuild.added();
        for (ParticipantId p : participants) d.streamEnd[p] = rs.last(p);
        for (size_t s = 0; s < symbols; ++s)
            eng.getOrderBook(SymbolId(s))->forEachOrderLocked([&](const Order& o) {
                d.orders[o.id] = DurableOrder{SymbolId(s), o.side, o.price, o.remainingQty, o.cumQty};
            });
        eng.stop();
    }
    fs::remove(jc, ec);
    fs::remove(sc, ec);
    return d;
}

}  // namespace soak
