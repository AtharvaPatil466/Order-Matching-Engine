// DeterministicBenchmark — reproducible benchmark with HW timestamps.
//
// LISTENER: the engine's internal OCO observer only (every MatchingEngine book
// carries one), so the book builds and dispatches its updates; no user listener.
// Except --workload itch-listener, which attaches an ItchPublisher to the book.
//
// Roadmap Phase 5, Week 17: Deterministic Benchmark Harness
//
// Accepts a fixed seed, runs the exact same workload N times, reports
// P50, P99, P99.9, P99.99, P99.999 across all runs. Uses hardware
// timestamp counters (rdtsc on x86, cntvct_el0 on ARM).
//
// Outputs a JSON file with the full latency distribution.

#include "ItchPublisher.h"
#include "MatchingEngine.h"
#include "Utils.h"
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <vector>

#include <unistd.h>

using namespace OrderMatcher;

// ─── Hardware timestamp counter ──────────────────────────────────────────

inline uint64_t hwTimestamp() {
#if defined(__x86_64__) || defined(__i386__)
    unsigned int lo, hi;
    asm volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return (static_cast<uint64_t>(hi) << 32) | lo;
#elif defined(__aarch64__)
    uint64_t val;
    asm volatile("mrs %0, cntvct_el0" : "=r"(val));
    return val;
#else
    return static_cast<uint64_t>(
        std::chrono::steady_clock::now().time_since_epoch().count());
#endif
}

// Calibrate TSC to nanoseconds
double calibrateTscToNs() {
    constexpr int CALIBRATION_MS = 100;
    uint64_t tscStart = hwTimestamp();
    auto wallStart = std::chrono::steady_clock::now();
    
    std::this_thread::sleep_for(std::chrono::milliseconds(CALIBRATION_MS));
    
    uint64_t tscEnd = hwTimestamp();
    auto wallEnd = std::chrono::steady_clock::now();
    
    double wallNs = static_cast<double>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            wallEnd - wallStart).count());
    double tscDelta = static_cast<double>(tscEnd - tscStart);
    
    return wallNs / tscDelta;  // ns per TSC tick
}

// ─── Percentile calculation ──────────────────────────────────────────────

struct LatencyDistribution {
    uint64_t count{0};
    double   p50{0};
    double   p99{0};
    double   p999{0};
    double   p9999{0};
    double   p99999{0};
    double   mean{0};
    double   minNs{0};
    double   maxNs{0};
    double   stddev{0};
};

LatencyDistribution computeDistribution(std::vector<double>& latencies) {
    LatencyDistribution dist;
    if (latencies.empty()) return dist;
    
    std::sort(latencies.begin(), latencies.end());
    dist.count = latencies.size();
    
    auto percentile = [&](double p) -> double {
        size_t idx = static_cast<size_t>(p * static_cast<double>(latencies.size() - 1));
        return latencies[idx];
    };
    
    dist.p50    = percentile(0.50);
    dist.p99    = percentile(0.99);
    dist.p999   = percentile(0.999);
    dist.p9999  = percentile(0.9999);
    dist.p99999 = percentile(0.99999);
    dist.minNs  = latencies.front();
    dist.maxNs  = latencies.back();
    
    // Mean
    double sum = 0;
    for (double l : latencies) sum += l;
    dist.mean = sum / static_cast<double>(dist.count);
    
    // Stddev
    double sqSum = 0;
    for (double l : latencies) {
        double diff = l - dist.mean;
        sqSum += diff * diff;
    }
    dist.stddev = std::sqrt(sqSum / static_cast<double>(dist.count));
    
    return dist;
}

// ─── Generate deterministic order flow ───────────────────────────────────

struct OrderSpec {
    Side      side;
    Price     price;
    Quantity  qty;
    OrderType type;
    // Cancel targets an order submitted earlier in this same deterministic
    // stream. See generateWorkload for why the id is resolved at generation
    // time rather than at run time.
    enum class Kind : uint8_t { New, Cancel } kind = Kind::New;
    OrderId   cancelTarget = 0;
    ParticipantId participant = 0;   // 0: 1 and 2 in turn
};

