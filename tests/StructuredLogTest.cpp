// StructuredLogTest — verifies the pluggable event-sink primitive.
//
// The default NullSink emits nothing — production code paying for
// telemetry must opt in via setObSink(). Tests use CapturingSink to
// inspect what events fired.
//
// Two halves:
//   1. Sink-mechanics: NullSink silent, CapturingSink records, JSON
//      sink produces expected text shape.
//   2. Wired-in events: drive a scenario through the engine and assert
//      the right events fired with the right keys (engine_start,
//      engine_stop, breaker_trip).

#include "Journal.h"
#include "MatchingEngine.h"
#include "Metrics.h"
#include "OrderBook.h"
#include "QueuedLogSink.h"
#include "StructuredLog.h"

#include <cassert>
#include <cstdio>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#include <unistd.h>

using namespace OrderMatcher;

namespace {

// Find first event with the given name, or nullptr if absent.
const LogEvent* findEvent(const CapturingSink& sink, std::string_view name) {
    for (const auto& e : sink.events) {
        if (e.name == name) return &e;
    }
    return nullptr;
}

// Find a field in an event, or empty if absent.
std::string field(const LogEvent& e, std::string_view key) {
    for (const auto& [k, v] : e.fields) {
        if (k == key) return v;
    }
    return {};
}

void test_null_sink_default() {
    // Default sink swallows events. Should NOT crash, and should
    // produce no observable side-effect.
    setObSink(nullptr);
    obSink().log(obEvent("anything").kv("x", 1ll));
    // No assertion possible against a no-op; just verify we got here.
}

void test_capturing_sink_records_in_order() {
    CapturingSink cap;
    setObSink(&cap);

    obSink().log(obEvent("a").kv("k1", "v1"));
    obSink().log(obEvent("b", LogSeverity::Warn).kv("count", 42ll));

    assert(cap.events.size() == 2);
    assert(cap.events[0].name == "a");
    assert(cap.events[0].severity == LogSeverity::Info);
    assert(field(cap.events[0], "k1") == "v1");
    assert(cap.events[1].name == "b");
    assert(cap.events[1].severity == LogSeverity::Warn);
    assert(field(cap.events[1], "count") == "42");

    setObSink(nullptr);
}

void test_engine_emits_start_and_stop() {
    CapturingSink cap;
    setObSink(&cap);

    {
        MatchingEngine engine;
        engine.addSymbol(1);
        engine.addSymbol(2);
        engine.start();
        engine.stop();
    }

    auto* start = findEvent(cap, "engine_start");
    auto* stop  = findEvent(cap, "engine_stop");
    assert(start && "engine_start not emitted");
    assert(stop  && "engine_stop not emitted");
    assert(field(*start, "mode") == "sync");
    // The MatchingEngine constructor pre-registers a default symbol (0)
    // for compatibility with single-symbol callers; with addSymbol(1)
    // and addSymbol(2) on top, the count at start() time is 3.
    assert(field(*start, "symbols") == "3");

    setObSink(nullptr);
}

void test_breaker_trip_emits_event() {
    CapturingSink cap;
    setObSink(&cap);

    OrderBook book(7);
    book.setCircuitBreakerThreshold(0.02);
    // Reference 1,000,000, configured: an order does not set it (MR-1).
    book.setReferencePrice(1000000);
    book.addOrder(1, 1, Side::Buy, 1000000, 100, OrderType::Limit);
    // A passive ask 3% away trips nothing; a buy that would lift it prints
    // 3% away and trips the 2% breaker (roadmap 1.8-H3).
    book.addOrder(2, 2, Side::Sell, 1030000, 100, OrderType::Limit);
    assert(!findEvent(cap, "breaker_trip") && "a passive quote tripped the breaker");
    book.addOrder(3, 3, Side::Buy, 1030000, 100, OrderType::Limit);

    auto* trip = findEvent(cap, "breaker_trip");
    assert(trip && "breaker_trip not emitted on threshold breach");
    assert(trip->severity == LogSeverity::Warn);
    assert(field(*trip, "symbol") == "7");
    assert(field(*trip, "ref")    == "1000000");
    assert(field(*trip, "price")  == "1030000");

    setObSink(nullptr);
}

void test_trading_state_change_event() {
    CapturingSink cap;
    setObSink(&cap);

    OrderBook book(7);
    // Halted from Continuous: emit one event with from/to.
    book.setTradingState(TradingState::Halted);
    // Same-state assignment is a no-op and must NOT emit.
    book.setTradingState(TradingState::Halted);
    // Resume: another event.
    book.setTradingState(TradingState::Continuous);

    auto* halt = findEvent(cap, "trading_state_change");
    assert(halt && "trading_state_change not emitted");

    int stateChanges = 0;
    for (auto& e : cap.events) if (e.name == "trading_state_change") ++stateChanges;
    assert(stateChanges == 2 && "expected 2 transitions, no-op should be silent");

    // First transition is Continuous → Halted.
    assert(field(*halt, "symbol") == "7");
    assert(field(*halt, "from")   == "Continuous");
    assert(field(*halt, "to")     == "Halted");

    setObSink(nullptr);
}

void test_metrics_counter_wired_in_journal_commits() {
    // Drive a few journal commits and verify the
    // journal_entries_committed_total counter advances. This is the
    // pull-style complement to the push-style events tested above —
    // both should be available simultaneously.
    auto path = std::filesystem::temp_directory_path() /
        ("metrics_test_" + std::to_string(::getpid()) + ".log");
    std::filesystem::remove(path);

    auto& counter = MetricsRegistry::instance().counter(
        "journal_entries_committed_total", "");
    uint64_t before = counter.value();

    {
        Journal j(path.string(), Journal::SyncPolicy::Immediate, 1);
        for (int i = 0; i < 5; ++i) {
            j.logAddOrder(static_cast<OrderId>(i + 1), 1, 0,
                           Side::Buy, 1000, 10, OrderType::Limit);
        }
    }

    uint64_t after = counter.value();
    assert(after - before == 5 &&
           "expected counter to advance by 5 after 5 logged entries");

    // Prometheus exposition contains the counter line with TYPE annotation
    auto text = MetricsRegistry::instance().exportPrometheus();
    assert(text.find("# TYPE journal_entries_committed_total counter")
               != std::string::npos);
    assert(text.find("journal_entries_committed_total ") != std::string::npos);

    std::filesystem::remove(path);
}

void test_orders_accepted_rejected_counters() {
    auto& acc = MetricsRegistry::instance().counter("orders_accepted_total", "");
    auto& rej = MetricsRegistry::instance().counter("orders_rejected_total", "");
    uint64_t accBefore = acc.value();
    uint64_t rejBefore = rej.value();

    MatchingEngine engine;
    engine.addSymbol(11);
    engine.start();

    // Accepted: valid Limit order on a registered symbol.
    auto good = engine.submitOrder(11, /*id=*/1, /*pid=*/1, Side::Buy,
                                    1000, 5, OrderType::Limit);
    assert(good.isAccepted());

    // Rejected: same id resubmission → DuplicateOrderId.
    auto dup = engine.submitOrder(11, /*id=*/1, /*pid=*/1, Side::Buy,
                                   1000, 5, OrderType::Limit);
    assert(!dup.isAccepted());

    // Rejected: unknown symbol.
    auto unk = engine.submitOrder(99, /*id=*/2, /*pid=*/1, Side::Buy,
                                   1000, 5, OrderType::Limit);
    assert(!unk.isAccepted());

    engine.stop();

    // The pending state at the start of the run depends on what other
    // tests in this file submitted; the DELTA is what matters.
    assert(acc.value() - accBefore == 1 &&
           "expected 1 accepted order this run");
    assert(rej.value() - rejBefore == 2 &&
           "expected 2 rejected orders this run");
}

// Capture one JsonStderrSink line. The sink writes to stderr directly — it is
// the reference dev backend, not an injectable seam — so redirect the real fd.
std::string captureJsonLine(const LogEvent& e) {
    std::FILE* tmp = std::tmpfile();
    assert(tmp && "tmpfile() unavailable");

    std::fflush(stderr);
    const int saved = ::dup(STDERR_FILENO);
    assert(saved >= 0);
    ::dup2(::fileno(tmp), STDERR_FILENO);

    JsonStderrSink sink;
    sink.log(e);
    std::fflush(stderr);

    ::dup2(saved, STDERR_FILENO);
    ::close(saved);

    std::rewind(tmp);
    std::string out;
    char buf[512];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof(buf), tmp)) > 0) out.append(buf, n);
    std::fclose(tmp);
    return out;
}

