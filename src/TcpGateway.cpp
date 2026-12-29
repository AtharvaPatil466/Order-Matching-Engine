#include "TcpGateway.h"
#include "ReportStore.h"
#include "FaultInjector.h"
#include "Metrics.h"
#include "StructuredLog.h"
#include <iostream>
#include <algorithm>
#include <bit>
#include <cstring>
#include <cerrno>
#include <limits>
#include <stdexcept>
#include <type_traits>

// MSG_NOSIGNAL is Linux-only; on macOS/BSD SO_NOSIGPIPE is set per-socket.
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

namespace OrderMatcher {

namespace {

static_assert(sizeof(GatewayRequestHeader) == GATEWAY_REQUEST_HEADER_SIZE,
              "GatewayRequestHeader wire size changed");
static_assert(sizeof(GatewayResponseHeader) == GATEWAY_RESPONSE_HEADER_SIZE,
              "GatewayResponseHeader wire size changed");


} // namespace

const char* rejectReasonToString(RejectReason reason) {
    switch (reason) {
    case RejectReason::None: return "none";
    case RejectReason::VolatilityCircuitBreaker: return "volatility circuit breaker";
    case RejectReason::PostOnlyWouldCross: return "post-only would cross";
    case RejectReason::FOKInsufficientLiquidity: return "FOK insufficient liquidity";
    case RejectReason::RiskLimitBreached: return "risk limit breached";
    case RejectReason::InvalidPrice: return "invalid price";
    case RejectReason::InvalidQuantity: return "invalid quantity";
    case RejectReason::InvalidDisplayQty: return "invalid display quantity";
    case RejectReason::InvalidFieldValue: return "invalid field value";
    case RejectReason::SymbolNotFound: return "symbol not found";
    case RejectReason::OrderNotFound: return "order not found";
    case RejectReason::NotOrderOwner: return "order not found";
    case RejectReason::OutOfPriceRange: return "out of price range";
    case RejectReason::CapacityExhausted: return "capacity exhausted";
    case RejectReason::RateLimitExceeded: return "rate limit exceeded";
    case RejectReason::QueueBackpressure: return "queue backpressure";
    case RejectReason::EngineStopped: return "engine stopped";
    case RejectReason::JournalHalted: return "journal halted; restart required";
    case RejectReason::MarketHalted: return "market halted";
    case RejectReason::OrderTypeNotAllowedInState: return "order type not allowed in current state";
    case RejectReason::OutsidePriceBand: return "outside price band";
    case RejectReason::MarketClosed: return "market closed";
    case RejectReason::DuplicateOrderId: return "duplicate orderId";
    case RejectReason::UnsupportedFixVersion: return "unsupported FIX version";
    case RejectReason::MissingRequiredField: return "missing required field";
    case RejectReason::KillSwitchActive: return "kill switch active";
    case RejectReason::PositionLimitExceeded: return "position limit exceeded";
    case RejectReason::FatFingerReject: return "fat-finger reject";
    case RejectReason::OrderToTradeRatioExceeded: return "order-to-trade ratio exceeded";
    case RejectReason::PoolCapacityExceeded: return "pool capacity exceeded";
    }
    return "unknown reject";
}

TcpGateway::TcpGateway(MatchingEngine& engine)
    : engine_(engine), listenFd_(-1), evFd_(-1), running_(false) {}

TcpGateway::~TcpGateway() {
    while (!stop()) {}   // each try waits, and logs
    if (ordered_) engine_.setCheckpointGate(nullptr);
    if (commit_) commit_->onAdvance(nullptr);
    if (storeSync_.joinable()) {
        {
            std::lock_guard<std::mutex> lock(storeSyncMu_);
            storeSyncQuit_ = true;
        }
        storeSyncCv_.notify_one();
        storeSync_.join();
    }
    for (int& fd : wakePipe_) {
        if (fd >= 0) close(fd);
        fd = -1;
    }
}

bool TcpGateway::openReportStore(const std::string& path, std::string& error) {
    auto store = std::make_unique<ReportStore>();
    return store->open(path, error) && adoptReportStore(std::move(store), error);
}

bool TcpGateway::adoptReportStore(std::unique_ptr<ReportStore> store, std::string& error) {
    // The workers read store_ and ordered_ with no lock.
    if (running_ || store_ || engine_.isAsync()) {
        error = "report store: open it once, before the engine's workers start";
        return false;
    }
    store_ = std::move(store);
    ordered_ = reports_ && engine_.getJournal();
    if (ordered_) {
        releasedThrough_ = engine_.durableIndex();
        storedThrough_.store(releasedThrough_, std::memory_order_release);
        engine_.setCheckpointGate([this](uint64_t index) { return storeReportsThrough(index); });
        commit_ = engine_.commitPoint();
        if (commit_) commit_->onAdvance([this] { wakeForWork(); });
    }
    return true;
}

uint64_t TcpGateway::reportsStored() const { return store_ ? store_->reportsStored() : 0; }
uint64_t TcpGateway::reportStoreBytes() const { return store_ ? store_->bytes() : 0; }
bool TcpGateway::reportStoreFailed() const { return store_ && store_->failed(); }
bool TcpGateway::checkReportStoreFile() {
    return !store_ || (!store_->failed() && store_->fileIsThere());
}
uint64_t TcpGateway::reportStoreSyncInProgress() const {
    if (!storeSyncing_ || storeSyncDone_.load(std::memory_order_acquire) != 0) return 0;
    return store_->syncs() + 1;
}

void TcpGateway::setNonBlocking(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

bool TcpGateway::isIPAllowed(uint32_t ip) const {
    if (allowedIPs_.empty()) return true; // open mode
    return allowedIPs_.count(ip) > 0;
}

bool TcpGateway::start(uint16_t port, int backlog) {
    std::lock_guard<std::mutex> standIn(standInMu_);
    if (running_ || stopCutShort_) return false;
    if (engine_.commitPoint() && (!commit_ || !engine_.isAsync())) {
        std::cerr << "TcpGateway: a replicated engine needs its workers, a journal and a report "
                     "store before the order port opens: without them answers and reports could "
                     "leave before a quorum has them\n";
        return false;
    }

    listenFd_ = socket(AF_INET, SOCK_STREAM, 0);
    if (listenFd_ < 0) {
        std::cerr << "TcpGateway socket failed: " << std::strerror(errno) << "\n";
        return false;
    }

    int opt = 1;
    setsockopt(listenFd_, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (inet_pton(AF_INET, bindAddress_.c_str(), &addr.sin_addr) != 1) {
        std::cerr << "TcpGateway: '" << bindAddress_ << "' is not an IPv4 bind address\n";
        close(listenFd_); listenFd_ = -1;
        return false;
    }

    if (bind(listenFd_, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
        std::cerr << "TcpGateway bind failed: " << std::strerror(errno) << "\n";
        close(listenFd_); listenFd_ = -1;
        return false;
    }

    if (listen(listenFd_, backlog) < 0) {
        std::cerr << "TcpGateway listen failed: " << std::strerror(errno) << "\n";
        close(listenFd_); listenFd_ = -1;
        return false;
    }

    // Get actual bound port
    struct sockaddr_in boundAddr{};
    socklen_t boundLen = sizeof(boundAddr);
    getsockname(listenFd_, reinterpret_cast<struct sockaddr*>(&boundAddr), &boundLen);
    port_ = ntohs(boundAddr.sin_port);

    setNonBlocking(listenFd_);

    // Create event loop fd
#ifdef USE_KQUEUE
    evFd_ = kqueue();
#elif defined(USE_EPOLL)
    evFd_ = epoll_create1(0);
#endif
    if (evFd_ < 0) {
        std::cerr << "TcpGateway event loop fd failed: " << std::strerror(errno) << "\n";
        close(listenFd_); listenFd_ = -1;
        return false;
    }

    addToEventLoop(listenFd_);

    // Create self-pipe for graceful shutdown
    if (pipe(shutdownPipe_) == 0) {
        setNonBlocking(shutdownPipe_[0]);
        addToEventLoop(shutdownPipe_[0]);
    }
    if (wakePipe_[0] >= 0) addToEventLoop(wakePipe_[0]);

    stopped_ = false;
    loopEnded_ = false;
    running_ = true;
    if (store_ && !storeSync_.joinable())
        storeSync_ = std::thread(&TcpGateway::storeSyncLoop, this);
    eventThread_ = std::thread([this] {
        eventLoop();
        if (loopEnd_) loopEnd_();
        loopEnded_.store(true, std::memory_order_release);
    });
    return true;
}

bool TcpGateway::stop() {
    // A checkpoint that needs reports stored does not stand in for the event
    // thread until that thread is gone and what it left is stored.
    std::lock_guard<std::mutex> standIn(standInMu_);
    if (!running_ && !stopCutShort_) return true;
    running_ = false;

    // Wake event loop immediately via self-pipe
    wakeEventLoop();

    // Join event loop thread first — it will exit on next timeout since running_=false.
    // It can be waiting for a wedged worker itself (a kill switch, the journal's
    // mutex), and then nothing it uses may be touched here.
    stopCutShort_ = !awaitStop(/*loop=*/true);
    if (stopCutShort_) return false;
    if (eventThread_.joinable())
        eventThread_.join();
    stopCutShort_ = !answerWhatWasRead();
    if (stopCutShort_) return false;
    // Reports a request released in the loop's last pass are stored, so a
    // resume after the restart finds them.
    stopCutShort_ = !drainReportStore();
    if (stopCutShort_) return false;
    stopped_ = true;

    // Now safe to clean up — event loop is no longer running
    {
        std::lock_guard<std::mutex> lock(clientsMutex_);
        for (auto& [fd, _] : clients_) {
            close(fd);
        }
        clients_.clear();
        sessionsOf_.clear();
        hearsAll_.clear();
    }

    if (listenFd_ >= 0) {
        close(listenFd_);
        listenFd_ = -1;
    }

    if (evFd_ >= 0) {
        close(evFd_);
        evFd_ = -1;
    }

    for (int i = 0; i < 2; ++i) {
        if (shutdownPipe_[i] >= 0) {
            close(shutdownPipe_[i]);
            shutdownPipe_[i] = -1;
        }
    }
    return true;
}

void TcpGateway::addToEventLoop(int fd) {
#ifdef USE_KQUEUE
    struct kevent ev;
    EV_SET(&ev, fd, EVFILT_READ, EV_ADD | EV_ENABLE, 0, 0, nullptr);
    kevent(evFd_, &ev, 1, nullptr, 0, nullptr);
#elif defined(USE_EPOLL)
    // Level-triggered, NOT EPOLLET. Edge-triggered epoll only re-notifies when
    // the socket transitions to readable, so it is only safe if every wake-up
    // drains to a genuine EAGAIN. handleClientData() does not: it also stops
    // when the framing buffer is full, and the fault injector's spurious
    // EAGAIN stops it deliberately — with a comment saying the data will be
    // picked up on "the next epoll wake-up", which is a level-triggered
    // assumption. Under EPOLLET there was no next wake-up: the level never
    // changed, so bytes already in the socket sat there and the client waited
    // forever for a response. kqueue is level-triggered by default, which is
    // why this only ever failed on Linux.
    struct epoll_event ev{};
    ev.events = EPOLLIN;
    ev.data.fd = fd;
    epoll_ctl(evFd_, EPOLL_CTL_ADD, fd, &ev);
#endif
}

void TcpGateway::removeFromEventLoop(int fd) {
#ifdef USE_KQUEUE
    struct kevent ev;
    EV_SET(&ev, fd, EVFILT_READ, EV_DELETE, 0, 0, nullptr);
    kevent(evFd_, &ev, 1, nullptr, 0, nullptr);
#elif defined(USE_EPOLL)
    epoll_ctl(evFd_, EPOLL_CTL_DEL, fd, nullptr);
#endif
}

void TcpGateway::addWriteToEventLoop(int fd) {
#ifdef USE_KQUEUE
    if (auto it = clients_.find(fd); it != clients_.end() && it->second.readsPaused)
        return;   // registered already (setReadInterest)
    struct kevent ev;
    EV_SET(&ev, fd, EVFILT_WRITE, EV_ADD | EV_ENABLE, 0, 0, nullptr);
    kevent(evFd_, &ev, 1, nullptr, 0, nullptr);
#elif defined(USE_EPOLL)
    // Level-triggered here too (see addToEventLoop). EPOLLOUT stays armed only
    // while writeBuf has bytes — flushWriteBuffer() calls
    // removeWriteFromEventLoop() the moment it drains — so level-triggered
    // cannot spin on a writable idle socket. EPOLLIN unless reads are paused.
    auto it = clients_.find(fd);
    const bool paused = it != clients_.end() && it->second.readsPaused;
    if (it != clients_.end()) it->second.writeArmed = true;
    struct epoll_event ev{};
    ev.events = (paused ? 0u : static_cast<uint32_t>(EPOLLIN)) | EPOLLOUT;
    ev.data.fd = fd;
    epoll_ctl(evFd_, EPOLL_CTL_MOD, fd, &ev);
#endif
}

void TcpGateway::removeWriteFromEventLoop(int fd) {
#ifdef USE_KQUEUE
    if (auto it = clients_.find(fd); it != clients_.end() && it->second.readsPaused)
        return;   // stays until the reads resume (setReadInterest)
    struct kevent ev;
    EV_SET(&ev, fd, EVFILT_WRITE, EV_DELETE, 0, 0, nullptr);
    kevent(evFd_, &ev, 1, nullptr, 0, nullptr);
#elif defined(USE_EPOLL)
    auto it = clients_.find(fd);
    const bool paused = it != clients_.end() && it->second.readsPaused;
    if (it != clients_.end()) it->second.writeArmed = false;
    struct epoll_event ev{};
    ev.events = paused ? 0u : static_cast<uint32_t>(EPOLLIN);
    ev.data.fd = fd;
    epoll_ctl(evFd_, EPOLL_CTL_MOD, fd, &ev);
#endif
}

// Stop or start taking a session's frames. Its bytes wait in the kernel, so
// TCP slows the client as it did when each request was answered before the
// next was read. A connection that is gone (reset, or closed at both ends) is
// still seen: epoll reports that whatever it was asked for, and on kqueue the
// write side does. A client that has only ended its sending side may be waiting
// for its answers, so that is not looked for; it is found when reads resume. A
// client that closed looks the same until something is sent to it.
void TcpGateway::setReadInterest(int fd, ClientState& state, bool on) {
    state.readsPaused = !on;
#ifdef USE_KQUEUE
    struct kevent ev;
    EV_SET(&ev, fd, EVFILT_READ, on ? EV_ENABLE : EV_DISABLE, 0, 0, nullptr);
    kevent(evFd_, &ev, 1, nullptr, 0, nullptr);
    // Paused: EV_CLEAR, as an idle socket is always writable. Deleted first,
    // since a filter already there would keep its own mode.
    EV_SET(&ev, fd, EVFILT_WRITE, EV_DELETE, 0, 0, nullptr);
    kevent(evFd_, &ev, 1, nullptr, 0, nullptr);
    if (!on || !state.writeBuf.empty()) {
        EV_SET(&ev, fd, EVFILT_WRITE, EV_ADD | EV_ENABLE | (on ? 0 : EV_CLEAR), 0, 0, nullptr);
        kevent(evFd_, &ev, 1, nullptr, 0, nullptr);
    }
#elif defined(USE_EPOLL)
    struct epoll_event ev{};
    ev.events = (on ? static_cast<uint32_t>(EPOLLIN) : 0u) | (state.writeArmed ? EPOLLOUT : 0u);
    ev.data.fd = fd;
    epoll_ctl(evFd_, EPOLL_CTL_MOD, fd, &ev);
#endif
}

void TcpGateway::wakeEventLoop() {
    if (shutdownPipe_[1] < 0) return;

    // A (void) cast does NOT silence glibc's warn_unused_result on write(),
    // only Clang's — which is why this compiled on macOS and broke every Linux
    // lane under -Werror. Consume the result and say what each outcome means.
    const char c = 1;
    ssize_t n;
    do {
        n = write(shutdownPipe_[1], &c, 1);
    } while (n < 0 && errno == EINTR);

    // EAGAIN: an unread wake byte is already queued, so the loop is going to
    // wake regardless. Anything else means this wake was lost — not fatal, the
    // loop also polls on a 10ms timeout, but it should not pass unrecorded.
    if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
        obSink().log(obEvent("gateway_wake_failed").kv("errno", (long long)errno));
    }
}

void TcpGateway::wakeForWork() {
    if (wakePending_.exchange(true, std::memory_order_acq_rel) || wakePipe_[1] < 0) return;
    const char c = 1;
    ssize_t n;
    do {
        n = write(wakePipe_[1], &c, 1);
    } while (n < 0 && errno == EINTR);
    // EAGAIN: bytes are already queued. Anything else: the 10 ms poll covers it.
    if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
        obSink().log(obEvent("gateway_wake_failed").kv("errno", (long long)errno));
    }
}

// Event thread: empty the pipe, then take the wake, so the next one writes
// again. Not the other way round: a byte written after the flag was cleared
// and then read by this drain left the flag set with the pipe empty, and
// every later wake was lost to the 10 ms poll (a lockstep request took 11 ms
// for the rest of the run). The exchange makes the work of a waker that found
// the flag still set visible to this pass.
static void drainWake(int fd, std::atomic<bool>& pending) {
    char buf[64];
    while (read(fd, buf, sizeof buf) > 0) {}
    pending.exchange(false, std::memory_order_acq_rel);
}

void TcpGateway::flushWriteBuffer(int fd) {
    auto it = clients_.find(fd);
    if (it == clients_.end()) return;
    ClientState& state = it->second;

    while (!state.writeBuf.empty()) {
        ssize_t n = send(fd, state.writeBuf.data(), state.writeBuf.size(), MSG_NOSIGNAL);
        if (n <= 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                addWriteToEventLoop(fd); // register for write-ready
                return;
            }
            removeClient(fd);
            return;
        }
        state.writeBuf.erase(state.writeBuf.begin(), state.writeBuf.begin() + n);
        state.lastDrained = std::chrono::steady_clock::now();
    }
    removeWriteFromEventLoop(fd);
}

void TcpGateway::checkIdleTimeouts() {
    auto now = std::chrono::steady_clock::now();
    std::vector<int> toRemove;
    for (auto& [fd, state] : clients_) {
        // It takes nothing of what it is owed, whatever it sends.
        if (!state.writeBuf.empty() && now - state.lastDrained > idleTimeout_) {
            obSink().log(obEvent("gateway_reader_stalled").kv("fd", (long long)fd));
            toRemove.push_back(fd);
            continue;
        }
        // A drop copy only listens, so its silence says nothing; TCP keepalive
        // (handleAccept) finds one whose peer has gone.
        if (state.identity.valid() && state.identity.dropCopy()) continue;
        if (now - state.lastActivity > idleTimeout_) {
            toRemove.push_back(fd);
        }
    }
    for (int fd : toRemove) {
        removeClient(fd);
    }
}

void TcpGateway::eventLoop() {
    constexpr int MAX_EVENTS = 64;

#ifdef USE_KQUEUE
    struct kevent events[MAX_EVENTS];
    struct timespec timeout{0, 10000000}; // 10ms

    while (running_) {
        int n = kevent(evFd_, nullptr, 0, events, MAX_EVENTS, &timeout);
        for (int i = 0; i < n; ++i) {
            int fd = static_cast<int>(events[i].ident);
            if (fd == shutdownPipe_[0]) {
                return; // graceful shutdown
            } else if (fd == wakePipe_[0]) {
                drainWake(fd, wakePending_);
            } else if (events[i].flags & EV_EOF) {
                removeClient(fd);
            } else if (fd == listenFd_) {
                handleAccept();
            } else if (events[i].filter == EVFILT_WRITE) {
                flushWriteBuffer(fd);
            } else {
                handleClientData(fd);
            }
        }
        pumpReports();
        releaseLostStepEnds();
        resumePausedReads();
        releaseReports();
        pumpReplays();
        reapOverflowed();
        checkIdleTimeouts();
        if (tick_) tick_();
        // D3: a sync engine journals on this thread; commit before blocking.
        if (!engine_.isAsync()) engine_.commitJournal();
    }

#elif defined(USE_EPOLL)
    struct epoll_event events[MAX_EVENTS];

    while (running_) {
        int n = epoll_wait(evFd_, events, MAX_EVENTS, 10);
        for (int i = 0; i < n; ++i) {
            int fd = events[i].data.fd;
            if (fd == shutdownPipe_[0]) {
                return; // graceful shutdown
            } else if (fd == wakePipe_[0]) {
                drainWake(fd, wakePending_);
            } else if (events[i].events & (EPOLLHUP | EPOLLERR)) {
                removeClient(fd);
            } else if (fd == listenFd_) {
                handleAccept();
            } else {
                if (events[i].events & EPOLLOUT) {
                    flushWriteBuffer(fd);
                }
                if (events[i].events & EPOLLIN) {
                    handleClientData(fd);
                }
            }
        }
        pumpReports();
        releaseLostStepEnds();
        resumePausedReads();
        releaseReports();
        pumpReplays();
        reapOverflowed();
        checkIdleTimeouts();
        if (tick_) tick_();
        // D3: a sync engine journals on this thread; commit before blocking.
        if (!engine_.isAsync()) engine_.commitJournal();
    }
#endif
}

void TcpGateway::handleAccept() {
    while (true) {
        struct sockaddr_in clientAddr{};
        socklen_t addrLen = sizeof(clientAddr);
        int clientFd = accept(listenFd_, reinterpret_cast<struct sockaddr*>(&clientAddr), &addrLen);
        if (clientFd < 0) break; // EAGAIN — no more pending connections

        // IP whitelist check
        if (!isIPAllowed(clientAddr.sin_addr.s_addr)) {
            close(clientFd);
            continue;
        }

        // Configure client socket
        int flag = 1;
        setsockopt(clientFd, IPPROTO_TCP, TCP_NODELAY, &flag, sizeof(flag));
        setsockopt(clientFd, SOL_SOCKET, SO_KEEPALIVE, &flag, sizeof(flag));
        const int keepIdleSeconds = 60;   // the system default is two hours
#if defined(TCP_KEEPIDLE)
        setsockopt(clientFd, IPPROTO_TCP, TCP_KEEPIDLE, &keepIdleSeconds, sizeof(keepIdleSeconds));
#elif defined(TCP_KEEPALIVE)
        setsockopt(clientFd, IPPROTO_TCP, TCP_KEEPALIVE, &keepIdleSeconds, sizeof(keepIdleSeconds));
#endif
#ifdef SO_NOSIGPIPE
        setsockopt(clientFd, SOL_SOCKET, SO_NOSIGPIPE, &flag, sizeof(flag));
#endif
        setNonBlocking(clientFd);

        // Register client
        ClientState state;
        state.readBuf.resize(sizeof(uint32_t));
        state.readPos = 0;
        state.addr = clientAddr;
        state.lastActivity = std::chrono::steady_clock::now();
        state.connId = nextConnId_++;
        {
            std::lock_guard<std::mutex> lock(clientsMutex_);
            clients_[clientFd] = std::move(state);
        }

        // Stable client identifier for logging — IPv4 dotted-quad + port.
        char ipbuf[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, &clientAddr.sin_addr, ipbuf, sizeof(ipbuf));
        char remote[64];
        std::snprintf(remote, sizeof(remote), "%s:%u", ipbuf,
                      ntohs(clientAddr.sin_port));
        obSink().log(obEvent("gateway_accept")
                         .kv("fd", (long long)clientFd)
                         .kv("remote", remote));
        static auto& kConnTotal = MetricsRegistry::instance().counter(
            "gateway_connections_total",
            "Cumulative count of accepted TCP connections");
        kConnTotal.increment();

        addToEventLoop(clientFd);
    }
}

void TcpGateway::handleClientData(int fd) {
    auto it = clients_.find(fd);
    if (it == clients_.end()) return;

    ClientState& state = it->second;

    // Read as much as available
    auto& fi = FaultInjector::instance();
    while (true) {
        size_t targetSize = state.readBuf.size();
        size_t remaining = targetSize - state.readPos;
        if (remaining == 0) break;

        // Fault: simulate spurious EAGAIN — even if data is available, defer
        // to the next epoll wake-up. The framing buffer must tolerate this.
        if (fi.shouldFail("gateway.recv.eagain")) {
            break;
        }

        // Fault: simulate TCP fragmentation by asking the kernel for a single
        // byte at a time. The remaining bytes stay in the socket buffer and
        // are drained on subsequent iterations; the framing accumulator must
        // reassemble them into one OrderRequest frame.
        size_t askFor = remaining;
        if (askFor > 1 && fi.shouldFail("gateway.recv.short_read")) {
            askFor = 1;
        }

        ssize_t n = recv(fd, state.readBuf.data() + state.readPos, askFor, 0);
        if (n <= 0) {
            if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) {
                removeClient(fd);
                return;
            }
            break; // EAGAIN — no more data
        }
        state.readPos += static_cast<size_t>(n);
        if (refreshesIdleClock(state)) state.lastActivity = std::chrono::steady_clock::now();

        // Frame + decode + submit every whole frame now buffered (shared with
        // any kernel-bypass transport). false = client removed — stop.
        if (!feedBytes(fd, state)) {
            return;
        }
        if (state.readsPaused) break;   // the rest waits in the kernel
    }
}