// Workload shape.
//
//   AddOnly      every event is a new Limit order. The original workload, and
//                still the DEFAULT.
//   CancelHeavy  ~40% cancels against orders already resting in the book:
//                intrusive-list removal, price-level teardown, the order-id
//                lookup. Cancels are the largest share of real venue traffic
//                (RealisticFlowBenchmark models them at 44%).
//   DeepLevel    8,000 orders rest at two prices before the clock starts; the
//                events cancel from anywhere in those queues, join their backs
//                and fill their fronts. What an O(queue) step would show in,
//                and the others, spread over 100,000 ticks, would not.
//   ItchListener CancelHeavy's events with an ItchPublisher on the book: what
//                building and dispatching updates to a listener that encodes
//                every one costs the matching thread.
//   Journaled    CancelHeavy's events with a journal under group commit: a
//                record for each, and a write and sync for every batch. The file
//                is in memory where there is /dev/shm, so that this times our
//                code and not a disk; elsewhere (macOS) its P99 is the disk's.
//
// The blocking regression gate (.github/workflows/benchmark-gate.yml) times all
// five, each against the same one of the merge base.
enum class WorkloadShape { AddOnly, CancelHeavy, DeepLevel, ItchListener, Journaled };

constexpr std::pair<const char*, WorkloadShape> kShapes[] = {
    {"add-only", WorkloadShape::AddOnly},
    {"cancel-heavy", WorkloadShape::CancelHeavy},
    {"deep-level", WorkloadShape::DeepLevel},
    {"itch-listener", WorkloadShape::ItchListener},
    {"journaled", WorkloadShape::Journaled},
};

// DeepLevel: orders resting before the clock starts, half a side.
constexpr size_t   kDeepOrders = 8000;
constexpr Price    kDeepBid = 100'0000, kDeepAsk = 100'0100;
constexpr Quantity kDeepQty = 10;
constexpr ParticipantId kDeepTaker = 3;   // rests nothing

// The first kDeepOrders specs are the resting queues, not timed.
std::vector<OrderSpec> generateDeepLevel(uint64_t seed, size_t count) {
    std::mt19937_64 rng(seed);
    std::uniform_int_distribution<int> kindDist(0, 99);
    std::vector<OrderSpec> orders;
    std::vector<OrderId>   live;
    orders.reserve(kDeepOrders + count);
    const auto join = [&](Side side) {
        orders.push_back({side, side == Side::Buy ? kDeepBid : kDeepAsk, kDeepQty,
                          OrderType::Limit});
        live.push_back(static_cast<OrderId>(orders.size()));   // ids are 1-based positions
    };
    // Sides in pairs, so each side's queue alternates between the participants.
    for (size_t i = 0; i < kDeepOrders; ++i) join(i / 2 % 2 == 0 ? Side::Buy : Side::Sell);
    for (size_t i = 0; i < count; ++i) {
        const int  kind = kindDist(rng);
        const Side side = rng() % 2 == 0 ? Side::Buy : Side::Sell;
        if (kind < 45) {
            const size_t idx = rng() % live.size();
            OrderSpec cancel{};
            cancel.kind = OrderSpec::Kind::Cancel;
            cancel.cancelTarget = live[idx];
            live[idx] = live.back();
            live.pop_back();
            orders.push_back(cancel);
        } else if (kind < 90) {
            join(side);
        } else {   // takes the front of the other queue, and rests nothing
            OrderSpec taker{side, side == Side::Buy ? kDeepAsk : kDeepBid, kDeepQty,
                            OrderType::Limit};
            taker.participant = kDeepTaker;   // or self-trade prevention stops half of them
            orders.push_back(taker);
        }
    }
    return orders;
}