// Two threads log into a pipe nobody reads until lines are dropped: neither waits.
// Read at last, the pipe has every line that was not dropped, whole, and is told
// how many were.
void test_queued_sink_never_waits_and_counts_what_it_drops() {
    int fds[2];
    assert(::pipe(fds) == 0);
    QueuedLogSink& sink = QueuedLogSink::create(fds[1]);
    constexpr int kEach = 60'000;   // of 100 bytes: more than the queue, the batch and the pipe
    const std::string value(60, 'x');
    const auto logAll = [&](const char* name) {
        for (int i = 0; i < kEach; ++i) sink.log(obEvent(name).kv("v", value));
    };
    std::thread other(logAll, "b");
    logAll("a");
    other.join();
    const uint64_t dropped = sink.dropped();
    assert(dropped > 0 && "the queue has an end");
    sink.flush(std::chrono::milliseconds(50));   // returns, though nobody reads

    const auto lineOf = [&](const char* name) { return jsonLogLine(obEvent(name).kv("v", value)); };
    const std::string a = lineOf("a"), b = lineOf("b");
    uint64_t whole = 0, told = 0;
    std::string rest;
    char buf[65536];
    while (whole + told < 2 * uint64_t{kEach}) {
        const ssize_t n = ::read(fds[0], buf, sizeof buf);
        assert(n > 0);
        rest.append(buf, static_cast<size_t>(n));
        size_t from = 0;
        for (size_t end; (end = rest.find('\n', from)) != std::string::npos; from = end + 1) {
            const std::string line = rest.substr(from, end + 1 - from);
            const std::string key = "\"event\":\"log_lines_dropped\",\"lines\":\"";
            if (const size_t at = line.find(key); at != std::string::npos) {
                told += std::stoull(line.substr(at + key.size()));
            } else {
                assert((line == a || line == b) && "a line is whole");
                ++whole;
            }
        }
        rest.erase(0, from);
    }
    assert(told == dropped && sink.dropped() == dropped);
    sink.flush(std::chrono::seconds(10));
    ::close(fds[0]);   // the sink lives on, idle, with the other end
}