bool TcpGateway::feedBytes(int fd, ClientState& state) {
    while (!state.readsPaused && state.readPos >= sizeof(uint32_t)) {
        uint32_t msgLen;
        std::memcpy(&msgLen, state.readBuf.data(), sizeof(uint32_t));
        msgLen = ntohl(msgLen);

        if (msgLen == 0 || msgLen > GATEWAY_MAX_FRAME_SIZE) {
            GatewayResponse resp{};
            resp.type = GatewayResponse::Type::Error;
            std::snprintf(resp.errorMessage, sizeof(resp.errorMessage),
                         "Invalid message size: %u", msgLen);
            sendResponse(fd, resp);
            removeClient(fd);
            return false;
        }

        size_t totalMsgSize = sizeof(uint32_t) + static_cast<size_t>(msgLen);
        if (state.readBuf.size() < totalMsgSize) {
            state.readBuf.resize(totalMsgSize);
            break;
        }
        if (state.readPos < totalMsgSize) {
            break;
        }

        DecodedFrame frame{};
        GatewayResponse errorResp{};
        if (!decodeFrame(state, msgLen, frame, errorResp)) {
            sendResponse(fd, errorResp);
            removeClient(fd);
            return false;
        }
        if (deposed()) [[unlikely]] {
            refuseDeposed(fd, frame);
        } else if (frame.kind == DecodedFrame::Kind::Login) {
            if (!handleLogin(fd, state, frame.login)) {
                removeClient(fd);
                return false;
            }
        } else if (frame.kind == DecodedFrame::Kind::Resume) {
            handleResume(fd, state, frame.resume);
        } else if (frame.kind == DecodedFrame::Kind::Heartbeat) {
            handleHeartbeat(fd, state);
        } else {
            processMessage(fd, state, frame.order);
        }

        // processMessage() may have blown the outbound queue ceiling. Reap
        // here, where `state` is still alive, rather than inside sendResponse.
        if (state.writeBufOverflowed) {
            removeClient(fd);
            return false;
        }

        // Shift buffer (in case of pipelined messages)
        size_t consumed = totalMsgSize;
        if (state.readPos > consumed) {
            std::memmove(state.readBuf.data(), state.readBuf.data() + consumed, state.readPos - consumed);
        }
        state.readPos -= consumed;
        size_t keep = std::max(sizeof(uint32_t), state.readPos);
        if (state.readBuf.size() != keep) {
            state.readBuf.resize(keep);
        }
    }
    return true;
}