std::vector<OrderSpec> generateWorkload(uint64_t seed, size_t count,
                                        WorkloadShape shape) {
    std::mt19937_64 rng(seed);
    std::uniform_int_distribution<int> sideDist(0, 1);
    std::uniform_int_distribution<Price> priceDist(95'0000, 105'0000);  // $95–$105
    std::uniform_int_distribution<Quantity> qtyDist(1, 100);
    std::uniform_int_distribution<int> kindDist(0, 99);

    std::vector<OrderSpec> orders;
    orders.reserve(count);

    // Ids of orders this stream has submitted and not yet cancelled. Tracked at
    // GENERATION time, not run time, so the workload stays a pure function of
    // the seed: resolving cancel targets from the live book during the timed
    // loop would make the stream depend on which orders happened to fill, and
    // this benchmark's entire contract is that a seed reproduces a workload.
    //
    // A cancel is only emitted when this pool is non-empty, so a cancel always
    // names an order that was really submitted. It may still no-op if that
    // order has since filled — which is honest, since a venue cancels into that
    // race constantly — but it is never a cancel of an id that never existed.
    std::vector<OrderId> live;

    for (size_t i = 0; i < count; ++i) {
        OrderSpec spec;

        // 40% cancels, and only once there is something to cancel. Below the
        // new-order share on purpose: a cancel fraction at or above it drains
        // the resting pool and the benchmark ends up timing an empty book at
        // cancel-shaped labels. RealisticFlowBenchmark's header records exactly
        // that bug in an earlier version of itself.
        const bool wantCancel = shape != WorkloadShape::AddOnly &&
                                kindDist(rng) < 40 && !live.empty();

        if (wantCancel) {
            std::uniform_int_distribution<size_t> pick(0, live.size() - 1);
            const size_t idx = pick(rng);
            spec.kind = OrderSpec::Kind::Cancel;
            spec.cancelTarget = live[idx];
            live[idx] = live.back();
            live.pop_back();
        } else {
            spec.side  = sideDist(rng) == 0 ? Side::Buy : Side::Sell;
            spec.price = priceDist(rng);
            spec.qty   = qtyDist(rng);
            spec.type  = OrderType::Limit;
            spec.kind  = OrderSpec::Kind::New;
            live.push_back(static_cast<OrderId>(i + 1));
        }
        orders.push_back(spec);
    }

    return orders;
}

// ─── Write JSON output ──────────────────────────────────────────────────

// Returns false if the report could not be written. The caller must propagate
// that into the exit code: a benchmark that prints its results to stdout and
// silently fails to write its JSON looks identical to a successful run, and the
// CI gate then compares whatever partial set of files it happens to find. An
// ofstream that fails to open sets failbit and turns every subsequent
// operator<< into a no-op without raising, so the check has to be explicit.
bool writeJsonReport(const std::string& path,
                     const LatencyDistribution& dist,
                     uint64_t seed, int iterations,
                     double tscNsRatio, const std::string& mode,
                     const std::string& workload) {
    std::ofstream out(path);
    if (!out) {
        std::perror(("Failed to open: " + path).c_str());
        return false;
    }
    out << "{\n";
    out << "  \"benchmark\": \"DeterministicBenchmark\",\n";
    out << "  \"seed\": " << seed << ",\n";
    out << "  \"iterations\": " << iterations << ",\n";
    out << "  \"mode\": \"" << mode << "\",\n";
    out << "  \"workload\": \"" << workload << "\",\n";
    out << "  \"tsc_ns_ratio\": " << tscNsRatio << ",\n";
    out << "  \"count\": " << dist.count << ",\n";
    out << "  \"latency_ns\": {\n";
    out << "    \"p50\": " << dist.p50 << ",\n";
    out << "    \"p99\": " << dist.p99 << ",\n";
    out << "    \"p999\": " << dist.p999 << ",\n";
    out << "    \"p9999\": " << dist.p9999 << ",\n";
    out << "    \"p99999\": " << dist.p99999 << ",\n";
    out << "    \"mean\": " << dist.mean << ",\n";
    out << "    \"min\": " << dist.minNs << ",\n";
    out << "    \"max\": " << dist.maxNs << ",\n";
    out << "    \"stddev\": " << dist.stddev << "\n";
    out << "  }\n";
    out << "}\n";

    // Close explicitly and re-check: a full disk or a short write surfaces at
    // flush time, long after the stream was opened successfully.
    out.close();
    if (!out) {
        std::perror(("Failed to write: " + path).c_str());
        return false;
    }
    return true;
}

// ─── Main ───────────────────────────────────────────────────────────────

