# End-to-end latency benchmark (measures ingress → completion including queue delay)
add_executable(E2EBenchmark E2EBenchmark.cpp)
target_link_libraries(E2EBenchmark PRIVATE OrderMatcher)

# Deterministic benchmark with HW timestamps (Phase 5, Week 17)
add_executable(DeterministicBenchmark DeterministicBenchmark.cpp)
target_link_libraries(DeterministicBenchmark PRIVATE OrderMatcher)

# Sustained load test with degradation detection (Phase 5, Week 17)
add_executable(SustainedLoadTest SustainedLoadTest.cpp)
target_link_libraries(SustainedLoadTest PRIVATE OrderMatcher)

# Honest three-path benchmark (single source of truth)
add_executable(HonestBenchmark HonestBenchmark.cpp)
target_link_libraries(HonestBenchmark PRIVATE OrderMatcher)

# Struct sizes and per-symbol resident memory behind docs/CapacityPlanning.md
add_executable(MemoryProbe MemoryProbe.cpp)
target_link_libraries(MemoryProbe PRIVATE OrderMatcher)

# Binary-codec microbenchmark — ITCH encode rate
add_executable(BinaryCodecBenchmark BinaryCodecBenchmark.cpp)
target_link_libraries(BinaryCodecBenchmark PRIVATE OrderMatcher)

# ─── Honest-tail benchmarks (P2-18..21) ──────────────────────────────────────
# All use the VENDORED header-only bench::BenchLatencyRecorder (BenchLatencyRecorder.h)
# and shared bench::WorkloadGenerator (RealisticWorkload.h) under benchmarks/.
# ZERO external dependencies — no HdrHistogram, no FetchContent.

# P2-18: realistic flow (power-law sizes, 44% cancel / 46% new / 8% IOC / 2% modify)
add_executable(RealisticFlowBenchmark RealisticFlowBenchmark.cpp)
target_link_libraries(RealisticFlowBenchmark PRIVATE OrderMatcher)

# P2-19: coordinated-omission correction (latency vs INTENDED start at fixed rate)
add_executable(CoordinatedOmissionBenchmark CoordinatedOmissionBenchmark.cpp)
target_link_libraries(CoordinatedOmissionBenchmark PRIVATE OrderMatcher)
# The benchmark exits 1 if any timed op did not do its job. 80k orders is the
# smallest of 20k/30k/40k/50k/60k/80k on which the default-sized pool failed
# (6,259 new orders shed; scripts/bench_x86.sh runs 200k), and it stays inside
# the timeout under ASan.
add_test(NAME CoordinatedOmissionWorkloadTest
         COMMAND CoordinatedOmissionBenchmark --orders 80000 --seed 7 --rate 6000000)
set_tests_properties(CoordinatedOmissionWorkloadTest PROPERTIES TIMEOUT 120 LABELS "project")

# P2-20: cold-cache variant (evict working set before each timed op)
add_executable(ColdCacheBenchmark ColdCacheBenchmark.cpp)
target_link_libraries(ColdCacheBenchmark PRIVATE OrderMatcher)

# H6 audit: journalMutex_ contention — engine end-to-end + critical section alone
add_executable(JournalContentionBenchmark JournalContentionBenchmark.cpp)
target_link_libraries(JournalContentionBenchmark PRIVATE OrderMatcher)

# Thread-scaling curve — MatchingEngine async thread-per-symbol path, worker sweep
add_executable(ScalingBenchmark ScalingBenchmark.cpp)
target_link_libraries(ScalingBenchmark PRIVATE OrderMatcher)

# bookLock_ contention — admin getSnapshot vs the matching path, swept on
# orders-per-level (the axis that matters) and price levels; + FlatPriceMap RSS
add_executable(SnapshotContentionBenchmark SnapshotContentionBenchmark.cpp)
target_link_libraries(SnapshotContentionBenchmark PRIVATE OrderMatcher)

# An admin read of a book against its worker, idle and saturated: the read's
# wait and the worker's rate
add_executable(AdminReadBenchmark AdminReadBenchmark.cpp)
target_link_libraries(AdminReadBenchmark PRIVATE OrderMatcher)

# Lane dropcopy: the report store's write policy (one pwrite + sync per pass of
# the report pump), alone and through the order port with and without a store.
add_executable(ReportStoreBenchmark ReportStoreBenchmark.cpp)
target_link_libraries(ReportStoreBenchmark PRIVATE OrderMatcher)
target_include_directories(ReportStoreBenchmark PRIVATE ${CMAKE_SOURCE_DIR}/tests)

# What a client waits for its answer: OrderEngine itself, over its order port.
add_executable(OrderPathBenchmark OrderPathBenchmark.cpp)
target_link_libraries(OrderPathBenchmark PRIVATE OrderMatcher)
target_include_directories(OrderPathBenchmark PRIVATE ${CMAKE_SOURCE_DIR}/tests)