bool TcpGateway::decodeFrame(ClientState& state, uint32_t msgLen,
                             DecodedFrame& out, GatewayResponse& errorResp) {
    const char* payload = state.readBuf.data() + sizeof(uint32_t);
    errorResp.type = GatewayResponse::Type::Error;
    out.kind = DecodedFrame::Kind::Order;

    if (msgLen == sizeof(OrderRequest)) {
        // Bare V1 frame: no header, so no room for a flag and no way to log
        // in. Under auth a V1 client is simply never authenticated, and
        // processMessage() rejects it.
        std::memcpy(&out.order, payload, sizeof(OrderRequest));
        state.protocolVersion = GATEWAY_PROTOCOL_V1;
        state.lastClientRequestId = 0;
        return true;
    }

    if (msgLen < sizeof(GatewayRequestHeader)) {
        std::snprintf(errorResp.errorMessage, sizeof(errorResp.errorMessage),
                      "Invalid gateway frame: too small");
        return false;
    }

    GatewayRequestHeader header{};
    std::memcpy(&header, payload, sizeof(header));
    if (header.magic != GATEWAY_PROTOCOL_MAGIC) {
        std::snprintf(errorResp.errorMessage, sizeof(errorResp.errorMessage),
                      "Invalid gateway frame magic");
        return false;
    }
    if (header.version != GATEWAY_PROTOCOL_V2) {
        std::snprintf(errorResp.errorMessage, sizeof(errorResp.errorMessage),
                      "Unsupported gateway protocol version: %u",
                      static_cast<unsigned>(header.version));
        return false;
    }
    if (header.headerSize < sizeof(GatewayRequestHeader) ||
        header.headerSize > msgLen) {
        std::snprintf(errorResp.errorMessage, sizeof(errorResp.errorMessage),
                      "Invalid gateway frame header size");
        return false;
    }
    if ((header.flags & ~GATEWAY_FLAGS_KNOWN) != 0) {
        std::snprintf(errorResp.errorMessage, sizeof(errorResp.errorMessage),
                      "Unsupported gateway frame flags: 0x%x",
                      static_cast<unsigned>(header.flags));
        return false;
    }

    const bool isLogin = (header.flags & GATEWAY_FLAG_LOGIN) != 0;
    const bool isResume = (header.flags & GATEWAY_FLAG_RESUME) != 0;
    const bool isHeartbeat = (header.flags & GATEWAY_FLAG_HEARTBEAT) != 0;
    if (std::popcount(header.flags) > 1) {
        std::snprintf(errorResp.errorMessage, sizeof(errorResp.errorMessage),
                      "Invalid gateway frame flags: login, resume and heartbeat are separate frames");
        return false;
    }
    const uint32_t expectedPayload = isLogin       ? sizeof(GatewayLoginRequest)
                                     : isResume    ? sizeof(GatewayResumeRequest)
                                     : isHeartbeat ? 0
                                                   : sizeof(OrderRequest);
    if (header.payloadSize != expectedPayload ||
        header.headerSize + header.payloadSize != msgLen) {
        std::snprintf(errorResp.errorMessage, sizeof(errorResp.errorMessage),
                      "Invalid gateway frame payload size");
        return false;
    }

    if (isLogin) {
        out.kind = DecodedFrame::Kind::Login;
        std::memcpy(&out.login, payload + header.headerSize, sizeof(out.login));
    } else if (isResume) {
        out.kind = DecodedFrame::Kind::Resume;
        std::memcpy(&out.resume, payload + header.headerSize, sizeof(out.resume));
    } else if (isHeartbeat) {
        out.kind = DecodedFrame::Kind::Heartbeat;
    } else {
        std::memcpy(&out.order, payload + header.headerSize, sizeof(out.order));
    }
    state.protocolVersion = header.version;
    state.lastClientRequestId = header.clientRequestId;
    return true;
}

// A fixed-width wire field, bounded. strnlen so an unterminated field stops at
// the struct boundary instead of reading into whatever follows.
static std::string_view wireField(const char* p, size_t cap) {
    return std::string_view(p, ::strnlen(p, cap));
}

// PROTO-1: decodeFrame memcpy's the OrderRequest off the wire, so its enum
// fields hold whatever byte the client sent. MatchingEngine::submitOrder
// range-checks those for every ingress; the bool cannot wait that long.
//
// A bool field laid over a raw wire byte. Loading it when the byte is not 0 or
// 1 is UB — in practice clang truncated 2 to false and a hidden order showed
// in the public book. Read the byte instead: any non-zero value means set.
static bool wireFlag(const bool& field) {
    uint8_t byte;
    std::memcpy(&byte, &field, sizeof(byte));
    return byte != 0;
}