int main(int argc, char* argv[]) {
    uint64_t seed = 42;
    int iterations = 100;
    size_t ordersPerIteration = 10000;
    std::string outputPath = "benchmark_results.json";
    std::string mode = "full";

    // The gate's thresholds (scripts/check_benchmark_regression.py) were
    // measured per workload: changing what a name runs, or these defaults, means
    // measuring its noise again.
    const char* workloadName = "add-only";
    WorkloadShape shape = WorkloadShape::AddOnly;

    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--seed") == 0 && i + 1 < argc) {
            seed = std::stoull(argv[++i]);
        } else if (std::strcmp(argv[i], "--iterations") == 0 && i + 1 < argc) {
            iterations = std::stoi(argv[++i]);
        } else if (std::strcmp(argv[i], "--orders") == 0 && i + 1 < argc) {
            ordersPerIteration = std::stoull(argv[++i]);
        } else if (std::strcmp(argv[i], "--output") == 0 && i + 1 < argc) {
            outputPath = argv[++i];
        } else if (std::strcmp(argv[i], "--lean") == 0) {
            mode = "lean";
        } else if (std::strcmp(argv[i], "--workload") == 0 && i + 1 < argc) {
            const char* w = argv[++i];
            const auto* known = std::find_if(std::begin(kShapes), std::end(kShapes),
                [w](const auto& k) { return std::strcmp(k.first, w) == 0; });
            if (known == std::end(kShapes)) {
                std::fprintf(stderr, "unknown --workload \"%s\" (try --help)\n", w);
                return 2;
            }
            workloadName = known->first;
            shape = known->second;
        } else if (std::strcmp(argv[i], "--help") == 0) {
            std::printf("Usage: DeterministicBenchmark [--seed S] [--iterations N]\n"
                        "         [--orders N] [--output PATH] [--lean]\n"
                        "         [--workload NAME]\n\n"
                        "  add-only (default)  new Limit orders\n"
                        "  cancel-heavy        ~40%% cancels of resting orders\n"
                        "  deep-level          8,000 orders at two prices: cancels, joins, fills\n"
                        "  itch-listener       cancel-heavy with an ITCH publisher on the book\n"
                        "  journaled           cancel-heavy with a journal (group commit)\n");
            return 0;
        } else {
            std::fprintf(stderr, "unknown argument: \"%s\" (try --help)\n", argv[i]);
            return 2;
        }
    }
    
    std::printf("=== Deterministic Benchmark ===\n");
    std::printf("Seed: %llu\n", static_cast<unsigned long long>(seed));
    std::printf("Iterations: %d\n", iterations);
    std::printf("Orders/iteration: %zu\n", ordersPerIteration);
    std::printf("Mode: %s\n\n", mode.c_str());
    
    // Calibrate TSC
    std::printf("Calibrating TSC...\n");
    double tscNsRatio = calibrateTscToNs();
    std::printf("TSC ratio: %.4f ns/tick\n\n", tscNsRatio);
    
    // Generate deterministic workload
    const bool   deep = shape == WorkloadShape::DeepLevel;
    const auto   workload = deep ? generateDeepLevel(seed, ordersPerIteration)
                                 : generateWorkload(seed, ordersPerIteration, shape);
    const size_t untimed = deep ? kDeepOrders : 0;
    const bool   journaled = shape == WorkloadShape::Journaled;
    std::error_code noShm;
    const std::string journalPath =
        ((std::filesystem::is_directory("/dev/shm", noShm) ? std::filesystem::path("/dev/shm")
                                                           : std::filesystem::temp_directory_path()) /
         ("deterministic-benchmark-" + std::to_string(::getpid()) + ".wal")).string();
    uint64_t     journalBytes = 0;
    uint64_t     itchBytes = 0;   // read at the end, so no publish can be optimized away
    
    // Collect all latencies across all iterations
    std::vector<double> allLatencies;
    allLatencies.reserve(static_cast<size_t>(iterations) * ordersPerIteration);
    
    for (int iter = 0; iter < iterations; ++iter) {
        std::optional<ItchPublisher> itch;   // outlives the engine that calls it
        MatchingEngine engine;
        engine.addSymbol(1);
        if (journaled && !engine.enableJournal(journalPath, Journal::SyncPolicy::GroupCommit)) {
            std::fprintf(stderr, "journaled: cannot open %s\n", journalPath.c_str());
            return 1;
        }
        engine.start();
        if (shape == WorkloadShape::ItchListener) {
            OrderBook& book = *engine.getOrderBook(1);
            itch.emplace(book, [&itchBytes](std::string_view frame) { itchBytes += frame.size(); });
            book.setEventListener(&*itch);
        }
        
        // Set up risk limits if in full mode
        if (mode == "full") {
            RiskLimits limits;
            limits.maxOrderSize = 1000;
            limits.maxOrderNotional = 200'0000 * 1000;
            limits.maxPositionSize = 10000;
            engine.setRiskLimits(1, 1, limits);
            engine.setRiskLimits(1, 2, limits);
            engine.setRiskLimits(1, kDeepTaker, limits);
            
            if (auto* book = engine.getOrderBook(1)) {
                book->setCircuitBreakerThreshold(0.10);
                book->setReferencePrice(100'0000);
            }
        }
        
        for (size_t i = 0; i < workload.size(); ++i) {
            const auto& spec = workload[i];

            uint64_t tscStart = hwTimestamp();

            if (spec.kind == OrderSpec::Kind::Cancel) {
                engine.cancelOrder(1, spec.cancelTarget);
            } else {
                engine.processOrder(1, static_cast<OrderId>(i + 1),
                                   spec.participant != 0 ? spec.participant : (i % 2) + 1,
                                   spec.side, spec.price, spec.qty, spec.type);
            }

            uint64_t tscEnd = hwTimestamp();
            if (i < untimed) continue;
            double latencyNs = static_cast<double>(tscEnd - tscStart) * tscNsRatio;
            allLatencies.push_back(latencyNs);
        }
        
        engine.stop();
        if (journaled) {
            engine.getJournal()->flush();
            if (engine.getJournal()->halted()) {
                std::fprintf(stderr, "journaled: the journal halted\n");
                return 1;
            }
            journalBytes = engine.getJournal()->bytesOnDisk();
            std::filesystem::remove(journalPath);
        }
        
        if ((iter + 1) % 10 == 0) {
            std::printf("  Completed iteration %d/%d\n", iter + 1, iterations);
        }
    }
    
    if (shape == WorkloadShape::ItchListener && itchBytes == 0) {
        std::fprintf(stderr, "itch-listener: the publisher sent nothing\n");
        return 1;
    }

    // Each event is journaled, but for a cancel of an order that is gone.
    if (journaled && journalBytes < ordersPerIteration / 2 * sizeof(JournalEntry)) {
        std::fprintf(stderr, "journaled: only %llu bytes were journaled\n",
                     static_cast<unsigned long long>(journalBytes));
        return 1;
    }

    // Compute distribution
    auto dist = computeDistribution(allLatencies);
    
    std::printf("\n=== Results (%s mode) ===\n", mode.c_str());
    std::printf("Total samples: %llu\n", static_cast<unsigned long long>(dist.count));
    std::printf("P50:     %.0f ns\n", dist.p50);
    std::printf("P99:     %.0f ns\n", dist.p99);
    std::printf("P99.9:   %.0f ns\n", dist.p999);
    std::printf("P99.99:  %.0f ns\n", dist.p9999);
    std::printf("P99.999: %.0f ns\n", dist.p99999);
    std::printf("Mean:    %.0f ns\n", dist.mean);
    std::printf("Min:     %.0f ns\n", dist.minNs);
    std::printf("Max:     %.0f ns\n", dist.maxNs);
    std::printf("Stddev:  %.0f ns\n", dist.stddev);
    
    // Write JSON. A failure here is fatal: the CI gate's entire input is this
    // file, so reporting success without producing it is how a partial run
    // silently shrinks the sample set one side is reduced over.
    if (!writeJsonReport(outputPath, dist, seed, iterations, tscNsRatio, mode,
                         workloadName)) {
        return 1;
    }
    std::printf("\nResults written to: %s\n", outputPath.c_str());

    return 0;
}
