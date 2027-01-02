#include "AdminServer.h"
#include "ParticipantAuth.h"
#include "LatencyTracker.h"
#include "Metrics.h"
#include "Journal.h"
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <sstream>
#include <cstring>
#include <string>
#include <string_view>
#include <poll.h>
#include <sys/time.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

namespace {

// Parse a non-negative integer from a URL query value without
// throwing. Returns the parsed value, or `defaultVal` on any parse
// failure (empty, non-digit, overflow). std::stoul-style throwing
// parsers in HTTP handlers are a DoS vector — one malformed request
// kills the listener thread.
template <typename T>
T parseQueryUInt(std::string_view query, std::string_view key, T defaultVal = 0) {
    size_t pos = query.find(key);
    if (pos == std::string_view::npos) return defaultVal;
    pos += key.size();
    if (pos >= query.size() || query[pos] != '=') return defaultVal;
    ++pos;
    size_t end = query.find('&', pos);
    std::string_view raw = query.substr(pos, end == std::string_view::npos ? std::string_view::npos : end - pos);
    if (raw.empty()) return defaultVal;
    T value = 0;
    auto [ptr, ec] = std::from_chars(raw.data(), raw.data() + raw.size(), value);
    if (ec != std::errc{} || ptr != raw.data() + raw.size()) return defaultVal;
    return value;
}

using Clock = std::chrono::steady_clock;

// How long a client may take to send its headers, and then its body: all of them,
// not each read, or one that sends a byte at a time holds the thread for hours.
constexpr std::chrono::seconds kRequestLimit{2};

// recv() that gives up (-1) at `deadline`, and that a signal does not end. On Linux
// an io_uring torn down on this thread (a journal that was closed) interrupts it as
// well.
ssize_t receive(int fd, char* buf, size_t size, Clock::time_point deadline) {
    for (;;) {
        const auto left = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now());
        if (left.count() <= 0) return -1;
        pollfd ready{fd, POLLIN, 0};
        const int polled = ::poll(&ready, 1, static_cast<int>(left.count()));
        if (polled == 0) return -1;
        if (polled < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        const ssize_t n = ::recv(fd, buf, size, 0);
        if (n >= 0 || errno != EINTR) return n;
    }
}

// The rest of a request's body, whose first bytes may have come with the
// headers. False without a Content-Length of 1 to kMaxBodyBytes, or when the
// client sends less than it says.
bool readBody(int fd, const std::string& request, const std::string& contentLength,
              std::string& body) {
    constexpr size_t kMaxBodyBytes = 1024;
    size_t want = 0;
    const char* const end = contentLength.data() + contentLength.size();
    const auto [ptr, ec] = std::from_chars(contentLength.data(), end, want);
    if (ec != std::errc{} || ptr != end || want == 0 || want > kMaxBodyBytes) return false;
    body = request.substr(request.find("\r\n\r\n") + 4);
    char buf[256];
    const auto deadline = Clock::now() + kRequestLimit;
    while (body.size() < want) {
        const ssize_t n = receive(fd, buf, sizeof(buf), deadline);
        if (n <= 0) return false;
        body.append(buf, static_cast<size_t>(n));
    }
    return body.size() == want;
}

std::string peerAddress(int fd) {
    sockaddr_in a{};
    socklen_t len = sizeof(a);
    char ip[INET_ADDRSTRLEN] = {};
    if (::getpeername(fd, reinterpret_cast<sockaddr*>(&a), &len) != 0 ||
        !::inet_ntop(AF_INET, &a.sin_addr, ip, sizeof(ip)))
        return "unknown";
    return std::string(ip) + ":" + std::to_string(ntohs(a.sin_port));
}

// Constant-time string equality for shared-secret token checks. A
// short-circuiting == leaks the position of the first mismatching byte
// through response timing, which lets an attacker recover the token
// byte-by-byte. Length is still leaked; that is standard and harmless.
// Now shared: see constantTimeEquals in ParticipantAuth.h, which the
// order-entry auth path needs too. One implementation, one set of eyes on it.

}  // namespace