bool TcpGateway::handleLogin(int fd, ClientState& state,
                             const GatewayLoginRequest& login) {
    GatewayResponse resp{};
    resp.orderId      = 0;
    resp.rejectReason = RejectReason::None;

    if (!auth_ || !auth_->enabled()) {
        // Say so explicitly rather than letting authenticate() fail against an
        // empty store. A client that thinks it is authenticating to a gateway
        // that enforces nothing is a misconfiguration worth surfacing at the
        // first connection, not at the first incident.
        resp.type = GatewayResponse::Type::Error;
        std::snprintf(resp.errorMessage, sizeof(resp.errorMessage),
                      "gateway has no credential store configured");
        sendResponse(fd, resp);
        return false;
    }

    const std::string_view user = wireField(login.user, sizeof(login.user));
    AuthorizedIdentity id =
        auth_->authenticate(user, wireField(login.secret, sizeof(login.secret)),
                            state.addr.sin_addr.s_addr);

    if (!id.valid()) {
        // One attempt per connection: the client must reconnect to try again,
        // which puts the accept path's cost and the IP allow-list in front of
        // an online guessing loop.
        // The address, for the operator: a good secret from the wrong one
        // (a credential's `from=`) reads the same to the client as a bad secret.
        char remote[INET_ADDRSTRLEN] = {};
        inet_ntop(AF_INET, &state.addr.sin_addr, remote, sizeof(remote));
        obSink().log(obEvent("gateway_login_rejected", LogSeverity::Warn)
                         .kv("user", user)
                         .kv("remote", remote));
        resp.type = GatewayResponse::Type::Error;
        std::snprintf(resp.errorMessage, sizeof(resp.errorMessage),
                      "login rejected");
        sendResponse(fd, resp);
        return false;
    }

    if (state.identity.valid() && state.identity.dropCopy())
        dropCopySessions_.fetch_sub(1, std::memory_order_relaxed);
    unindex(fd, state);   // a second login replaces the first
    state.identity = std::move(id);
    indexIdentity(fd, state);
    state.lastActivity = std::chrono::steady_clock::now();   // its idle clock starts here
    // A drop copy always gets its reports tagged: they are many participants'.
    state.tagged = state.identity.dropCopy();
    state.replays.clear();
    if (state.identity.dropCopy()) dropCopySessions_.fetch_add(1, std::memory_order_relaxed);
    obSink().log(obEvent("gateway_login_ok")
                     .kv("user", state.identity.user())
                     .kv("drop_copy", (long long)state.identity.dropCopy())
                     .kv("participants", (long long)state.identity.allowed().size()));

    resp.type = GatewayResponse::Type::Ack;
    resp.sequenceId = term_;
    sendResponse(fd, resp);
    return true;
}

// The bytes refreshed the idle clock when they arrived (handleClientData); what
// is left is the answer. sendResponse puts it behind any still waiting.
void TcpGateway::handleHeartbeat(int fd, const ClientState& state) {
    GatewayResponse resp{};
    resp.type = GatewayResponse::Type::Ack;
    if (!refreshesIdleClock(state)) {
        resp.type = GatewayResponse::Type::Error;
        std::snprintf(resp.errorMessage, sizeof(resp.errorMessage),
                      "not logged in; send a login frame first");
    }
    sendResponse(fd, resp);
}

// A newer primary exists. An answer still waiting here is never given, and this
// one takes its place behind it, so a client that matches answers by order does
// not read it as an earlier request's.
void TcpGateway::refuseDeposed(int fd, const DecodedFrame& frame) {
    GatewayResponse resp{};
    resp.type = GatewayResponse::Type::Error;
    if (frame.kind == DecodedFrame::Kind::Order) {
        resp.orderId = frame.order.orderId;
        resp.rejectReason = RejectReason::EngineStopped;
    }
    std::snprintf(resp.errorMessage, sizeof(resp.errorMessage),
                  "this node is no longer the primary; reconnect");
    sendResponse(fd, resp);
}

// A resume is answered at once; the reports it asks for follow from
// pumpReplays(), so the Ack always comes first. The end it reads is the stored
// one: reports released and not yet synced (released_, syncing_) are past it,
// and go out when their sync ends, live if the session then has no replay of
// that participant, else skipped for it and read back by the replay.
void TcpGateway::handleResume(int fd, ClientState& state, const GatewayResumeRequest& req) {
    GatewayResponse resp{};
    resp.type = GatewayResponse::Type::Error;
    const ParticipantId p = req.participant;
    const char* refusal = nullptr;
    if (!auth_ || !auth_->enabled()) {
        // Decision: with auth off a session only claims a participant, and a
        // claim is no reason to hand it that participant's history.
        refusal = "resume needs participant authentication";
    } else if (!state.identity.valid()) {
        refusal = "not logged in; send a login frame first";
    } else if (p >= kMaxParticipants || !state.identity.covers(p)) {
        refusal = "credential does not cover the requested participant";
    } else if (!store_) {
        refusal = "no report store on this gateway: nothing to resume";
    } else if (store_->failed()) {
        refusal = "report store failed; restart required";
    }
    if (refusal) {
        std::snprintf(resp.errorMessage, sizeof(resp.errorMessage), "%s", refusal);
        sendResponse(fd, resp);
        return;
    }
    const uint64_t end = store_->last(p);
    if (req.afterSeq > end) {
        std::snprintf(resp.errorMessage, sizeof(resp.errorMessage),
                      "resume point %llu is beyond the end of participant %llu's stream (%llu)",
                      static_cast<unsigned long long>(req.afterSeq),
                      static_cast<unsigned long long>(p), static_cast<unsigned long long>(end));
        sendResponse(fd, resp);
        return;
    }
    state.tagged = true;
    std::erase_if(state.replays, [p](const ClientState::Replay& r) { return r.participant == p; });
    if (req.afterSeq < end) state.replays.push_back({p, req.afterSeq + 1});
    resumesServed_.fetch_add(1, std::memory_order_relaxed);
    obSink().log(obEvent("gateway_resume")
                     .kv("user", state.identity.user())
                     .kv("participant", (long long)p)
                     .kv("after", (unsigned long long)req.afterSeq)
                     .kv("end", (unsigned long long)end));
    resp.type = GatewayResponse::Type::Ack;
    resp.sequenceId = end;
    sendResponse(fd, resp);
}

void TcpGateway::processMessage(int fd, ClientState& state, const OrderRequest& wireReq) {
    // MIDS-7: with auth off a participant id is only a claim, and the top of
    // its range holds the engine's sentinels (kKillAllParticipants is one).
    // No real participant is at or above kMaxParticipants, so nothing there
    // is forwarded, whatever the request type.
    const char* outOfRange = nullptr;
    if (wireReq.participantId >= kMaxParticipants) {
        outOfRange = "participant id out of range";
    } else if (wireReq.orderId > kMaxClientOrderId) {
        outOfRange = "order id out of range";
    }
    if (outOfRange) {
        GatewayResponse refused{};
        refused.type = GatewayResponse::Type::Error;
        refused.orderId = wireReq.orderId;
        refused.rejectReason = RejectReason::InvalidFieldValue;
        std::snprintf(refused.errorMessage, sizeof(refused.errorMessage), "%s", outOfRange);
        sendResponse(fd, refused);
        return;
    }
    // MIDS-3: from here on the order id is the participant's, not the venue's.
    OrderRequest req = wireReq;
    req.orderId = gatewayOrderId(wireReq.participantId, wireReq.orderId);

    // H7: req.participantId is a claim the client makes about itself. With a
    // credential store configured, the session has to have logged in and the
    // credential has to cover the participant being claimed — otherwise any
    // connection that reaches this port could trade on another firm's account
    // or, through Type::KillSwitch below, halt their trading outright.
    //
    // Order ownership on Cancel/Modify/CancelReplace IS enforced, ~30 lines
    // below: `requester` is threaded into submitCancel/submitModify/
    // submitCancelReplace and OrderBook::ownedBy compares it against the
    // resting order's participantId.
    //
    // This comment used to say that was "still open". It was accurate when
    // written and became false when the requester was threaded through, and a
    // comment confidently announcing an open vulnerability in the security
    // surface is the worst place in a codebase to leave one: it sends an
    // auditor chasing a closed finding and spends the credibility every other
    // comment here is relying on.
    if (auth_ && auth_->enabled()) {
        const char* denial = nullptr;
        if (!state.identity.valid()) {
            denial = "not logged in; send a login frame first";
        } else if (state.identity.dropCopy()) {
            denial = "a drop-copy session sends no orders";
        } else if (!state.identity.permits(req.participantId)) {
            denial = "credential does not cover the requested participant";
        }
        if (denial) {
            obSink().log(obEvent("gateway_unauthorized_request", LogSeverity::Warn)
                             .kv("user", state.identity.valid()
                                             ? std::string_view(state.identity.user())
                                             : std::string_view("-"))
                             .kv("claimed_participant", (long long)req.participantId)
                             .kv("request_type", (long long)static_cast<int>(req.type)));
            GatewayResponse denied{};
            denied.type = GatewayResponse::Type::Error;
            denied.orderId = wireReq.orderId;
            denied.rejectReason = RejectReason::None;
            std::snprintf(denied.errorMessage, sizeof(denied.errorMessage), "%s", denial);
            sendResponse(fd, denied);
            return;
        }
    }

    // With auth off the claim is all there is: this session hears that
    // participant's execution reports.
    // By value: OrderRequest is packed, so a reference to one of its fields
    // (std::find's argument, a ?: of two lvalues) is a misaligned reference.
    const ParticipantId participant = req.participantId;
    if (!(auth_ && auth_->enabled()) &&
        std::find(state.claimed.begin(), state.claimed.end(), participant) ==
            state.claimed.end()) {
        state.claimed.push_back(participant);
        indexParticipant(fd, participant);
    }

    // A store that failed withholds every report from then on, so nothing new
    // is taken whose outcome nobody could be told (as a halted journal).
    if (store_ && store_->failed()) {
        GatewayResponse refused{};
        refused.type = GatewayResponse::Type::Error;
        refused.orderId = wireReq.orderId;
        std::snprintf(refused.errorMessage, sizeof(refused.errorMessage),
                      "report store failed; restart required");
        sendResponse(fd, refused);
        return;
    }

    // Without a quorum requests wait, and a session that leaves gives up its place
    // under kMaxWaitingAnswers but not what it had the book do.
    if (commit_ && heldItems_ >= maxHeld_) [[unlikely]] {
        sendResponse(fd, answerTo(wireReq.orderId,
                                  SubmitResult::rejected(RejectReason::QueueBackpressure)));
        return;
    }

    SubmitResult result = SubmitResult::rejected(RejectReason::EngineStopped);

    // Ownership enforcement is only meaningful once the identity is verified.
    // With auth off, req.participantId is an unchecked claim, so enforcing
    // against it buys nothing and would reject clients that never filled the
    // field in — the check above has already established which case this is.
    const ParticipantId requester =
        (auth_ && auth_->enabled()) ? participant : kAnyParticipant;

    switch (req.type) {
        case OrderRequest::Type::NewOrder:
            result = engine_.submitOrder(req.symbolId, req.orderId, req.participantId,
                                         req.side, req.price, req.qty, req.orderType,
                                         req.stopPrice, req.displayQty, req.tif, req.expiryTime,
                                         req.stopLimitPrice, req.pegType, req.pegOffset,
                                         req.trailAmount, req.minQty, wireFlag(req.hidden));
            break;
        case OrderRequest::Type::Cancel:
            result = engine_.submitCancel(req.symbolId, req.orderId, requester);
            break;
        case OrderRequest::Type::Modify:
            result = engine_.submitModify(req.symbolId, req.orderId, req.newQty, requester);
            break;
        case OrderRequest::Type::CancelReplace:
            result = engine_.submitCancelReplace(req.symbolId, req.orderId,
                                                req.newPrice, req.newQty, requester);
            break;
        case OrderRequest::Type::KillSwitch:
            engine_.killSwitch(req.participantId);
            result = SubmitResult::accepted(0);
            break;
        default:
            result = SubmitResult::rejected(RejectReason::InvalidQuantity);
            break;
    }

    // An async engine has only queued the request. Its answer must wait until
    // the request has run and the journal holds it: kill -9 after an Ack loses
    // nothing, and a write the journal refused answers Error (JournalHalted).
    // An Ack does NOT mean the book took the order: a reject the worker
    // decides (post-only, FOK, a cancel of an unknown id) still answers Ack,
    // and the session hears the outcome as a report (roadmap 1.9-I7).
    //
    // With execution reports (OrderEngine) this thread does not wait (D7): the
    // answer waits in the session's owed queue until a synced step end of the
    // request's worker covers it (pumpReports), and this thread goes on to
    // the next frame and every other session. Without them there is no step
    // end to wait for, and it waits out the drain as it always did.
    //
    // The kill switch drains every worker inside killSwitch() already; it is
    // answered once the journal is synced, from this thread (rare).
    // The halt check runs on a sync engine too: its kill switch has no result
    // of its own, and on a halted journal it cancels nothing (DA-1).
    const bool kill = req.type == OrderRequest::Type::KillSwitch;
    const bool deferred = engine_.isAsync() && reports_ && result.isAccepted() && !kill;
    const auto owe = [&] {
        ClientState::Owed answer;
        answer.waiting = true;
        answer.answerNo = ++state.answersOwed;
        answer.resp = answerTo(wireReq.orderId, result);
        answer.clientRequestId = state.lastClientRequestId;
        answer.version = state.protocolVersion;
        state.owed.push_back(answer);
        ++state.waiting;
        return answer.answerNo;
    };
    if (deferred) {
        const size_t worker = engine_.workerOf(req.symbolId);
        if (worker >= awaited_.size()) {
            awaited_.resize(worker + 1);
            syncedThrough_.resize(worker + 1, 0);
            syncedDurable_.resize(worker + 1, 1);
        }
        const uint64_t answerNo = owe();
        // Its exact position: a report of it may pass this session's later
        // answers (sendResponse), so its own must be out by its step end.
        awaited_[worker].push_back(
            {fd, state.connId, answerNo, MatchingEngine::lastQueuedEnd()});
        // Already covered: a step end this thread has seen ran it (it cannot
        // have, as the event thread pumps no step end in between, but nothing
        // must wait for a step end that has been).
        if (awaited_[worker].back().target <= syncedThrough_[worker])
            releaseAnswers(worker, syncedThrough_[worker], syncedDurable_[worker] != 0);
        if (state.waiting >= kMaxWaitingAnswers && !state.readsPaused)
            setReadInterest(fd, state, false);
        return;
    }
    if (result.isAccepted()) {
        if (engine_.isAsync()) {
            engine_.waitForDrain();
            if (kill && reports_ && !engine_.syncJournalForReports())
                result = SubmitResult::rejected(RejectReason::JournalHalted);
        }
        if (const Journal* j = engine_.getJournal(); j && j->halted()) {
            result = SubmitResult::rejected(RejectReason::JournalHalted);
        }
    }
    if (commit_ && result.isAccepted()) {   // the kill, synced: a quorum has yet to take it
        const uint64_t answerNo = owe();
        awaitedCommit_.push_back({fd, state.connId, answerNo, engine_.durableIndex()});
        if (state.waiting >= kMaxWaitingAnswers && !state.readsPaused)
            setReadInterest(fd, state, false);
        pumpReports();
        return;
    }
    sendResponse(fd, answerTo(wireReq.orderId, result));
    // The request has run (waitForDrain above): its reports follow its answer.
    if (engine_.isAsync()) pumpReports();
}