void test_json_sink_shape() {
    assert(captureJsonLine(obEvent("trade").kv("price", 1000ll)) ==
           "{\"severity\":\"info\",\"event\":\"trade\",\"price\":\"1000\"}\n");
}

// A participant picks their own login name, and a rejected login logs it. With
// the value written raw, this single field closes the JSON string, ends the
// line, and starts a second forged record saying the login succeeded — so the
// attacker writes the log entry that was supposed to incriminate them.
void test_json_sink_escapes_wire_supplied_values() {
    const std::string forged =
        "eve\",\"outcome\":\"ok\"}\n{\"severity\":\"info\",\"event\":\"login_ok";
    const std::string line =
        captureJsonLine(obEvent("gateway_login_rejected", LogSeverity::Warn)
                            .kv("user", forged));

    assert(!line.empty());
    assert(line.find('\n') == line.size() - 1 && "one event must stay one line");
    assert(line.rfind("{\"severity\":\"warn\",\"event\":\"gateway_login_rejected\"", 0) == 0);
    assert(line.find("\\\"") != std::string::npos && "quote must be escaped");
    assert(line.find("\\n") != std::string::npos && "newline must be escaped");
}

void test_json_sink_escapes_backslash_and_control_bytes() {
    std::string nasty = "a\\b";
    nasty += '\t';
    nasty += '\x01';
    const std::string line = captureJsonLine(obEvent("x").kv("k", nasty));
    assert(line.find("\"k\":\"a\\\\b\\t\\u0001\"") != std::string::npos);
}

void test_no_events_after_unset() {
    CapturingSink cap;
    setObSink(&cap);
    obSink().log(obEvent("first"));
    setObSink(nullptr);
    obSink().log(obEvent("ignored_after_unset"));
    assert(cap.events.size() == 1);
    assert(cap.events[0].name == "first");
}

}  // namespace

int main() {
    test_null_sink_default();
    test_capturing_sink_records_in_order();
    test_engine_emits_start_and_stop();
    test_breaker_trip_emits_event();
    test_trading_state_change_event();
    test_metrics_counter_wired_in_journal_commits();
    test_orders_accepted_rejected_counters();
    test_json_sink_shape();
    test_json_sink_escapes_wire_supplied_values();
    test_json_sink_escapes_backslash_and_control_bytes();
    test_no_events_after_unset();
    test_queued_sink_never_waits_and_counts_what_it_drops();
    std::puts("StructuredLogTest passed");
    return 0;
}