namespace OrderMatcher {

AdminServer::AdminServer(MatchingEngine& engine, uint16_t port)
    : engine_(engine), port_(port) {
    if (const char* v = std::getenv("OB_CHAOS_INJECT")) {
        chaosInjectEnabled_ = (std::string(v) == "1" || std::string(v) == "true");
    }
    if (const char* t = std::getenv("OB_CHAOS_TOKEN")) {
        chaosToken_ = t;
    }
    if (chaosInjectEnabled_) {
        if (chaosToken_.empty()) {
            // Fail closed, same rationale as the admin token: an unauthenticated
            // order-injection endpoint is the single most dangerous thing this
            // process can expose, so a missing secret disables the endpoint
            // rather than opening it with a warning nobody reads.
            chaosInjectEnabled_ = false;
            std::cerr << "[AdminServer] OB_CHAOS_INJECT=1 but OB_CHAOS_TOKEN is unset —\n"
                      << "             /chaos/order stays DISABLED. An open injection\n"
                      << "             endpoint would let any client that can reach the\n"
                      << "             admin port submit orders. Set OB_CHAOS_TOKEN to a\n"
                      << "             strong secret to enable it.\n";
        } else {
            std::cout << "[AdminServer] OB_CHAOS_INJECT=1 — /chaos/order endpoint ENABLED\n"
                      << "             (token auth required via X-Chaos-Token header)\n";
        }
    }
}

AdminServer::~AdminServer() {
    stop();
}

bool AdminServer::start() {
    if (running_) return true;

    // Fail closed. The admin port can be bound off-box and serves the full
    // book, participant risk state and (when chaos injection is enabled)
    // order submission. Starting it with no token because none was
    // configured is the failure mode this guard exists to prevent — an
    // operator who genuinely wants an open port says so via
    // setAuthDisabled(true).
    if (adminToken_.empty() && !authDisabled_) {
        std::cerr << "[AdminServer] REFUSING TO START: no admin token configured.\n"
                  << "              The admin port exposes /book, /otr, /audit and\n"
                  << "              (with OB_CHAOS_INJECT) order injection.\n"
                  << "              Set a token via setAdminToken()/OB_ADMIN_TOKEN, or\n"
                  << "              call setAuthDisabled(true) to run it open on purpose.\n";
        return false;
    }
    int sock = ::socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0) {
        std::cerr << "[AdminServer] Failed to create socket: "
                  << std::strerror(errno) << "\n";
        return false;
    }

    int opt = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port_);
    if (::inet_pton(AF_INET, bindAddress_.c_str(), &addr.sin_addr) != 1) {
        std::cerr << "[AdminServer] '" << bindAddress_
                  << "' is not an IPv4 admin bind address\n";
        ::close(sock);
        return false;
    }

    if (::bind(sock, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        std::cerr << "[AdminServer] Failed to bind to " << bindAddress_ << ":" << port_ << ": "
                  << std::strerror(errno) << "\n";
        ::close(sock);
        return false;
    }

    if (::listen(sock, 8) < 0) {
        std::cerr << "[AdminServer] Failed to listen: " << std::strerror(errno) << "\n";
        ::close(sock);
        return false;
    }

    // Resolve what we actually got. Callers that pass 0 want the OS to pick,
    // and until this existed they had to guess a free port instead — which is
    // how two tests ended up deriving one from their pid and colliding with
    // whatever else on the machine held it.
    struct sockaddr_in bound{};
    socklen_t boundLen = sizeof(bound);
    if (::getsockname(sock, (struct sockaddr*)&bound, &boundLen) == 0) {
        port_ = ntohs(bound.sin_port);
    }

    if (!stop_.open()) {
        std::cerr << "[AdminServer] Failed to create a pipe: " << std::strerror(errno) << "\n";
        ::close(sock);
        return false;
    }
    serverSocket_ = sock;
    running_ = true;
    listenThread_ = std::thread(&AdminServer::listenLoop, this);
    serveThread_ = std::thread(&AdminServer::serveLoop, this);
    std::cout << "[AdminServer] Listening on http://" << bindAddress_ << ":" << port_ << "\n";
    // After the bind, so it names the port that is actually open. Printed
    // before, it said "port 0" in exactly the configuration an operator would
    // be reading these lines to understand.
    if (authDisabled_) {
        std::cerr << "[AdminServer] WARNING: authentication explicitly disabled — every\n"
                  << "              admin endpoint is callable by any client that can\n"
                  << "              reach port " << port_ << ".\n";
    }
    return true;
}

void AdminServer::stop() {
    if (!running_) return;
    {
        std::lock_guard<std::mutex> lock(queueMutex_);   // or serveLoop could miss it
        running_ = false;
    }
    queueCv_.notify_all();

    stop_.raise();
    if (listenThread_.joinable()) {
        listenThread_.join();
    }
    if (serveThread_.joinable()) serveThread_.join();
    controlChanges_.clear();   // waits for each: the engine must outlive them
    bookReads_.clear();        // as above
    ::close(serverSocket_);
    for (const Request& r : queue_) ::close(r.socket);   // as those still in the backlog
    queue_.clear();
}