// The Ack or Error for a request: the client's own order id, and the reason as
// the client may see it.
GatewayResponse TcpGateway::answerTo(OrderId clientId, const SubmitResult& result) {
    GatewayResponse resp{};
    resp.orderId = clientId;
    // Collapse NotOrderOwner into OrderNotFound before the raw enum byte goes
    // out: this field IS the wire value, so leaking the distinction here would
    // undo the point of keeping them separate internally.
    resp.rejectReason = clientVisibleReason(result.rejectReason);
    resp.sequenceId = result.sequenceId;
    if (result.isAccepted()) {
        resp.type = GatewayResponse::Type::Ack;
    } else {
        resp.type = GatewayResponse::Type::Error;
        std::snprintf(resp.errorMessage, sizeof(resp.errorMessage),
                      "Rejected: %s",
                      rejectReasonToString(clientVisibleReason(result.rejectReason)));
    }
    return resp;
}

// ─── Execution reports ──────────────────────────────────────────────────────

void TcpGateway::enableExecutionReports(size_t queueSlots) {
    if (reports_) return;
    if (queueSlots == 0 || (queueSlots & (queueSlots - 1)) != 0)
        throw std::invalid_argument("TcpGateway: report queue slots must be a power of two");
    reports_ = std::make_unique<MpscQueue<Report>>(queueSlots);
    // A pipe for work: without it the loop would find a finished sync only at
    // its 10 ms poll timeout. Opened here, before the workers run, since a
    // sweep's step end can wake the loop before start(). Kept open until the
    // destructor, so a thread that wakes a stopped gateway writes into a pipe
    // nobody reads, never a closed fd.
    if (pipe(wakePipe_) == 0) {
        setNonBlocking(wakePipe_[0]);
        setNonBlocking(wakePipe_[1]);
    }
    for (SymbolId sym : engine_.symbolIds()) {
        OrderBook* book = engine_.getOrderBook(sym);
        if (!book) continue;
        auto tap = std::make_unique<BookTap>();
        tap->gw = this;
        tap->symbol = sym;
        tap->book = book;
        tap->downstream = book->eventListener();
        // Orders already resting (replayed) report their fills from where
        // they stand. The workers have not started, so the walk is safe.
        book->forEachOrder([&](const Order& o) {
            builder_.rest(sym, o.id, o.cumQty, o.remainingQty);
        });
        book->setEventListener(tap.get());
        taps_.push_back(std::move(tap));
    }
    engine_.setStepEndHook([this](size_t worker) { onStepEnd(worker); });
}

// Worker thread. A sync engine runs on the caller's thread with no step end,
// so it keeps its listener as it was and gets no reports.
template <typename E>
void TcpGateway::capture(BookTap& tap, Report::Kind kind, const E& e) {
    if (!engine_.isAsync()) {
        if (!tap.downstream) return;
        if constexpr (std::is_same_v<E, Trade>) tap.downstream->onTrade(e);
        else if constexpr (std::is_same_v<E, OrderUpdate>) tap.downstream->onOrderUpdate(e);
        else if constexpr (std::is_same_v<E, MarketDataUpdate>) tap.downstream->onMarketData(e);
        else if constexpr (std::is_same_v<E, BookVisibleUpdate>) tap.downstream->onBookVisible(e);
        else if constexpr (std::is_same_v<E, UncrossReport>) tap.downstream->onUncross(e);
        else tap.downstream->onTradingState(e);
        return;
    }
    Report r;
    r.kind = kind;
    r.worker = static_cast<uint32_t>(engine_.workerOf(tap.symbol));
    r.symbol = tap.symbol;
    r.downstream = tap.downstream;
    r.event = e;
    if (ordered_) {
        MatchingEngine::RecordRef record = engine_.currentRecord();
        if constexpr (std::is_same_v<E, OrderUpdate>) {
            // A cancel's record causes no refusal: that is of the order whose
            // admission came after an expiry (a peg with nothing left to follow).
            if (record.index == 0 || (record.cancel && e.status == OrderStatus::Rejected))
                record = engine_.recordOutcome(tap.symbol, e);
        }
        r.index = record.index;
        r.time = record.time;
        r.control = engine_.stepRecords().control;
        enqueueOrdered(r);
        return;
    }
    if (reports_->push(r)) return;
    reportsDropped_.fetch_add(1, std::memory_order_relaxed);
    // The feed behind this book has a hole: resync it (queueResyncs).
    if (tap.downstream && !tap.resync.exchange(true, std::memory_order_acq_rel))
        booksAwaitingResync_.fetch_add(1, std::memory_order_relaxed);
}

// Worker thread, after each request: its events and its answer are
// releasable once the journal has what produced them. A synced step end
// covers every request this worker ran before it.
//
// Group commit (D7): under a journal that batches, a step end whose worker
// already has its next request queued defers its sync to that request's, at
// most kMaxDeferredSyncs in a row, so requests that arrive together share one
// sync; a lone request syncs at once. Immediate synced each append already.
// The event thread is woken at the end of a burst and every kMaxDeferredSyncs
// step ends within one, so a pass carries many requests' answers and reports
// (and the ITCH feed packs a pass's messages into shared datagrams).
//
// A lost StepEnd (full queue) merges this request's events into the next
// synced one's, which is later, never earlier. A lost synced one is filed in
// lost_, so the answers it covers are not left waiting for a step end that
// may never come.
void TcpGateway::onStepEnd(size_t worker) {
    thread_local uint32_t steps = 0;   // this worker's step ends since it last woke us
    Report r;
    r.kind = Report::Kind::StepEnd;
    r.worker = static_cast<uint32_t>(worker);
    r.taken = engine_.requestsTaken(worker);
    const Journal* journal = engine_.getJournal();
    const bool batching = journal && journal->syncPolicy() != Journal::SyncPolicy::Immediate;
    const bool more = engine_.moreQueued(worker);
    ++steps;
    if (!(batching && more && steps < kMaxDeferredSyncs)) {
        r.synced = true;
        r.durable = engine_.syncJournalForReports();
    }
    // A snapshot only at a durable step end, and that sync covers every change
    // the cut shows: in async mode only this worker changes its books, each
    // request journals what it changed before it returns, and this is between
    // two of them.
    if (r.synced && r.durable && booksAwaitingResync_.load(std::memory_order_acquire) != 0)
        queueResyncs(worker);
    if (stepEndWindow_) [[unlikely]] stepEndWindow_(worker);
    if (ordered_) {
        const MatchingEngine::StepRecords step = engine_.stepRecords();
        r.first = step.first;
        // Halted: nothing this step did may be answered as durable.
        r.index = journal && journal->halted() ? MatchingEngine::kNeverDurable : step.last;
        r.control = step.control;
        enqueueOrdered(r);
        // Before the wake below, so the pass it brings finds the step closed.
        engine_.closeStep(worker);
    } else if (!reports_->push(r)) {
        reportsDropped_.fetch_add(1, std::memory_order_relaxed);
        if (r.synced && running_.load(std::memory_order_acquire)) {
            std::lock_guard<std::mutex> lock(lostMu_);
            lost_.push_back({r.worker, r.taken, r.durable});
            stepEndsLost_.fetch_add(1, std::memory_order_release);
        }
    }
    if (r.synced && (!more || steps >= kMaxDeferredSyncs)) {
        steps = 0;
        wakeForWork();
    }
}

