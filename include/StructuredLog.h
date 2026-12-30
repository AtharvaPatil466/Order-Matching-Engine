#pragma once

// StructuredLog — minimal pluggable event sink for operational telemetry.
//
// What this is: a one-virtual-call API for emitting structured events
// (severity + name + key/value pairs). The codebase calls
// `obSink().log(...)` at notable moments; users plug in a backend
// (Prometheus exporter, OpenTelemetry, JSON-to-stderr, alerting glue)
// by calling setSink(...).
//
// What this is NOT: a logging framework. There is no formatter, no
// filtering DSL, no thread-local context, no log rotation. The point is
// to give the codebase ONE seam to emit events through, so an
// integration team can swap backends without rewriting call sites.
//
// Design choices:
//   * Default sink is NullSink — silent, near-zero cost (one virtual
//     call returning immediately). Production code paying for telemetry
//     must explicitly opt in.
//   * Events carry a small fixed-capacity vector of (string, string)
//     pairs. No allocation in the hot path beyond what std::string
//     might do. Backends can re-format as they like.
//   * Sink replacement is not thread-safe by itself; install your sink
//     before the engine starts. (Adding a shared_mutex around setSink
//     is trivial if needed; left out to keep the no-op path cheap.)

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace OrderMatcher {

enum class LogSeverity : uint8_t { Info, Warn, Error };

struct LogEvent {
    LogSeverity severity{LogSeverity::Info};
    std::string_view name;  // stable string; caller owns
    std::vector<std::pair<std::string, std::string>> fields;

    LogEvent& kv(std::string_view key, std::string_view value) {
        fields.emplace_back(std::string(key), std::string(value));
        return *this;
    }
    LogEvent& kv(std::string_view key, long long value) {
        char buf[32]; std::snprintf(buf, sizeof(buf), "%lld", value);
        return kv(key, buf);
    }
    LogEvent& kv(std::string_view key, unsigned long long value) {
        char buf[32]; std::snprintf(buf, sizeof(buf), "%llu", value);
        return kv(key, buf);
    }
    LogEvent& kv(std::string_view key, double value) {
        char buf[32]; std::snprintf(buf, sizeof(buf), "%g", value);
        return kv(key, buf);
    }
};

class StructuredSink {
public:
    virtual ~StructuredSink() = default;
    virtual void log(const LogEvent& event) = 0;
    // Before the process ends: wait, no longer than this, for what is not written yet.
    virtual void flush(std::chrono::milliseconds) {}
};

// Silent default. Zero allocations, one indirect call.
class NullSink : public StructuredSink {
public:
    void log(const LogEvent&) override {}
};

namespace detail {
// Values reach the log from the wire — a rejected login's user name, a
// client-supplied identifier. Written raw, a quote closes the JSON string
// early and a newline ends the line, so a sender who picks their own name
// can forge whole log entries and bury the real one. Escaped here, once,
// rather than asking every call site to sanitise.
inline void appendJsonEscaped(std::string& out, std::string_view s) {
    for (unsigned char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8]; std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out += static_cast<char>(c);
                }
        }
    }
}
}  // namespace detail

// One event as one line of JSON, its newline included.
inline std::string jsonLogLine(const LogEvent& e) {
    std::string line = "{\"severity\":\"";
    line += e.severity == LogSeverity::Error ? "error" :
            e.severity == LogSeverity::Warn  ? "warn" : "info";
    line += "\",\"event\":\"";
    detail::appendJsonEscaped(line, e.name);
    line += '"';
    for (const auto& [k, v] : e.fields) {
        line += ",\"";
        detail::appendJsonEscaped(line, k);
        line += "\":\"";
        detail::appendJsonEscaped(line, v);
        line += '"';
    }
    line += "}\n";
    return line;
}

// Reference dev backend: one JSON line per event on stderr, written by the thread
// that logs. OrderEngine uses QueuedLogSink, which does not make it wait.
class JsonStderrSink : public StructuredSink {
public:
    void log(const LogEvent& e) override {
        const std::string line = jsonLogLine(e);
        std::fwrite(line.data(), 1, line.size(), stderr);
    }
};

// In-process capture for tests. Stores every event verbatim in order.
class CapturingSink : public StructuredSink {
public:
    void log(const LogEvent& e) override { events.push_back(e); }
    std::vector<LogEvent> events;
};

// Singleton accessor. Default is NullSink.
// The pointer starts at the fallback in its (thread-safe) static initializer:
// a lazy `if (!p) p = ...` here was a write on whichever thread logged first,
// racing every other thread's read (TSan: ItchSnapshotService's accept and
// client threads logging their first events at the same time).
inline StructuredSink*& obSinkPtr() {
    static NullSink fallback;
    static StructuredSink* p = &fallback;
    return p;
}

inline StructuredSink& obSink() { return *obSinkPtr(); }

// True only when a real sink is installed (not the default NullSink). Hot
// paths guard event construction on this: a LogEvent owns a
// std::vector<pair<string,string>> and each .kv() heap-allocates, so building
// one per accepted order / per fill only to drop it in the NullSink would
// dominate matching latency (measured ~5-8x). With no sink attached the event
// is never built.
inline bool& obSinkActiveFlag() { static bool active = false; return active; }
inline bool obSinkActive() { return obSinkActiveFlag(); }