static bool isProbe(const std::string& request) {
    for (const std::string_view probe : {"GET /health", "GET /readyz"})
        if (request.compare(0, probe.size(), probe) == 0 &&
            (request[probe.size()] == ' ' || request[probe.size()] == '?'))
            return true;
    return false;
}

void AdminServer::listenLoop() {
    while (!stop_.raised()) {
        const int clientSock = stop_.accept(serverSocket_);
        if (clientSock < 0) continue;

        // A client that does not take its answer would otherwise block this
        // thread, and the probes with it. One that does not send its request
        // is readRequest's to drop (kRequestLimit). Generous enough for any
        // legitimate scrape or probe over a healthy network.
        struct timeval tv{};
        tv.tv_sec = 2;
        tv.tv_usec = 0;
        ::setsockopt(clientSock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        ::setsockopt(clientSock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

        std::string request;
        if (readRequest(clientSock, request)) {
            if (isProbe(request)) {
                handleRequest(clientSock, request);
            } else {
                std::lock_guard<std::mutex> lock(queueMutex_);
                if (queue_.size() < kMaxQueued) {
                    queue_.push_back({clientSock, std::move(request)});
                    queueCv_.notify_one();
                    continue;   // serveLoop closes it
                }
                const std::string busy = serviceUnavailable("{\"error\":\"busy\"}");
                ::send(clientSock, busy.c_str(), busy.size(), MSG_NOSIGNAL);
            }
        }
        ::close(clientSock);
    }
}

void AdminServer::serveLoop() {
    std::unique_lock<std::mutex> lock(queueMutex_);
    while (true) {
        queueCv_.wait(lock, [this] { return !running_ || !queue_.empty(); });
        if (!running_) return;
        Request r = std::move(queue_.front());
        queue_.pop_front();
        lock.unlock();
        handleRequest(r.socket, r.text);
        ::close(r.socket);
        lock.lock();
    }
}

bool AdminServer::readRequest(int clientSocket, std::string& request) const {
    // Drain until we see the end-of-headers marker (\r\n\r\n) or the
    // request exceeds our cap. A single recv() can return less than a
    // full request line under TCP segmentation; the prior fixed-recv
    // implementation silently truncated such requests. Cap at 8 KiB —
    // we only accept GETs, which never legitimately exceed this.
    constexpr size_t kMaxRequestBytes = 8192;
    request.reserve(2048);
    char buf[2048];
    bool headersComplete = false;
    const auto deadline = Clock::now() + kRequestLimit;
    while (request.size() < kMaxRequestBytes) {
        ssize_t n = receive(clientSocket, buf, sizeof(buf), deadline);
        if (n <= 0) {
            // Closed or out of time (slowloris guard). Drop the
            // connection without responding.
            return false;
        }
        request.append(buf, static_cast<size_t>(n));
        if (request.find("\r\n\r\n") != std::string::npos) {
            headersComplete = true;
            break;
        }
    }
    if (!headersComplete) {
        // Oversized or malformed; respond 400 and drop.
        std::string resp = buildHttpResponse("{\"error\":\"Bad request\"}");
        ::send(clientSocket, resp.c_str(), resp.size(), MSG_NOSIGNAL);
    }
    return headersComplete;
}

void AdminServer::handleRequest(int clientSocket, std::string& request) {
    // Minimal HTTP parser: GET everywhere, POST for /promote and /controls alone.
    const bool isPromote = request.compare(0, 14, "POST /promote ") == 0;
    const bool isControl = request.compare(0, 15, "POST /controls?") == 0;
    if (request.compare(0, 3, "GET") != 0 && !isPromote && !isControl) {
        std::string resp = buildHttpResponse("{\"error\":\"Method not allowed\"}");
        ::send(clientSocket, resp.c_str(), resp.size(), MSG_NOSIGNAL);
        return;
    }

    // Extract path: "GET /path?query HTTP/1.1"
    size_t pathStart = isPromote || isControl ? 5 : 4; // skip "GET " or "POST "
    if (pathStart >= request.size()) return;
    size_t pathEnd = request.find(' ', pathStart);
    if (pathEnd == std::string::npos) {
        // Malformed request line (no second space before HTTP/x.x).
        std::string resp = buildHttpResponse("{\"error\":\"Bad request\"}");
        ::send(clientSocket, resp.c_str(), resp.size(), MSG_NOSIGNAL);
        return;
    }
    std::string fullPath = request.substr(pathStart, pathEnd - pathStart);

    // Split path and query string
    std::string path = fullPath;
    std::string query;
    size_t qPos = fullPath.find('?');
    if (qPos != std::string::npos) {
        path = fullPath.substr(0, qPos);
        query = fullPath.substr(qPos + 1);
    }

    // Header extraction — currently only used for X-Chaos-Token, but
    // the same scan supports future header-based auth (X-API-Key etc).
    // Case-insensitive match on the header name; value taken verbatim
    // minus surrounding whitespace.
    auto headerValue = [&request](std::string_view name) -> std::string {
        size_t pos = 0;
        // Skip request line.
        size_t lineEnd = request.find("\r\n");
        if (lineEnd == std::string::npos) return "";
        pos = lineEnd + 2;
        while (pos < request.size()) {
            size_t end = request.find("\r\n", pos);
            if (end == std::string::npos || end == pos) break;  // blank line
            std::string_view line(&request[pos], end - pos);
            size_t colon = line.find(':');
            if (colon != std::string_view::npos) {
                std::string_view k = line.substr(0, colon);
                if (k.size() == name.size()) {
                    bool match = true;
                    for (size_t i = 0; i < k.size(); ++i) {
                        char a = k[i], b = name[i];
                        if (a >= 'A' && a <= 'Z') a = static_cast<char>(a + 32);
                        if (b >= 'A' && b <= 'Z') b = static_cast<char>(b + 32);
                        if (a != b) { match = false; break; }
                    }
                    if (match) {
                        std::string_view v = line.substr(colon + 1);
                        while (!v.empty() && (v.front() == ' ' || v.front() == '\t')) v.remove_prefix(1);
                        while (!v.empty() && (v.back() == ' ' || v.back() == '\t')) v.remove_suffix(1);
                        return std::string(v);
                    }
                }
            }
            pos = end + 2;
        }
        return "";
    };
    const std::string chaosTokenHeader = headerValue("X-Chaos-Token");

    // Bearer token auth — enforced on all endpoints except /health and
    // /readyz so that k8s liveness and readiness probes always succeed
    // without credentials.
    if (!adminToken_.empty() && path != "/health" && path != "/readyz") {
        const std::string authHeader = headerValue("Authorization");
        const std::string expected = "Bearer " + adminToken_;
        if (!constantTimeEquals(authHeader, expected)) {
            if (isPromote)
                std::cerr << "[Promote] REFUSED: no valid admin token, from " << peerAddress(clientSocket)
                          << "\n";
            const std::string resp =
                httpResponse("401 Unauthorized", "{\"error\":\"unauthorized\"}");
            ::send(clientSocket, resp.c_str(), resp.size(), MSG_NOSIGNAL);
            return;
        }
    }

    if (isPromote) {
        std::string confirmation;
        const std::string length = headerValue("Content-Length");
        // A quorum needs no confirmation, so a request to one may come without a body.
        const bool bare = replication_.quorum && (length.empty() || length == "0");
        const std::string resp =
            bare || readBody(clientSocket, request, length, confirmation)
                ? handlePromote(confirmation, peerAddress(clientSocket))
                : httpResponse("400 Bad Request", "{\"error\":\"a body with its Content-Length is needed\"}");
        ::send(clientSocket, resp.c_str(), resp.size(), MSG_NOSIGNAL);
        return;
    }

    if (isControl) {
        const std::string resp = handleControls(query, peerAddress(clientSocket));
        ::send(clientSocket, resp.c_str(), resp.size(), MSG_NOSIGNAL);
        return;
    }

    // Rule 2.7: a halted engine's books may hold the one request whose
    // record the disk refused, which a restart will not have. The views
    // of the book refuse rather than show it; the journal is the truth.
    // Answers the client when it refuses.
    const auto refusedView = [&] {
        if (path != "/book" && path != "/auction" && path != "/audit") return false;
        const char* status = nullptr;
        if (engine_.getJournal() && engine_.getJournal()->halted()) status = "journal_halted";
        else if (deposedCheck_ && deposedCheck_()) status = "deposed";
        if (!status) return false;
        const std::string resp = serviceUnavailable(std::string("{\"status\":\"") + status + "\"}");
        ::send(clientSocket, resp.c_str(), resp.size(), MSG_NOSIGNAL);
        return true;
    };

    std::string body;
    const char* contentType = "application/json";

    if (path == "/metrics") {
        body = generateMetricsResponse();
    } else if (path == "/prometheus") {
        // Prometheus text-exposition format. Scrape this with a
        // Prometheus server's standard scrape config:
        //   scrape_configs:
        //     - job_name: 'order-engine'
        //       static_configs: [{ targets: ['host:port'] }]
        //       metrics_path: /prometheus
        body = generatePrometheusResponse();
        contentType = "text/plain; version=0.0.4";
    } else if (path == "/health") {
        // Plain liveness probe — returns OK while the engine is
        // running. k8s livenessProbe / load balancer health-check.
        body = generateHealthResponse();
    } else if (path == "/readyz") {
        // Kubernetes readiness probe. Returns 200 {"status":"ready"}
        // once setReady(true) has been called (after journal replay,
        // warm-up, etc.), 503 {"status":"not_ready"} otherwise.
        // generateReadyzResponse() returns the full HTTP response so
        // that the 503 status code is preserved; send directly and
        // return without going through buildHttpResponse (which always
        // emits 200).
        std::string readyzResp = generateReadyzResponse();
        ::send(clientSocket, readyzResp.c_str(), readyzResp.size(), MSG_NOSIGNAL);
        return;
    } else if (path == "/otr") {
        const auto pid = parseQueryUInt<ParticipantId>(query, "participantId");
        body = readBook(0, [this, pid] { return generateOtrResponse(pid); });
    } else if (refusedView()) {
        return;
    } else if (path == "/book") {
        const auto sym = parseQueryUInt<SymbolId>(query, "symbolId");
        body = readBook(sym, [this, sym] { return generateBookResponse(sym); });
    } else if (path == "/auction") {
        const auto sym = parseQueryUInt<SymbolId>(query, "symbolId");
        body = readBook(sym, [this, sym] { return generateAuctionResponse(sym); });
    } else if (path == "/audit") {
        const auto sym = parseQueryUInt<SymbolId>(query, "symbolId");
        body = readBook(sym, [this, sym] { return generateAuditResponse(sym); });
    } else if (path == "/journal/head") {
        body = generateJournalHeadResponse();
    } else if (path == "/replication") {
        body = generateReplicationResponse();
    } else if (path == "/controls") {
        body = generateControlsResponse();
    } else if (path == "/promote") {
        const std::string resp =
            httpResponse("405 Method Not Allowed", "{\"error\":\"POST /promote\"}");
        ::send(clientSocket, resp.c_str(), resp.size(), MSG_NOSIGNAL);
        return;
    } else if (path == "/version") {
        body = generateVersionResponse();
    } else if (path == "/chaos/order") {
        body = generateChaosOrderResponse(query, chaosTokenHeader);
    } else {
        body = "{\"status\":\"ok\",\"endpoints\":["
               "\"/metrics\",\"/prometheus\",\"/health\",\"/readyz\","
               "\"/otr?participantId=X\",\"/book?symbolId=Y\","
               "\"/auction?symbolId=Y\",\"/audit?symbolId=Y\","
               "\"/journal/head\",\"/controls\",\"/replication\",\"/version\"]}";
    }

    // Asked again: the read may have waited for the request that halted it.
    if (refusedView()) return;
    std::string resp = body.empty() ? serviceUnavailable("{\"error\":\"book_busy\"}")
                                    : buildHttpResponse(body, contentType);
    ::send(clientSocket, resp.c_str(), resp.size(), MSG_NOSIGNAL);
}

// Empty when the book's worker does not let the read in. That read stays behind
// until it does, so there is one of them a book at most, and the next read of the
// book is refused at once meanwhile.
std::string AdminServer::readBook(SymbolId sym, const std::function<std::string()>& read) {
    const auto stuck = bookReads_.find(sym);
    if (stuck != bookReads_.end()) {
        if (stuck->second.wait_for(std::chrono::seconds(0)) == std::future_status::timeout) return {};
        bookReads_.erase(stuck);   // what it read is old
    }
    // Without a thread to spare, std::async reads on this one, at get(). Never
    // handed an rvalue: libstdc++ then reads with what its first try moved from.
    std::future<std::string> body = std::async(read);
    if (body.wait_for(stuckWait_) != std::future_status::timeout) return body.get();
    bookReads_.emplace(sym, std::move(body));
    return {};
}

std::string AdminServer::buildHttpResponse(const std::string& body,
                                           const char* contentType) const {
    std::ostringstream oss;
    oss << "HTTP/1.1 200 OK\r\n"
        << "Content-Type: " << contentType << "\r\n"
        << "Access-Control-Allow-Origin: *\r\n"
        << "Content-Length: " << body.size() << "\r\n"
        << "Connection: close\r\n"
        << "\r\n"
        << body;
    return oss.str();
}

std::string AdminServer::generatePrometheusResponse() const {
    std::string out = MetricsRegistry::instance().exportPrometheus();
    // The addMetric values too, under their /metrics names. Some count, some
    // are a state (itchHalted), so they go out untyped.
    for (const auto& [name, read] : extraMetrics_)
        out += "# TYPE " + name + " untyped\n" + name + " " + std::to_string(read()) + "\n";
    return out;
}

std::string AdminServer::generateHealthResponse() const {
    // Simple liveness signal. A future refinement could surface a
    // status that distinguishes "starting" / "running" / "draining".
    return "{\"status\":\"ok\"}";
}

std::string AdminServer::generateReadyzResponse() const {
    // Returns the full HTTP response (not just a body) so the caller
    // can send a 503 without going through buildHttpResponse, which
    // always emits a 200.
    // A standby is up and well, and nobody may be routed to it.
    // Nor to a witness, which serves nobody even while it leads.
    if (replication_.status) {
        const ReplicationStatus s = replication_.status();
        if (s.role == ReplicationStatus::Role::Standby) return serviceUnavailable("{\"status\":\"standby\"}");
        if (s.journalOnly) return serviceUnavailable("{\"status\":\"witness_leads_nobody_trades\"}");
    }
    if (ready_.load(std::memory_order_acquire)) {
        // Every request is refused until a restart (Rule 2.7).
        if (engine_.getJournal() && engine_.getJournal()->halted())
            return serviceUnavailable("{\"status\":\"journal_halted\"}");
        if (const char* status = readyCheck_ ? readyCheck_() : nullptr)
            return serviceUnavailable(std::string("{\"status\":\"") + status + "\"}");
        return buildHttpResponse("{\"status\":\"ready\"}");
    }
    return serviceUnavailable("{\"status\":\"not_ready\"}");
}

std::string AdminServer::serviceUnavailable(const std::string& body) {
    return httpResponse("503 Service Unavailable", body);
}

std::string AdminServer::httpResponse(const char* status, const std::string& body) {
    return std::string("HTTP/1.1 ") + status + "\r\n"
           "Content-Type: application/json\r\n"
           "Content-Length: " + std::to_string(body.size()) + "\r\n"
           "Connection: close\r\n"
           "\r\n" + body;
}

std::string AdminServer::generateMetricsResponse() const {
    LatencyTracker e2e = engine_.getAggregateE2ELatency();
    // LF-8: one read of each, processed first, and a floor at zero. A producer
    // counts an order as submitted only after its push, so a worker can finish
    // the order first; subtracting a separately re-read pair wrapped to ~1.8e19.
    const uint64_t processed = engine_.getProcessedCount();
    const uint64_t submitted = engine_.getSubmittedCount();
    const uint64_t pending = submitted > processed ? submitted - processed : 0;
    std::ostringstream oss;
    oss << "{";
    oss << "\"submitted\":" << submitted << ",";
    oss << "\"processed\":" << processed << ",";
    oss << "\"rateLimited\":" << engine_.getRateLimitedCount() << ",";
    oss << "\"backpressureRejected\":" << engine_.getBackpressureRejectCount() << ",";
    oss << "\"queueDropped\":" << engine_.getDroppedCount() << ",";
    
    oss << "\"pendingOrders\":" << pending << ",";
    for (const auto& [name, read] : extraMetrics_) oss << "\"" << name << "\":" << read() << ",";
    oss << "\"e2eLatency\":{";
    oss << "\"count\":" << e2e.getCount() << ",";
    oss << "\"meanNs\":" << static_cast<uint64_t>(e2e.getMean()) << ",";
    oss << "\"p50Ns\":" << e2e.getP50() << ",";
    oss << "\"p99Ns\":" << e2e.getP99() << ",";
    oss << "\"p999Ns\":" << e2e.getP999() << ",";
    oss << "\"maxNs\":" << e2e.getMax();
    oss << "}";
    oss << "}";
    return oss.str();
}

std::string AdminServer::generateOtrResponse(ParticipantId pid) const {
    std::ostringstream oss;
    oss << "{\"participantId\":" << pid << ",";
    
    // Aggregate OTR stats across all books
    // Note: In lean mode, OTR stats are disabled
#ifndef OB_LEAN_MODE
    // Try to get stats from all known books
    uint64_t totalOrders = 0, totalTrades = 0, totalRejected = 0;
    int64_t totalPosition = 0;
    
    // We access only the default book for now — a production system would aggregate
    auto* book = engine_.getOrderBook(0);
    if (book) {
        auto stats = book->getParticipantStats(pid);
        totalOrders = stats.ordersSubmitted;
        totalTrades = stats.tradesExecuted;
        totalRejected = stats.rejectedOrders;
        totalPosition = stats.netPosition;
    }

    double otr = static_cast<double>(totalOrders) / std::max(static_cast<uint64_t>(1), totalTrades);
    oss << "\"ordersSubmitted\":" << totalOrders << ",";
    oss << "\"tradesExecuted\":" << totalTrades << ",";
    oss << "\"rejectedOrders\":" << totalRejected << ",";
    oss << "\"netPosition\":" << totalPosition << ",";
    oss << "\"otr\":" << otr;
#else
    oss << "\"note\":\"OTR stats disabled in lean mode\"";
#endif
    oss << "}";
    return oss.str();
}

std::string AdminServer::generateBookResponse(SymbolId sym) const {
    MarketDataSnapshot snap = engine_.getSnapshot(sym, 10);
    
    std::ostringstream oss;
    oss << "{\"symbolId\":" << sym << ",";
    oss << "\"lastTradePrice\":" << snap.lastTradePrice << ",";
    oss << "\"lastTradeQty\":" << snap.lastTradeQty << ",";
    
    // Bids
    oss << "\"bids\":[";
    for (size_t i = 0; i < snap.bidCount; ++i) {
        if (i > 0) oss << ",";
        oss << "{\"price\":" << snap.bids[i].price
            << ",\"qty\":" << snap.bids[i].totalQuantity
            << ",\"orders\":" << snap.bids[i].orderCount << "}";
    }
    oss << "],";
    
    // Asks
    oss << "\"asks\":[";
    for (size_t i = 0; i < snap.askCount; ++i) {
        if (i > 0) oss << ",";
        oss << "{\"price\":" << snap.asks[i].price
            << ",\"qty\":" << snap.asks[i].totalQuantity
            << ",\"orders\":" << snap.asks[i].orderCount << "}";
    }
    oss << "]}";
    
    return oss.str();
}
std::string AdminServer::generateAuditResponse(SymbolId sym) const {
    MarketDataSnapshot snap = engine_.getSnapshot(sym, 5);

    std::ostringstream oss;
    oss << "{\"symbolId\":" << sym << ",";
    oss << "\"timestamp\":" << nowNs() << ",";
    oss << "\"bestBid\":" << (snap.bidCount > 0 ? snap.bids[0].price : 0) << ",";
    oss << "\"bestAsk\":" << (snap.askCount > 0 ? snap.asks[0].price : 0) << ",";

    // Spread
    Price bestBid = (snap.bidCount > 0) ? snap.bids[0].price : 0;
    Price bestAsk = (snap.askCount > 0) ? snap.asks[0].price : 0;
    Price spread = (bestBid > 0 && bestAsk > 0) ? bestAsk - bestBid : 0;
    oss << "\"spread\":" << spread << ",";

    // Last trade
    oss << "\"lastTradePrice\":" << snap.lastTradePrice << ",";
    oss << "\"lastTradeQty\":" << snap.lastTradeQty << ",";

    // 5-level depth
    oss << "\"depth\":{\"bids\":[";
    for (size_t i = 0; i < snap.bidCount && i < 5; ++i) {
        if (i > 0) oss << ",";
        oss << "{\"price\":" << snap.bids[i].price
            << ",\"qty\":" << snap.bids[i].totalQuantity
            << ",\"orders\":" << snap.bids[i].orderCount << "}";
    }
    oss << "],\"asks\":[";
    for (size_t i = 0; i < snap.askCount && i < 5; ++i) {
        if (i > 0) oss << ",";
        oss << "{\"price\":" << snap.asks[i].price
            << ",\"qty\":" << snap.asks[i].totalQuantity
            << ",\"orders\":" << snap.asks[i].orderCount << "}";
    }
    oss << "]},";

    // Level counts from the snapshot, taken under the book's lock: reading
    // them live raced the worker that mutates the book (THR-14).
    oss << "\"bidLevels\":" << snap.bidLevels << ",";
    oss << "\"askLevels\":" << snap.askLevels;
    oss << "}";

    return oss.str();
}

std::string AdminServer::generateAuctionResponse(SymbolId sym) const {
    std::ostringstream oss;
    const OrderBook* book = engine_.getOrderBook(sym);
    if (!book) {
        oss << "{\"symbolId\":" << sym << ",\"error\":\"unknown symbol\"}";
        return oss.str();
    }
    auto stateName = [](TradingState s) -> const char* {
        switch (s) {
        case TradingState::Continuous:        return "Continuous";
        case TradingState::Halted:            return "Halted";
        case TradingState::AuctionOpen:       return "AuctionOpen";
        case TradingState::AuctionClose:      return "AuctionClose";
        case TradingState::PreOpen:           return "PreOpen";
        case TradingState::PostClose:         return "PostClose";
        case TradingState::VolatilityAuction: return "VolatilityAuction";
        }
        return "Unknown";
    };
    // NASDAQ NOII analogue: indicative clearing price + paired volume and the
    // order imbalance, computed non-destructively over the current book.
    // Meaningful during auction states; mid-continuous it answers "what would
    // cross right now".
    const AuctionResult a = book->computeAuctionState();
    oss << "{"
        << "\"symbolId\":" << sym << ","
        << "\"tradingState\":\"" << stateName(book->getTradingState()) << "\","
        << "\"hasCross\":" << (a.hasCross ? "true" : "false") << ","
        << "\"indicativePrice\":" << a.indicativePrice << ","
        << "\"pairedVolume\":" << a.pairedVolume << ","
        << "\"imbalanceQty\":" << a.imbalanceQty << ","
        << "\"imbalanceSide\":\"" << (a.imbalanceSide == Side::Buy ? "buy" : "sell") << "\""
        << "}";
    return oss.str();
}

std::string AdminServer::generateVersionResponse() const {
    // Compile-time constants set by CMake. The #ifndefs guard against
    // unusual build paths (e.g. integration into a parent build that
    // doesn't define them).
#ifndef OB_GIT_SHA
#define OB_GIT_SHA "unknown"
#endif
#ifndef OB_BUILD_TIME
#define OB_BUILD_TIME "unknown"
#endif
    std::ostringstream oss;
    oss << "{"
        << "\"gitSha\":\"" << OB_GIT_SHA << "\","
        << "\"buildTime\":\"" << OB_BUILD_TIME << "\","
        << "\"engineVersion\":\"3.0\""
        << "}";
    return oss.str();
}

std::string AdminServer::generateJournalHeadResponse() const {
    std::ostringstream oss;
    Journal* j = engine_.getJournal();
    if (!j) {
        oss << "{\"journalEnabled\":false}";
        return oss.str();
    }
    oss << "{\"journalEnabled\":true,\"sequence\":" << j->getSequence() << "}";
    return oss.str();
}

std::string AdminServer::generateChaosOrderResponse(const std::string& query,
                                                    const std::string& token) {
    // Hard gate: must have been enabled at process start via env var.
    // Returns 200 with {"enabled":false} rather than a 4xx so chaos
    // tests can detect "endpoint exists but isn't armed" cleanly.
    if (!chaosInjectEnabled_) {
        return "{\"enabled\":false,\"reason\":\"OB_CHAOS_INJECT not set\"}";
    }
    // Token check: when OB_CHAOS_TOKEN is configured, the request
    // must carry a matching X-Chaos-Token header. Empty server-side
    // token means no auth (warned at startup) — allow.
    if (!chaosToken_.empty() && !constantTimeEquals(token, chaosToken_)) {
        return "{\"enabled\":true,\"accepted\":false,\"error\":\"unauthorized\"}";
    }

    auto getU = [&query](std::string_view key, uint64_t def) -> uint64_t {
        return parseQueryUInt<uint64_t>(query, key, def);
    };
    auto getU32 = [&query](std::string_view key, uint32_t def) -> uint32_t {
        return parseQueryUInt<uint32_t>(query, key, def);
    };

    OrderId orderId        = getU("orderId",       0);
    ParticipantId pid      = getU32("participantId", 0);
    SymbolId symbolId      = getU32("symbolId",    0);
    Price price            = getU("price",         0);
    Quantity qty           = getU("qty",           0);
    // side: 0=Buy, 1=Sell (matches Side enum)
    uint32_t sideRaw       = getU32("side",        0);
    // tif: 0=GTC (default), 1=GTD, 2=DAY (matches TimeInForce).
    // expiryTime: Unix-epoch nanoseconds, for GTD/DAY; 0 = none.
    uint32_t tifRaw        = getU32("tif",         0);
    uint64_t expiryTime    = getU("expiryTime",    0);

    if (orderId == 0 || pid == 0 || price == 0 || qty == 0) {
        return "{\"enabled\":true,\"accepted\":false,"
               "\"error\":\"missing required field (orderId, participantId, price, qty)\"}";
    }
    if (tifRaw > static_cast<uint32_t>(TimeInForce::DAY)) {
        return "{\"enabled\":true,\"accepted\":false,"
               "\"error\":\"tif must be 0 (GTC), 1 (GTD) or 2 (DAY)\"}";
    }

    Side side = (sideRaw == 0) ? Side::Buy : Side::Sell;
    SubmitResult r = engine_.submitOrder(
        symbolId, orderId, pid, side, price, qty, OrderType::Limit,
        /*stopPrice=*/0, /*displayQty=*/0, static_cast<TimeInForce>(tifRaw), expiryTime);

    std::ostringstream oss;
    oss << "{\"enabled\":true,"
        << "\"accepted\":" << (r.isAccepted() ? "true" : "false") << ","
        << "\"sequenceId\":" << r.sequenceId << ","
        << "\"rejectReason\":" << static_cast<int>(r.rejectReason)
        << "}";
    return oss.str();
}

} // namespace OrderMatcher