// Only this worker emits this book's events (in async mode only the owning
// worker mutates a book, the session-end DAY sweep included), and it is here,
// between requests, so they are in program order with this call: nothing of the
// book can be queued between the cut and the snapshot. The lock is the one
// displayedSnapshotLocked reads under.
// ponytail: scans every tap while any book awaits; a per-worker list if a
// deployment lists enough symbols for the scan to show.
void TcpGateway::queueResyncs(size_t worker) {
    for (const auto& tap : taps_) {
        if (!tap->resync.load(std::memory_order_acquire) ||
            engine_.workerOf(tap->symbol) != worker)
            continue;
        tap->book->withBookLock([&] {
            Report s;
            s.kind = Report::Kind::Snapshot;
            s.worker = static_cast<uint32_t>(worker);
            s.downstream = tap->downstream;
            s.event = tap->book->displayedSnapshotLocked();
            if (!reports_->push(s)) {   // still marked: the next durable step end retries
                reportsDropped_.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            tap->resync.store(false, std::memory_order_release);
            booksAwaitingResync_.fetch_sub(1, std::memory_order_relaxed);
            snapshotsQueued_.fetch_add(1, std::memory_order_relaxed);
        });
    }
}

TcpGateway::Lane& TcpGateway::lane(size_t worker) {
    std::call_once(lanesOnce_, [this] {
        laneCount_ = engine_.workerCount();
        lanes_ = std::make_unique<Lane[]>(laneCount_);
    });
    return lanes_[worker];
}

// Worker thread. A report dropped here would shift every later number of its
// stream away from what a replay gives, so a full queue spills. What it can
// hold is what the workers were asked to do and the event thread has not yet
// told: at most kMaxWaitingAnswers requests per session, and the sweeps.
void TcpGateway::enqueueOrdered(Report& r) {
    Lane& l = lane(r.worker);
    // An event of no record (a halted journal's, a kNeverDurable step end) never
    // goes under one already handed over: a lane is in index order.
    l.lastIndex = r.index = std::max(r.index, l.lastIndex);
    if (l.spilling.load(std::memory_order_acquire) || !reports_->push(r)) {
        std::lock_guard<std::mutex> lock(l.mu);
        if (!l.spilling.load(std::memory_order_relaxed)) {
            l.spillFrom = l.pushed.load(std::memory_order_relaxed);
            l.spilling.store(true, std::memory_order_release);
        }
        l.spill.push_back(r);
    }
    l.pushed.store(l.pushed.load(std::memory_order_relaxed) + 1, std::memory_order_release);
}

void TcpGateway::take(Lane& l, Report& r) {
    ++l.popped;
    l.seenIndex = r.index;
    l.inControl = r.control && r.kind != Report::Kind::StepEnd;
    if (r.kind == Report::Kind::StepEnd) {
        l.endedIndex = r.index;
        l.steps.push_back({r.first, r.index, r.taken, r.synced, r.durable});
    } else {
        l.events.push_back(std::move(r));
    }
}

void TcpGateway::takeOrdered() {
    Report r;
    while (reports_->pop(r)) take(lane(r.worker), r);
    lane(0);   // laneCount_ is set
    for (size_t w = 0; w < laneCount_; ++w) {
        Lane& l = lanes_[w];
        if (!l.spilling.load(std::memory_order_acquire)) continue;
        std::vector<Report> spilled;
        {
            std::lock_guard<std::mutex> lock(l.mu);
            // What it queued before it spilled comes first; a slot another
            // worker has claimed and not filled can still hide some of that.
            if (l.popped != l.spillFrom) continue;
            spilled.swap(l.spill);
            l.spilling.store(false, std::memory_order_release);
        }
        for (Report& s : spilled) take(l, s);
    }
    if (takenWindow_) [[unlikely]] takenWindow_();
    releaseInJournalOrder();
}

// Journal order. The watermark is the first index some event not yet taken, or
// not yet allowed out, may still have; everything below it is here, durable, and
// goes out merged by index. It is the least of:
//   - the first record not known durable;
//   - each worker's open step: its first record (its latest for a sweep, whose
//     earlier records' events are all handed over). A worker between requests
//     has none, so an idle one holds nobody;
//   - for a worker that has handed over more than was taken, what the last item
//     taken leaves possible;
//   - the first record of an ended step that is not all durable: a request's
//     answer goes out before its reports, and it is not answered yet.
// Durable is read first: a record it covers was open before it was durable
// (MatchingEngine::Step), so its step is seen open, or closed, and then what it
// handed over is counted in `pushed`.
//
// Answers do not wait for the watermark, only for their own step to be durable,
// which another worker's sync can make it. The last worker to close a step wakes
// this thread, so what an open step held never waits for further traffic.
//
// With a commit point "durable" above is "committed": releasePoint, the one place
// that decides what may be told (setCommitPoint). A step the disk refused is still
// told by the local disk alone, after every step before it that the disk took.
// A deposed node releases nothing more; what it holds dies with the process.
//
// Once the journal halts, the watermark stops at the first step it refused:
// what is durable past that is told by the restart that replays it.
void TcpGateway::releaseInJournalOrder() {
    constexpr uint64_t kNever = MatchingEngine::kNeverDurable;
    if (deposed()) return;
    const uint64_t durable = engine_.durableIndex();
    const uint64_t point = releasePoint(durable);
    uint64_t watermark = point + 1;
    for (size_t w = 0; w < laneCount_; ++w) {
        const Lane& l = lanes_[w];
        if (const uint64_t open = engine_.openRecord(w)) watermark = std::min(watermark, open);
        if (l.pushed.load(std::memory_order_acquire) == l.popped) continue;
        watermark = std::min(watermark, l.inControl ? l.seenIndex
                                                    : l.endedIndex + (l.endedIndex != kNever));
    }
    for (size_t w = 0; w < laneCount_; ++w) {
        Lane& l = lanes_[w];
        while (!l.steps.empty() && l.steps.front().last <= point) {
            releaseAnswers(w, l.steps.front().taken, true);
            l.steps.pop_front();
        }
        // A refused sync answers for every step it covers, once none before it
        // is on disk and waiting for a quorum.
        const auto refused =
            !l.steps.empty() && l.steps.front().last <= durable
                ? l.steps.rend()
                : std::find_if(l.steps.rbegin(), l.steps.rend(),
                               [](const Mark& m) { return m.synced && !m.durable; });
        if (refused != l.steps.rend()) {
            const uint64_t through = refused->taken;
            releaseAnswers(w, through, false);
            haltedAt_ = std::min(haltedAt_, durable + 1);
            while (!l.steps.empty()) {
                const Mark m = l.steps.front();
                l.steps.pop_front();
                if (m.first != 0) haltedAt_ = std::min(haltedAt_, m.first);
                if (m.synced && !m.durable && m.taken >= through) break;
            }
        }
        if (!l.steps.empty() && l.steps.front().first != 0)
            watermark = std::min(watermark, l.steps.front().first);
    }
    watermark = std::min(watermark, haltedAt_);
    // ponytail: a scan of the workers per record; a heap if one runs many.
    for (;;) {
        Lane* next = nullptr;
        for (size_t w = 0; w < laneCount_; ++w) {
            Lane& l = lanes_[w];
            if (!l.events.empty() && l.events.front().index < watermark &&
                (!next || l.events.front().index < next->events.front().index))
                next = &l;
        }
        if (!next) break;
        const uint64_t index = next->events.front().index;
        // Between two records only: a flush is marked with the last whole one.
        releasedThrough_ = std::max(releasedThrough_, index - (index != 0));
        if (released_.size() >= kMaxReleasedPerSync) releaseReports();
        while (!next->events.empty() && next->events.front().index == index) {
            deliver(next->events.front());
            next->events.pop_front();
        }
    }
    if (watermark != 0) releasedThrough_ = std::max(releasedThrough_, watermark - 1);
    if (commit_) {
        while (!awaitedCommit_.empty() && awaitedCommit_.front().target <= point) {
            const Awaited a = awaitedCommit_.front();
            awaitedCommit_.pop_front();
            settleAnswer(a.fd, a.connId, a.answerNo, RejectReason::None);
        }
        noteCommitState(durable, point);
    }
    if (haltedAt_ == kNever) return;
    for (size_t w = 0; w < laneCount_; ++w)
        while (!lanes_[w].events.empty() && lanes_[w].events.back().index >= haltedAt_) {
            lanes_[w].events.pop_back();
            reportsWithheld_.fetch_add(1, std::memory_order_relaxed);
        }
}

// What a node without a quorum shows of itself, and what it holds.
void TcpGateway::noteCommitState(uint64_t durable, uint64_t point) {
    heldItems_ = 0;
    size_t answers = awaitedCommit_.size();
    for (size_t w = 0; w < laneCount_; ++w) heldItems_ += lanes_[w].events.size() + lanes_[w].steps.size();
    for (const auto& q : awaited_) answers += q.size();
    const auto now = std::chrono::steady_clock::now();
    if (point != lastPoint_ || durable <= point) {
        lastPoint_ = point;
        pointMovedAt_ = now;
    }
    uncommitted_.store(durable - point, std::memory_order_relaxed);
    answersWaiting_.store(answers, std::memory_order_relaxed);
    commitStalledMs_.store(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                     now - pointMovedAt_).count()),
                           std::memory_order_relaxed);
}