// What an exit waits for the log: ample for a reader that reads, and short beside
// the time a supervisor gives.
constexpr std::chrono::milliseconds kLogFlushLimit{1000};

// Install a sink. Caller retains ownership; pass nullptr to revert to
// the default NullSink.
inline void setObSink(StructuredSink* s) {
    static NullSink fallback;
    obSinkPtr() = s ? s : &fallback;
    obSinkActiveFlag() = (s != nullptr);
}

// Convenience constructor — `obEvent("name").kv("key","val") ...`. The
// returned LogEvent is logged via the trailing call site:
//   obSink().log(obEvent("trade").kv("price", 1000));
inline LogEvent obEvent(std::string_view name,
                        LogSeverity sev = LogSeverity::Info) {
    LogEvent e;
    e.severity = sev;
    e.name = name;
    return e;
}

// ── Stable event name constants ──────────────────────────────────────────────
// These are the contract with downstream consumers (Splunk, ELK, Prometheus
// alert rules). Never rename without a deprecation cycle.
namespace events {
    constexpr const char* kOrderAccepted      = "order.accepted";
    constexpr const char* kOrderCancelled     = "order.cancelled";
    constexpr const char* kOrderRejected      = "order.rejected";
    constexpr const char* kTradeFill          = "trade.fill";
    constexpr const char* kTradingStateChange = "trading.state_change";
    constexpr const char* kCircuitBreaker     = "risk.circuit_breaker";
    constexpr const char* kKillSwitch         = "risk.kill_switch";
    constexpr const char* kRateLimitExceeded  = "risk.rate_limit";
    constexpr const char* kConfigReloaded     = "config.reloaded";
    constexpr const char* kJournalCheckpoint  = "journal.checkpoint";
    constexpr const char* kJournalCorruption  = "journal.corruption";
} // namespace events

// ── Typed log helpers — enforce required fields ───────────────────────────────
// Each helper constructs a fully-populated LogEvent. Required fields are
// positional; optional context can be added with .kv() on the returned event.
//
// Usage: obSink().log(logOrderAccepted(orderId, symbolId, participantId, price, qty));

inline LogEvent logOrderAccepted(uint64_t orderId, uint32_t symbolId,
                                  uint64_t participantId, int64_t price,
                                  uint64_t qty) {
    return obEvent(events::kOrderAccepted)
        .kv("order_id",       static_cast<long long>(orderId))
        .kv("symbol_id",      static_cast<long long>(symbolId))
        .kv("participant_id", static_cast<long long>(participantId))
        .kv("price",          static_cast<long long>(price))
        .kv("qty",            static_cast<long long>(qty));
}

inline LogEvent logOrderCancelled(uint64_t orderId, uint32_t symbolId,
                                   uint64_t participantId) {
    return obEvent(events::kOrderCancelled)
        .kv("order_id",       static_cast<long long>(orderId))
        .kv("symbol_id",      static_cast<long long>(symbolId))
        .kv("participant_id", static_cast<long long>(participantId));
}

inline LogEvent logOrderRejected(uint64_t orderId, uint64_t participantId,
                                  const char* reason) {
    return obEvent(events::kOrderRejected, LogSeverity::Warn)
        .kv("order_id",       static_cast<long long>(orderId))
        .kv("participant_id", static_cast<long long>(participantId))
        .kv("reason",         reason);
}

inline LogEvent logTradeFill(uint64_t buyOrderId, uint64_t sellOrderId,
                              uint32_t symbolId, int64_t price, uint64_t qty) {
    return obEvent(events::kTradeFill)
        .kv("buy_order_id",  static_cast<long long>(buyOrderId))
        .kv("sell_order_id", static_cast<long long>(sellOrderId))
        .kv("symbol_id",     static_cast<long long>(symbolId))
        .kv("price",         static_cast<long long>(price))
        .kv("qty",           static_cast<long long>(qty));
}

inline LogEvent logTradingStateChange(uint32_t symbolId,
                                       const char* fromState,
                                       const char* toState) {
    return obEvent(events::kTradingStateChange)
        .kv("symbol_id",  static_cast<long long>(symbolId))
        .kv("from_state", fromState)
        .kv("to_state",   toState);
}

inline LogEvent logCircuitBreaker(uint32_t symbolId, double triggerPct,
                                   int64_t refPrice, int64_t triggerPrice) {
    return obEvent(events::kCircuitBreaker, LogSeverity::Warn)
        .kv("symbol_id",     static_cast<long long>(symbolId))
        .kv("trigger_pct",   triggerPct)
        .kv("ref_price",     static_cast<long long>(refPrice))
        .kv("trigger_price", static_cast<long long>(triggerPrice));
}

inline LogEvent logConfigReloaded(const char* path) {
    return obEvent(events::kConfigReloaded)
        .kv("path", path);
}

inline LogEvent logJournalCorruption(uint64_t atSequence,
                                      const char* detail) {
    return obEvent(events::kJournalCorruption, LogSeverity::Error)
        .kv("at_sequence", static_cast<long long>(atSequence))
        .kv("detail",      detail);
}

}  // namespace OrderMatcher