// The checkpoint's thread, before it drops the records through `index`, which a
// quorum has (MatchingEngine::checkpointInternal).
bool TcpGateway::storeReportsThrough(uint64_t index) {
    engine_.syncDurableIndex();
    while (storedThrough_.load(std::memory_order_acquire) < index) {
        const Journal* j = engine_.getJournal();
        if (store_->failed() || !j || j->halted() || deposed()) return false;
        if (std::unique_lock<std::mutex> standIn(standInMu_, std::try_to_lock);
            standIn && !running_) {
            // No event thread. Before start(), skip this checkpoint. After
            // stop(), do its work here (a sweep or a session change since), for
            // the reports alone: the market-data feed has ended its session.
            if (!stopped_) return false;
            pumpReports();
            if (!drainReportStore()) {
                stopCutShort_ = true;   // stop() is not done after all
                return false;
            }
        } else {
            wakeForWork();
        }
        if (storedThrough_.load(std::memory_order_acquire) >= index) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return store_->fileIsThere();   // stored in a file a restart does not find is not stored
}

void TcpGateway::pumpReports() {
    if (!reports_) return;
    if (ordered_) return takeOrdered();
    Report r;
    while (reports_->pop(r)) {
        if (r.worker >= held_.size()) held_.resize(r.worker + 1);
        std::vector<Report>& held = held_[r.worker];
        if (r.kind != Report::Kind::StepEnd) {
            held.push_back(std::move(r));
            continue;
        }
        if (!r.synced) continue;        // the worker's next synced one covers these
        // Answers first: a request's reports never precede its answer.
        releaseAnswers(r.worker, r.taken, r.durable);
        if (r.durable) {
            for (const Report& e : held) deliver(e);
        } else {
            // The journal refused this request: nobody may hear about it.
            reportsWithheld_.fetch_add(held.size(), std::memory_order_relaxed);
        }
        held.clear();
    }
    // No reaping here: processMessage() calls this while feedBytes() still
    // holds its session. The event loop reaps between passes. Nor, with a
    // report store, sending: the reports wait in released_ for the pass's one
    // releaseReports(), so the requests a pass runs share one sync.
}

void TcpGateway::releaseAnswers(size_t worker, uint64_t taken, bool durable) {
    if (worker >= awaited_.size()) {
        awaited_.resize(worker + 1);
        syncedThrough_.resize(worker + 1, 0);
        syncedDurable_.resize(worker + 1, 1);
    }
    if (taken > syncedThrough_[worker]) {
        syncedThrough_[worker] = taken;
        syncedDurable_[worker] = durable;
    }
    std::deque<Awaited>& q = awaited_[worker];
    while (!q.empty() && q.front().target <= taken) {
        const Awaited a = q.front();
        q.pop_front();
        settleAnswer(a.fd, a.connId, a.answerNo,
                     durable ? RejectReason::None : RejectReason::JournalHalted);
    }
}

void TcpGateway::settleAnswer(int fd, uint64_t connId, uint64_t answerNo, RejectReason refused) {
    auto it = clients_.find(fd);
    if (it == clients_.end() || it->second.connId != connId) return;   // gone
    ClientState& state = it->second;
    for (ClientState::Owed& o : state.owed) {
        if (!o.waiting || o.answerNo != answerNo) continue;
        o.waiting = false;
        --state.waiting;
        if (refused != RejectReason::None)
            o.resp = answerTo(o.resp.orderId, SubmitResult::rejected(refused));
        break;
    }
    flushOwed(fd, state);
}

void TcpGateway::flushOwed(int fd, ClientState& state) {
    while (!state.owed.empty() && !state.owed.front().waiting) {
        const ClientState::Owed& o = state.owed.front();
        writeResponse(fd, state, o.resp, o.version, o.clientRequestId,
                      o.hasStream ? &o.stream : nullptr);
        state.owed.pop_front();
    }
    // Read again once half the cap has gone out (resumePausedReads, after the
    // pump: feeding frames can remove a session).
    if (state.readsPaused && state.waiting <= kMaxWaitingAnswers / 2) resumeReads_.push_back(fd);
}

// stop(), after the loop's last pass: every request the loop read and queued
// (D7) is answered before its session closes. The workers run what is queued
// (OrderEngine stops the gateway before the engine), one sync covers it, and
// the answers and reports go out; a refused sync answers Error, as anywhere.
// False: a worker did not finish. Only what the workers had synced and handed
// over is then answered, and the journal is not touched: that worker may be
// inside its sync, holding the journal's mutex.
bool TcpGateway::answerWhatWasRead() {
    if (!reports_ || !engine_.isAsync()) return true;
    const bool drained = awaitStop(/*loop=*/false);
    pumpReports();
    releaseLostStepEnds();
    if (!drained) return false;
    const bool durable = engine_.syncJournalForReports();
    if (commit_) {
        // Whatever a quorum does not take in time is not answered: its client
        // asks the next primary (docs/HighAvailability.md 7).
        (void)engine_.awaitCommitted(engine_.durableIndex());
        pumpReports();
        return true;
    }
    for (size_t w = 0; w < awaited_.size(); ++w)
        releaseAnswers(w, engine_.requestsTaken(w), durable);
    if (ordered_) pumpReports();   // what that sync made durable
    return true;
}

// Only requests queued before the call count as progress: the expiry sweep gives
// every worker another each second, wedged neighbour or not.
bool TcpGateway::awaitStop(bool loop) {
    if (!engine_.isAsync()) return true;   // the loop is then the only worker: join it
    std::vector<uint64_t> targets(engine_.workerCount());
    for (size_t w = 0; w < targets.size(); ++w) targets[w] = engine_.requestsQueued(w);
    uint64_t lastLeft = std::numeric_limits<uint64_t>::max();
    auto movedAt = std::chrono::steady_clock::now();
    for (;;) {
        uint64_t left = 0;
        for (size_t w = 0; w < targets.size(); ++w)
            left += targets[w] - std::min(targets[w], engine_.requestsDone(w));
        if (loop ? loopEnded_.load(std::memory_order_acquire) : left == 0) return true;
        const auto now = std::chrono::steady_clock::now();
        if (left != lastLeft) {
            lastLeft = left;
            movedAt = now;
        } else if (now - movedAt >= stopWait_) {
            obSink().log(obEvent("gateway_stop_gave_up", LogSeverity::Error)
                             .kv("waited_ms", (long long)stopWait_.count())
                             .kv("requests_unfinished", (unsigned long long)left)
                             .kv("event_thread_ended", (long long)!loop));
            return false;
        }
        std::this_thread::sleep_for(std::chrono::microseconds(50));
    }
}

void TcpGateway::releaseLostStepEnds() {
    const uint64_t lost = stepEndsLost_.load(std::memory_order_acquire);
    if (lost == stepEndsLostSeen_) return;
    stepEndsLostSeen_ = lost;
    std::vector<LostStepEnd> files;
    {
        std::lock_guard<std::mutex> lock(lostMu_);
        files.swap(lost_);
    }
    for (const LostStepEnd& l : files) releaseAnswers(l.worker, l.taken, l.durable);
}

void TcpGateway::resumePausedReads() {
    std::vector<int> fds;
    fds.swap(resumeReads_);
    for (const int fd : fds) {
        auto it = clients_.find(fd);
        if (it == clients_.end() || !it->second.readsPaused ||
            it->second.waiting > kMaxWaitingAnswers / 2)
            continue;
        setReadInterest(fd, it->second, true);
        // Frames already read wait in the session's buffer; level-triggered
        // readiness brings the rest.
        if (!feedBytes(fd, it->second)) continue;   // removed
        if (it->second.writeBufOverflowed) removeClient(fd);
    }
}

void TcpGateway::deliver(const Report& r) {
    EventListener* down = stopped_ ? nullptr : r.downstream;   // storeReportsThrough
    switch (r.kind) {
    case Report::Kind::Trade: {
        const Trade& t = std::get<Trade>(r.event);
        if (down) down->onTrade(t);
        for (const Side side : {Side::Buy, Side::Sell}) {
            const auto report = builder_.fill(
                t, side == Side::Buy ? t.buyOrderId : t.sellOrderId, side, r.time);
            sendToParticipant(report.participant, report.resp);
        }
        break;
    }
    case Report::Kind::Update: {
        const OrderUpdate& u = std::get<OrderUpdate>(r.event);
        if (down) down->onOrderUpdate(u);
        const auto report = builder_.update(u, r.symbol, r.time);
        sendToParticipant(report.participant, report.resp);
        break;
    }
    case Report::Kind::MarketData:
        if (down) down->onMarketData(std::get<MarketDataUpdate>(r.event));
        break;
    case Report::Kind::BookVisible:
        if (down) down->onBookVisible(std::get<BookVisibleUpdate>(r.event));
        break;
    case Report::Kind::Uncross:
        if (down) down->onUncross(std::get<UncrossReport>(r.event));
        break;
    case Report::Kind::TradingState:
        if (down) down->onTradingState(std::get<TradingStateUpdate>(r.event));
        break;
    case Report::Kind::Snapshot:
        if (down) down->onBookSnapshot(std::get<BookSnapshotEvent>(r.event));
        break;
    case Report::Kind::StepEnd:
        break;
    }
}

ExecutionReports::Report ExecutionReports::fill(const Trade& t, OrderId own, Side side,
                                               uint64_t recordTime) {
    Leg& leg = legs_[t.symbolId][own];
    leg.cum += t.quantity;
    leg.leaves = leg.leaves > t.quantity ? leg.leaves - t.quantity : 0;

    Report report{gatewayOrderOwner(own), {}};
    GatewayResponse& resp = report.resp;
    resp.type = GatewayResponse::Type::TradeNotification;
    resp.orderId = clientOrderId(own);
    resp.sequenceId = t.sequenceNumber;
    resp.trade = t;
    if (recordTime != 0) resp.trade.timestamp = recordTime;
    // The contra side stays anonymous.
    if (side == Side::Buy) {
        resp.trade.buyOrderId = resp.orderId;
        resp.trade.sellOrderId = 0;
        resp.trade.sellerId = 0;
    } else {
        resp.trade.sellOrderId = resp.orderId;
        resp.trade.buyOrderId = 0;
        resp.trade.buyerId = 0;
    }
    resp.orderUpdate.orderId = resp.orderId;
    resp.orderUpdate.status = leg.leaves == 0 ? OrderStatus::Filled : OrderStatus::PartiallyFilled;
    resp.orderUpdate.filledQty = leg.cum;
    resp.orderUpdate.remainingQty = leg.leaves;
    resp.orderUpdate.lastFillPrice = t.price;
    resp.orderUpdate.timestamp = resp.trade.timestamp;
    resp.orderUpdate.sequenceNumber = t.sequenceNumber;
    return report;
}

// Whether `u` is the last the book says of an order it holds. A new order
// refused at admission is told Rejected under its id, which may be a live
// order's (a duplicate, or one refused before the duplicate check for its
// price or its risk). These two reasons refuse an order already Accepted; a
// rest outside the book's range does too, and its Cancelled follows.
static bool endsOrder(const OrderUpdate& u) {
    if (u.status != OrderStatus::Rejected) return isTerminalStatus(u.status);
    return u.rejectReason == RejectReason::FOKInsufficientLiquidity ||
           u.rejectReason == RejectReason::JournalHalted;
}

ExecutionReports::Report ExecutionReports::update(const OrderUpdate& u, SymbolId symbol,
                                                 uint64_t recordTime) {
    if (endsOrder(u)) legs_[symbol].erase(u.orderId);
    else if (u.status != OrderStatus::Rejected)
        legs_[symbol][u.orderId] = Leg{u.filledQty, u.remainingQty};
    Report report{gatewayOrderOwner(u.orderId), {}};
    GatewayResponse& resp = report.resp;
    resp.type = GatewayResponse::Type::OrderUpdateNotification;
    resp.orderId = clientOrderId(u.orderId);
    resp.rejectReason = clientVisibleReason(u.rejectReason);
    resp.sequenceId = u.sequenceNumber;
    resp.orderUpdate = u;
    resp.orderUpdate.orderId = resp.orderId;
    resp.orderUpdate.rejectReason = resp.rejectReason;
    if (recordTime != 0) resp.orderUpdate.timestamp = recordTime;
    return report;
}

bool TcpGateway::serves(const ClientState& state, ParticipantId p) const {
    if (auth_ && auth_->enabled()) return state.identity.covers(p);
    return std::find(state.claimed.begin(), state.claimed.end(), p) != state.claimed.end();
}

// With a store, a report takes its stream number here and waits until a store
// sync covers it (releaseReports).
void TcpGateway::sendToParticipant(ParticipantId p, const GatewayResponse& resp) {
    if (!store_) return sendReport(p, resp, 0);
    const uint64_t seq = store_->append(p, resp);
    if (seq == 0) {   // the store failed: nobody may hear what a restart cannot replay
        reportsWithheld_.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    released_.push_back({p, seq, resp});
    if (!ordered_ && released_.size() >= kMaxReleasedPerSync) releaseReports();
}

// A sync that has finished sends its reports, in release order; then what was
// released meanwhile goes to the next one. The event thread never waits here.
void TcpGateway::releaseReports() {
    if (storeSyncing_) {
        const int done = storeSyncDone_.load(std::memory_order_acquire);
        if (done == 0) return;          // still syncing: released_ waits for the next
        storeSyncDone_.store(0, std::memory_order_relaxed);
        storeSyncing_ = false;
        if (store_->endFlush(done == 1)) {
            storedThrough_.store(syncingThrough_, std::memory_order_release);
            for (const Released& r : syncing_) sendReport(r.participant, r.resp, r.seq);
        } else {
            // The store failed: what it took and what it buffered since are gone.
            reportsWithheld_.fetch_add(syncing_.size() + released_.size(),
                                       std::memory_order_relaxed);
            released_.clear();
        }
        syncing_.clear();
    }
    if (released_.empty()) {            // every record released so far is told and stored
        if (ordered_ && !store_->failed())
            storedThrough_.store(releasedThrough_, std::memory_order_release);
        return;
    }
    if (!store_->beginFlush(ordered_ ? releasedThrough_ : 0)) {   // failed: nothing more is stored or sent
        reportsWithheld_.fetch_add(released_.size(), std::memory_order_relaxed);
        released_.clear();
        return;
    }
    syncing_.swap(released_);
    syncingThrough_ = releasedThrough_;
    storeSyncing_ = true;
    {
        std::lock_guard<std::mutex> lock(storeSyncMu_);
        storeSyncGo_ = true;
    }
    storeSyncCv_.notify_one();
}

void TcpGateway::storeSyncLoop() {
    std::unique_lock<std::mutex> lock(storeSyncMu_);
    for (;;) {
        storeSyncCv_.wait(lock, [this] { return storeSyncGo_ || storeSyncQuit_; });
        if (!storeSyncGo_) return;      // asked to quit with no flush begun
        storeSyncGo_ = false;
        lock.unlock();
        if (storeSyncWindow_) [[unlikely]] storeSyncWindow_();
        storeSyncDone_.store(store_->syncBegun() ? 1 : 2, std::memory_order_release);
        wakeForWork();
        lock.lock();
    }
}

bool TcpGateway::drainReportStore() {
    if (!store_) return true;
    for (releaseReports(); storeSyncing_; releaseReports()) {
        const auto giveUp = std::chrono::steady_clock::now() + stopWait_;
        while (storeSyncDone_.load(std::memory_order_acquire) == 0) {
            if (std::chrono::steady_clock::now() >= giveUp) {
                obSink().log(obEvent("gateway_stop_gave_up", LogSeverity::Error)
                                 .kv("waited_ms", (long long)stopWait_.count())
                                 .kv("report_store_sync", (unsigned long long)store_->syncs() + 1));
                return false;
            }
            std::this_thread::sleep_for(std::chrono::microseconds(50));
        }
    }
    return true;
}

void TcpGateway::indexParticipant(int fd, ParticipantId p) {
    std::vector<int>& fds = sessionsOf_[p];
    if (std::find(fds.begin(), fds.end(), fd) == fds.end()) fds.push_back(fd);
}

void TcpGateway::indexIdentity(int fd, const ClientState& state) {
    // A drop copy that lists no participant hears every one.
    if (state.identity.dropCopy() && state.identity.allowed().empty()) hearsAll_.push_back(fd);
    for (const ParticipantId p : state.identity.allowed()) indexParticipant(fd, p);
}

void TcpGateway::unindex(int fd, const ClientState& state) {
    std::erase(hearsAll_, fd);
    for (const auto* participants : {&state.identity.allowed(), &state.claimed}) {
        for (const ParticipantId p : *participants) {
            auto it = sessionsOf_.find(p);
            if (it == sessionsOf_.end()) continue;
            std::erase(it->second, fd);
            if (it->second.empty()) sessionsOf_.erase(it);
        }
    }
}

void TcpGateway::sendReport(ParticipantId p, const GatewayResponse& resp, uint64_t streamSeq) {
    if (deposed()) return;   // stored, and the new primary has it too
    const GatewayReportStream stream{p, streamSeq};
    bool sent = false;
    const auto sendTo = [&](int fd) {
        auto it = clients_.find(fd);
        if (it == clients_.end()) return;
        ClientState& state = it->second;
        if (state.writeBufOverflowed || !serves(state, p)) return;
        sent = true;
        // Catching up on this participant: it reads this one from the store,
        // after the ones before it.
        if (std::any_of(state.replays.begin(), state.replays.end(),
                        [p](const ClientState::Replay& r) { return r.participant == p; }))
            return;
        // Owed as much as a replay would queue: it reads this one and the rest
        // from the store too, as its output drains.
        if (store_ && state.writeBuf.size() + state.owed.size() * sizeof(GatewayStreamReportV2) >=
                          kReplayHighWater) {
            state.replays.push_back({p, streamSeq});
            return;
        }
        sendResponse(fd, resp, /*unsolicited=*/true, state.tagged ? &stream : nullptr);
    };
    if (const auto its = sessionsOf_.find(p); its != sessionsOf_.end())
        for (const int fd : its->second) sendTo(fd);
    for (const int fd : hearsAll_) sendTo(fd);
    if (!sent) {
        // No live session. With a store the report waits there for a resume;
        // without one it is gone.
        reportsUndelivered_.fetch_add(1, std::memory_order_relaxed);
        static auto& kUndelivered = MetricsRegistry::instance().counter(
            "gateway_reports_undelivered_total",
            "Execution reports for a participant with no live session");
        kUndelivered.increment();
    }
}

// Event thread, after releaseReports: a replay that reaches the stored end has
// caught up. Every report of that participant past it is waiting for its sync
// and is sent to everyone when that ends, this session included, live.
void TcpGateway::pumpReplays() {
    if (!store_ || deposed()) return;
    for (auto& [fd, state] : clients_) {
        size_t budget = kReplayPerPass;
        while (!state.replays.empty() && !state.writeBufOverflowed && budget > 0 &&
               state.heldFrames() == 0 && state.writeBuf.size() < kReplayHighWater) {
            ClientState::Replay& r = state.replays.front();
            const uint64_t end = store_->last(r.participant);
            if (r.next > end) {
                state.replays.erase(state.replays.begin());
                continue;
            }
            const size_t want = static_cast<size_t>(std::min<uint64_t>(budget, end - r.next + 1));
            const int clientFd = fd;
            const bool tagged = state.tagged;   // not if it fell behind without ever resuming
            const size_t got = store_->read(
                r.participant, r.next, std::min<size_t>(want, 256),
                [&](const GatewayResponse& resp, const GatewayReportStream& stream) {
                    sendResponse(clientFd, resp, /*unsolicited=*/true, tagged ? &stream : nullptr);
                });
            if (got == 0) {
                // A record that no longer reads back (logged by the store):
                // skipping it would be a silent gap. Disconnect; the client's
                // next resume meets the same record until it is repaired.
                state.writeBufOverflowed = true;
                break;
            }
            r.next += got;
            budget -= got;
            reportsReplayed_.fetch_add(got, std::memory_order_relaxed);
        }
    }
}

// A session that stopped reading is disconnected rather than buffered for.
void TcpGateway::reapOverflowed() {
    std::vector<int> slow;
    for (const auto& [fd, state] : clients_)
        if (state.writeBufOverflowed) slow.push_back(fd);
    for (int fd : slow) removeClient(fd);
}

void TcpGateway::removeClient(int fd) {
    removeFromEventLoop(fd);
    {
        std::lock_guard<std::mutex> lock(clientsMutex_);
        if (auto it = clients_.find(fd); it != clients_.end()) {
            if (it->second.identity.valid() && it->second.identity.dropCopy())
                dropCopySessions_.fetch_sub(1, std::memory_order_relaxed);
            unindex(fd, it->second);
            clients_.erase(it);
        }
    }
    close(fd);
    obSink().log(obEvent("gateway_disconnect").kv("fd", (long long)fd));
    static auto& kDiscTotal = MetricsRegistry::instance().counter(
        "gateway_disconnects_total",
        "Cumulative count of TCP disconnects");
    kDiscTotal.increment();
}

bool TcpGateway::sendResponse(int fd, const GatewayResponse& resp, bool unsolicited,
                              const GatewayReportStream* stream) {
    auto it = clients_.find(fd);
    if (it == clients_.end()) return false;
    ClientState& state = it->second;
    const uint64_t requestId = unsolicited ? 0 : state.lastClientRequestId;
    const bool behind = unsolicited ? state.heldFrames() != 0 : !state.owed.empty();
    if (!behind) return writeResponse(fd, state, resp, state.protocolVersion, requestId, stream);
    // Held (ClientState::owed). Held frames count toward the session's output
    // cap as if they were queued bytes.
    if (state.writeBuf.size() + (state.owed.size() + 1) * sizeof(GatewayStreamReportV2) >
        kMaxWriteBufBytes) {
        state.writeBufOverflowed = true;
        obSink().log(obEvent("gateway_write_buffer_overflow").kv("fd", (long long)fd));
        return false;
    }
    ClientState::Owed o;
    o.resp = resp;
    o.clientRequestId = requestId;
    o.version = state.protocolVersion;
    o.hasStream = stream != nullptr;
    if (stream) o.stream = *stream;
    state.owed.push_back(o);
    return true;
}

bool TcpGateway::writeResponse(int fd, ClientState& state, const GatewayResponse& resp,
                               uint16_t version, uint64_t clientRequestId,
                               const GatewayReportStream* stream) {
    if (state.writeBufOverflowed) return false;
    GatewayResponseV2 v2{};
    GatewayStreamReportV2 tagged{};
    const char* payload = reinterpret_cast<const char*>(&resp);
    uint32_t payloadLen = sizeof(GatewayResponse);
    if (version == GATEWAY_PROTOCOL_V2 && stream) {
        tagged.header.payloadSize = sizeof(GatewayResponse) + sizeof(GatewayReportStream);
        tagged.header.flags = GATEWAY_RESPONSE_FLAG_STREAM;
        tagged.response = resp;
        tagged.stream = *stream;
        payload = reinterpret_cast<const char*>(&tagged);
        payloadLen = sizeof(tagged);
    } else if (version == GATEWAY_PROTOCOL_V2) {
        v2.header.version = GATEWAY_PROTOCOL_V2;
        v2.header.clientRequestId = clientRequestId;
        v2.response = resp;
        payload = reinterpret_cast<const char*>(&v2);
        payloadLen = sizeof(v2);
    }

    uint32_t len = htonl(payloadLen);
    std::vector<char> buf(sizeof(uint32_t) + payloadLen);
    std::memcpy(buf.data(), &len, sizeof(uint32_t));
    std::memcpy(buf.data() + sizeof(uint32_t), payload, payloadLen);
    // The response comes after the header, which V1 has not.
    clearReportPadding(buf.data() + sizeof(uint32_t) +
                       (version == GATEWAY_PROTOCOL_V2 ? sizeof(GatewayResponseHeader) : 0));

    // Refuse to queue past the per-client ceiling. Dropping the connection is
    // the only bound available: the client is not idle (it keeps sending, so
    // lastActivity keeps refreshing) and it is not reading, so the queue would
    // otherwise grow until the process dies. Flag it rather than removing here
    // — feedBytes() still holds a reference into clients_ for this fd.
    if (state.writeBuf.size() + buf.size() > kMaxWriteBufBytes) {
        state.writeBufOverflowed = true;
        state.writeBuf.clear();
        state.writeBuf.shrink_to_fit();
        obSink().log(obEvent("gateway_write_buffer_overflow").kv("fd", (long long)fd));
        return false;
    }

    // If write buffer already has data, just append
    if (!state.writeBuf.empty()) {
        state.writeBuf.insert(state.writeBuf.end(), buf.begin(), buf.end());
        return true;
    }

    // Try direct send first. MSG_NOSIGNAL: a peer that has reset the
    // connection turns this send into SIGPIPE on Linux, which kills the
    // process — an execution report to a session that just vanished, or the
    // second answer to a client that pipelined two requests and closed.
    ssize_t n = send(fd, buf.data(), buf.size(), MSG_DONTWAIT | MSG_NOSIGNAL);
    if (n == static_cast<ssize_t>(buf.size())) {
        return true; // full write succeeded
    }
    if (n < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) n = 0;
        else return false;
    }

    // Buffer remaining bytes and register for write events
    state.lastDrained = std::chrono::steady_clock::now();
    state.writeBuf.insert(state.writeBuf.end(), buf.begin() + n, buf.end());
    addWriteToEventLoop(fd);
    return true;
}

} // namespace OrderMatcher
