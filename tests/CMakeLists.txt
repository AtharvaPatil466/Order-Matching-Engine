include(FetchContent)

# Pinned by content, not just by tag. Without URL_HASH, every CI run built and
# executed whatever bytes that URL happened to serve — a tag can be moved, and
# GitHub's auto-generated archives are regenerated rather than immutable. The
# test binaries link this and run in CI with the repository checked out, so
# "whatever arrived" is a code-execution path.
#
# If the hash ever stops matching, the build fails loudly instead of building
# the new bytes. That is the point: a mismatch is something to investigate, not
# to paper over by deleting the line.
FetchContent_Declare(
  googletest
  URL      https://github.com/google/googletest/archive/refs/tags/v1.14.0.zip
  URL_HASH SHA256=1f357c27ca988c3f7c6b4bf68a9395005ac6761f034046e9dde0896e3aba00e4
  DOWNLOAD_EXTRACT_TIMESTAMP TRUE
)

FetchContent_MakeAvailable(googletest)

add_executable(UnitTests
    TestOrderBook.cpp
    RejectReasonContractTest.cpp)
target_link_libraries(UnitTests PRIVATE OrderMatcher gtest_main)

# DISCOVERY_TIMEOUT 60 on every gtest_discover_tests call below (CMake's
# default is 5s). Discovery runs the test binary with --gtest_list_tests AT
# BUILD TIME, and under a parallel build that competes with 8 compiler
# processes for CPU. When it times out the build FAILS — and it fails looking
# nothing like a timeout:
#
#     CMake Error ... GoogleTestAddTests.cmake:381 (message):
#       Error running test executable.
#       Result: Process terminated due to timeout
#     make[2]: *** [tests/CalibrationPipelineTest] Error 1
#
# no "error:" anywhere in the log, and the target deleted so the next build
# recompiles it. Observed on three different targets in one afternoon
# (CalibrationPipelineTest, SignalGeneratorTest, OptimalExecutionTest), which
# is what identifies it as load-dependent rather than one hanging binary: a
# bare re-run of the identical command succeeds.
#
# 60s is generous because the cost of being wrong is asymmetric. A slow
# discovery costs seconds; a spurious failure reddens a CI lane for reasons
# unrelated to the change under test, and a lane that goes red at random is
# a lane people stop reading.
include(GoogleTest)
# LABELS goes last in these: CMake 3.28 (Ubuntu 24.04) splits "a\;b" and drops what
# follows it, a TIMEOUT or a RESOURCE_LOCK too. It keeps the first label only.
gtest_discover_tests(UnitTests
    DISCOVERY_TIMEOUT 60
    XML_OUTPUT_DIR ${CMAKE_BINARY_DIR}/test-results
    PROPERTIES LABELS "project\;unit")

# enable_assertions(target) — applied per-test-binary so a test's own
# assert()s fire in every build type. It keeps the build type's
# optimisation level: it used to append -O0, and since the last -O wins
# that compiled every test TU at -O0 in the Release lane — including all
# the header-only engine code those TUs instantiate (Journal.h,
# FlatPriceMap, IntrusiveList, the queues), so the "Release" lane tested
# that code unoptimised (ENGTEST-6).
function(enable_assertions target)
    target_compile_options(${target} PRIVATE -UNDEBUG -g)
    set_property(TARGET ${target} PROPERTY INTERPROCEDURAL_OPTIMIZATION FALSE)
endfunction()

# Manual functional tests (assert-based)
add_executable(ManualTest ManualTest.cpp)
target_link_libraries(ManualTest PRIVATE OrderMatcher)
enable_assertions(ManualTest)
add_test(NAME ManualTest COMMAND ManualTest)
set_tests_properties(ManualTest PROPERTIES TIMEOUT 120 LABELS "project;functional")

# Stress Tests (no GTest dependency)
add_executable(StressTest StressTest.cpp)
target_link_libraries(StressTest PRIVATE OrderMatcher)
enable_assertions(StressTest)
add_test(NAME StressTest COMMAND StressTest)
set_tests_properties(StressTest PROPERTIES TIMEOUT 120 LABELS "project;stress")

# Benchmark Regression Tests (GTest, asserts p99 thresholds)
add_executable(BenchmarkRegression BenchmarkRegression.cpp)
target_link_libraries(BenchmarkRegression PRIVATE OrderMatcher gtest_main)
gtest_discover_tests(BenchmarkRegression
    DISCOVERY_TIMEOUT 60
    XML_OUTPUT_DIR ${CMAKE_BINARY_DIR}/test-results
    # RUN_SERIAL: latency thresholds are calibrated single-threaded/uncontended,
    # so these must not run concurrently with other ctest tests under -j — CPU
    # contention inflates p99 past the bar and false-fails (same principle as the
    # Debug+FI gate above: only measure/enforce in the calibrated configuration).
    PROPERTIES RUN_SERIAL TRUE LABELS "project\;benchmark-regression")

# The p99 thresholds are calibrated for an optimized Release build on x86 bare
# metal. Debug is 3-5x slower and fault injection adds hot-path overhead, so the
# threshold is only ENFORCED in a Release build without fault injection. NDEBUG
# can't carry this signal: ENABLE_ASSERTIONS=ON compiles -UNDEBUG, leaving NDEBUG
# undefined even in Release. Elsewhere the workload still runs and prints, but the
# assertion is replaced by a skip, tagged skip-ok in tests/BenchmarkRegression.cpp.
if(CMAKE_BUILD_TYPE STREQUAL "Release" AND NOT ENABLE_FAULT_INJECTION)
    target_compile_definitions(BenchmarkRegression PRIVATE OB_ENFORCE_LATENCY_THRESHOLD=1)
endif()

# Engine lifecycle surfaces: expiry timer, auctions, replay mode (H11).
add_executable(EngineLifecycleTest EngineLifecycleTest.cpp)
target_link_libraries(EngineLifecycleTest PRIVATE OrderMatcher)
enable_assertions(EngineLifecycleTest)
add_test(NAME EngineLifecycleTest COMMAND EngineLifecycleTest)
set_tests_properties(EngineLifecycleTest PROPERTIES TIMEOUT 60 LABELS "project;lifecycle")

# Participant authentication (H7). No GTest dependency.
add_executable(ParticipantAuthTest ParticipantAuthTest.cpp)
target_link_libraries(ParticipantAuthTest PRIVATE OrderMatcher)
enable_assertions(ParticipantAuthTest)
add_test(NAME ParticipantAuthTest COMMAND ParticipantAuthTest)
set_tests_properties(ParticipantAuthTest PROPERTIES TIMEOUT 60 LABELS "project;security")

# Binary gateway login frame + per-participant authorisation (H7).
add_executable(GatewayLoginTest GatewayLoginTest.cpp)
target_link_libraries(GatewayLoginTest PRIVATE OrderMatcher)
enable_assertions(GatewayLoginTest)
add_test(NAME GatewayLoginTest COMMAND GatewayLoginTest)
set_tests_properties(GatewayLoginTest PROPERTIES TIMEOUT 120 LABELS "project;security;integration")

# Out-of-range enum bytes and a non-0/1 `hidden` byte on the native wire
# (PROTO-1): rejected with InvalidFieldValue, never booked.
add_executable(GatewayFieldValidationTest GatewayFieldValidationTest.cpp)
target_link_libraries(GatewayFieldValidationTest PRIVATE OrderMatcher)
enable_assertions(GatewayFieldValidationTest)
add_test(NAME GatewayFieldValidationTest COMMAND GatewayFieldValidationTest)
set_tests_properties(GatewayFieldValidationTest PROPERTIES TIMEOUT 60 LABELS "project;protocol;security")

# The same enum checks at the engine, so every ingress has them (1.6-F1).
add_executable(EngineFieldValidationTest EngineFieldValidationTest.cpp)
target_link_libraries(EngineFieldValidationTest PRIVATE OrderMatcher)
enable_assertions(EngineFieldValidationTest)
add_test(NAME EngineFieldValidationTest COMMAND EngineFieldValidationTest)
set_tests_properties(EngineFieldValidationTest PROPERTIES TIMEOUT 60 LABELS "project;unit;security")

# Who may cancel whose order (H7). The login frame proves identity; this is
# the authorisation half it cannot reach.
add_executable(OrderOwnershipTest OrderOwnershipTest.cpp)
target_link_libraries(OrderOwnershipTest PRIVATE OrderMatcher)
enable_assertions(OrderOwnershipTest)
add_test(NAME OrderOwnershipTest COMMAND OrderOwnershipTest)
set_tests_properties(OrderOwnershipTest PROPERTIES TIMEOUT 120 LABELS "project;security;integration")

# A shutdown that outruns its budget must say which worker it is waiting on.
add_executable(ShutdownWatchdogTest ShutdownWatchdogTest.cpp)
target_link_libraries(ShutdownWatchdogTest PRIVATE OrderMatcher)
enable_assertions(ShutdownWatchdogTest)
add_test(NAME ShutdownWatchdogTest COMMAND ShutdownWatchdogTest)
set_tests_properties(ShutdownWatchdogTest PROPERTIES TIMEOUT 60 LABELS "project;lifecycle;concurrency")

# The order-entry port must refuse to serve unauthenticated (H7, GW-6), and must
# still start when it is configured or when the opt-out is explicit. Driven
# against the real binary because the decision lives in src/main.cpp.
#
# The script pins WHY each case exits, and runs the refusing cases with a
# deadline — an engine that decides to serve never exits, so an exit-code
# assertion cannot observe that failure and a command substitution would hang.
add_test(NAME GatewayRequiresCredentialsTest
         COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/gateway_requires_credentials.sh
                 $<TARGET_FILE:OrderEngine>)
set_tests_properties(GatewayRequiresCredentialsTest PROPERTIES
    TIMEOUT 180
    LABELS "project;security")

# Lane tls: the order port binds loopback by default, and a non-loopback bind
# refuses to boot unless --gateway-allow-plaintext names the risk. The engine
# speaks no TLS; the sidecar in deploy/tls does (GatewayTlsSidecarTest).
add_test(NAME GatewayRefusesPlaintextTest
         COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/gateway_refuses_plaintext.sh
                 $<TARGET_FILE:OrderEngine>)
set_tests_properties(GatewayRefusesPlaintextTest PROPERTIES
    TIMEOUT 300
    LABELS "project;security")

# Nobody's orders but the clients'. The engine used to submit 200 Limit orders
# per symbol as participants 1 and 2 before announcing readiness, and served them
# on /book. Driven against the real binary and read through /book, because the
# defect was in src/main.cpp and the harm was what clients traded against. Waits
# on /readyz, which is the only signal that cannot fire before warmup drained.
add_test(NAME EngineNoWarmupOrdersTest
         COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/engine_no_warmup_orders.sh
                 $<TARGET_FILE:OrderEngine>)
set_tests_properties(EngineNoWarmupOrdersTest PROPERTIES
    TIMEOUT 180
    LABELS "project;lifecycle")

# A resting order must survive a restart. replayJournal() was covered by tests
# and called by nothing in src/main.cpp, so the WAL was write-only and every
# restart opened an empty book. Driven against the real binary because a direct
# replayJournal() call passes on the broken tree — the function was never the
# problem, main not calling it was. The order goes in through /chaos/order (a
# real submitOrder, so it journals) and the level is compared field by field:
# a replay that restores the wrong size is worse than one that restores nothing.
add_test(NAME EngineReplaysJournalTest
         COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/engine_replays_journal.sh
                 $<TARGET_FILE:OrderEngine>)
set_tests_properties(EngineReplaysJournalTest PROPERTIES
    TIMEOUT 180
    LABELS "project;recovery")

# The other half of wiring replay in: a journal written before the boot-time
# warmup was deleted holds 200 synthetic orders per symbol, so replaying one
# restores fabricated liquidity and reports a clean recovery. Keyed on
# JournalFileHeader::contentEpoch, deliberately not a formatVersion bump — the
# records frame perfectly, so this is content trust, not layout compatibility.
# Covers the refusal, the operator's override, and that a journal this build
# wrote still replays.
# Replication was removed (roadmap 1.1 R1), so a --role / OB_NODE_ROLE refuses
# to boot instead of running as a single node nobody asked for. Deadline-driven:
# a serving engine never exits.
add_test(NAME EngineRefusesReplicationRoleTest
         COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/engine_refuses_replication_role.sh
                 $<TARGET_FILE:OrderEngine>)
set_tests_properties(EngineRefusesReplicationRoleTest PROPERTIES
    TIMEOUT 180
    LABELS "project;security")

# Lane ops: an unsafe or half-given set of replication flags refuses to boot;
# a good one starts a primary that says so on /replication.
add_test(NAME EngineReplicationFlagsTest
         COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/engine_replication_flags.sh
                 $<TARGET_FILE:OrderEngine>)
set_tests_properties(EngineReplicationFlagsTest PROPERTIES TIMEOUT 300
                     LABELS "project;security")

# Lane chaos: the Runbook's quorum procedures on three real nodes: a pair moved
# to a quorum, a planned promotion, a lost quorum, a replaced witness, a hung
# primary (exit 75), an engine behind the witness, and back to one node.
# Fixed ports 30470-30479, so one at a time.
add_test(NAME QuorumRehearsalTest
         COMMAND python3 ${CMAKE_SOURCE_DIR}/scripts/quorum_rehearsal.py $<TARGET_FILE:OrderEngine>)
set_tests_properties(QuorumRehearsalTest PROPERTIES TIMEOUT 300 LABELS "project"
                     RESOURCE_LOCK quorum_ports)
# An idle standby, replica and witness notice that their journal's file is gone.
# The same nodes on the same ports.
add_test(NAME EngineIdleStandbyJournalTest
         COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/engine_idle_standby_journal.py $<TARGET_FILE:OrderEngine>)
set_tests_properties(EngineIdleStandbyJournalTest PROPERTIES TIMEOUT 300 LABELS "project;recovery"
                     RESOURCE_LOCK quorum_ports)

# The admin port listens on loopback unless --admin-bind / OB_ADMIN_BIND widens
# it; it used to bind INADDR_ANY. Probed from one of the host's non-loopback
# addresses, the way another machine would reach it; skips (77) on a host
# without one.
# A GTD order must be gone once its time passes: OrderEngine never started the
# expiry timer, so GTD orders rested and traded forever. Drives the binary via
# /chaos/order with a GTD due in 1 s, a GTD due in 1 h and a GTC; only the first
# may disappear.
add_test(NAME EngineExpiresGtdTest
         COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/engine_expires_gtd.sh
                 $<TARGET_FILE:OrderEngine>)
set_tests_properties(EngineExpiresGtdTest PROPERTIES
    TIMEOUT 180
    LABELS "project;lifecycle")

add_test(NAME NoWallClockTimingTest
         COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/no_wall_clock_timing.sh ${CMAKE_SOURCE_DIR})
set_tests_properties(NoWallClockTimingTest PROPERTIES TIMEOUT 30 LABELS "project;benchmark")

add_test(NAME NoEphemeralTestPortsTest
         COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/no_ephemeral_test_ports.sh ${CMAKE_CURRENT_SOURCE_DIR})
set_tests_properties(NoEphemeralTestPortsTest PROPERTIES TIMEOUT 30 LABELS "project")

# Every performance number in the docs has a source row (roadmap 1.11-K5, 2.11).
add_test(NAME DocPerfNumbersSourced
         COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/doc_perf_numbers_sourced.py ${CMAKE_SOURCE_DIR})
set_tests_properties(DocPerfNumbersSourced PROPERTIES TIMEOUT 30 LABELS "project;benchmark")

add_test(NAME ImportBenchResultsTest
         COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/import_bench_results_test.sh ${CMAKE_SOURCE_DIR})
set_tests_properties(ImportBenchResultsTest PROPERTIES TIMEOUT 30 LABELS "project;benchmark")

add_test(NAME NoFixedTmpPathsTest
         COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/no_fixed_tmp_paths.sh ${CMAKE_SOURCE_DIR})
set_tests_properties(NoFixedTmpPathsTest PROPERTIES TIMEOUT 30 LABELS "project")

# Roadmap 2.1: no skip, disabled test or known-divergence marker in tests or
# benchmarks unless its line carries `skip-ok: <reason>`.
add_test(NAME NoTestSuppressionsTest
         COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/no_test_suppressions.sh ${CMAKE_SOURCE_DIR})
set_tests_properties(NoTestSuppressionsTest PROPERTIES TIMEOUT 30 LABELS "project")
add_test(NAME NoTestSuppressionsSelfTest
         COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/no_test_suppressions_selftest.sh
                 ${CMAKE_CURRENT_SOURCE_DIR})
set_tests_properties(NoTestSuppressionsSelfTest PROPERTIES TIMEOUT 30 LABELS "project")

add_test(NAME AdminBindsLoopbackTest
         COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/admin_binds_loopback.sh
                 $<TARGET_FILE:OrderEngine>)
set_tests_properties(AdminBindsLoopbackTest PROPERTIES
    TIMEOUT 180
    SKIP_RETURN_CODE 77
    LABELS "project;security")

# Roadmap 1.8-H8: `session_schedule` in the --config file drives OrderEngine's
# SessionScheduler like --session-schedule / OB_SESSION_SCHEDULE; it was read
# by nothing. A malformed value refuses to boot.
add_test(NAME EngineSessionScheduleConfigTest
         COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/engine_session_schedule_config.sh
                 $<TARGET_FILE:OrderEngine>)
set_tests_properties(EngineSessionScheduleConfigTest PROPERTIES
    TIMEOUT 180
    LABELS "project;session;lifecycle")

# Roadmap 2.12: `worker_cores` pins the async workers to the CPUs it names, and
# a list the engine cannot honour refuses to boot. Admin port 31201.
add_test(NAME EngineWorkerCoresConfigTest
         COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/engine_worker_cores_config.sh
                 $<TARGET_FILE:OrderEngine>)
set_tests_properties(EngineWorkerCoresConfigTest PROPERTIES
    TIMEOUT 180
    LABELS "project;lifecycle")

# Roadmap 1.6-F6 (STP-8): with --config, every symbol's price band comes from
# instrument.<id>.min_price / max_price before any order; a missing one refuses
# to boot. Admin port 29501.
add_test(NAME EngineRequiresPriceBandTest
         COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/engine_requires_price_band.sh
                 $<TARGET_FILE:OrderEngine>)
set_tests_properties(EngineRequiresPriceBandTest PROPERTIES
    TIMEOUT 120
    LABELS "project;lifecycle")

# Review v2 row 2 / SURF-1 / SURF-4: no order port with a price band, journal
# or per-participant limit missing unless waived by name; an unreadable config
# is fatal; configured position limits are applied. Admin port 29541.
add_test(NAME EngineRequiresControlsTest
         COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/engine_requires_controls.sh
                 $<TARGET_FILE:OrderEngine>)
set_tests_properties(EngineRequiresControlsTest PROPERTIES
    TIMEOUT 180
    LABELS "project;lifecycle;security")

# SURF-10: rate_limit.default_rate / default_burst apply at startup, not only
# on SIGHUP. Admin port 29551.
add_test(NAME EngineRateLimitConfigTest
         COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/engine_rate_limit_config.sh
                 $<TARGET_FILE:OrderEngine>)
set_tests_properties(EngineRateLimitConfigTest PROPERTIES
    TIMEOUT 120
    LABELS "project;lifecycle")

add_test(NAME EngineRefusesLegacyJournalTest
         COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/engine_refuses_legacy_journal.sh
                 $<TARGET_FILE:OrderEngine>)
set_tests_properties(EngineRefusesLegacyJournalTest PROPERTIES
    TIMEOUT 180
    LABELS "project;recovery;security")

# The engine must refuse to start on a journal it cannot read, rather than
# serving an empty book while the real orders sit unreadable on disk. Driven
# against the real binary because the decision lives in src/main.cpp; the
# script also checks the file was left byte-identical.
add_test(NAME EngineRefusesUnreadableJournalTest
         COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/refuses_unreadable_journal.sh
                 $<TARGET_FILE:OrderEngine>)
set_tests_properties(EngineRefusesUnreadableJournalTest PROPERTIES
    TIMEOUT 60
    LABELS "project;recovery")

# An argument the binary does not understand is fatal (DOC-3). It used to skip
# unknown flags, so the Runbook's `--lean` and `--replay-only` were dropped silently and
# the process started without them. Deadline-driven: the defect is "it started".
add_test(NAME CliRejectsUnknownFlagsTest
         COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/cli_rejects_unknown_flags.sh
                 $<TARGET_FILE:OrderEngine>)
set_tests_properties(CliRejectsUnknownFlagsTest PROPERTIES
    TIMEOUT 120
    LABELS "project;lifecycle")

# Durable client acknowledgements (C4). No GTest dependency.
add_executable(DurableAckTest DurableAckTest.cpp)
target_link_libraries(DurableAckTest PRIVATE OrderMatcher)
enable_assertions(DurableAckTest)
add_test(NAME DurableAckTest COMMAND DurableAckTest)
set_tests_properties(DurableAckTest PROPERTIES TIMEOUT 60 LABELS "project;durability")

# Journal Crash Recovery Tests (no GTest dependency)
add_executable(JournalCrashTest JournalCrashTest.cpp)
target_link_libraries(JournalCrashTest PRIVATE OrderMatcher)
enable_assertions(JournalCrashTest)
add_test(NAME JournalCrashTest COMMAND JournalCrashTest)
set_tests_properties(JournalCrashTest PROPERTIES TIMEOUT 120 LABELS "project;recovery")

# A per-participant kill journals its cancels and releases exposure (D6).
add_executable(KillJournalTest KillJournalTest.cpp)
target_link_libraries(KillJournalTest PRIVATE OrderMatcher)
enable_assertions(KillJournalTest)
add_test(NAME KillJournalTest COMMAND KillJournalTest)
set_tests_properties(KillJournalTest PROPERTIES TIMEOUT 60 LABELS "project;recovery")

# An elected stop stays elected across checkpoint + replay (D8).
add_executable(StopLatchCheckpointTest StopLatchCheckpointTest.cpp)
target_link_libraries(StopLatchCheckpointTest PRIVATE OrderMatcher)
enable_assertions(StopLatchCheckpointTest)
add_test(NAME StopLatchCheckpointTest COMMAND StopLatchCheckpointTest)
set_tests_properties(StopLatchCheckpointTest PROPERTIES TIMEOUT 60 LABELS "project;recovery")

# A book's reference and last trade price survive a checkpoint: the breaker
# and a market-vs-market auction cross behave as on the engine that traded.
add_executable(CheckpointPriceStateTest CheckpointPriceStateTest.cpp)
target_link_libraries(CheckpointPriceStateTest PRIVATE OrderMatcher)
enable_assertions(CheckpointPriceStateTest)
add_test(NAME CheckpointPriceStateTest COMMAND CheckpointPriceStateTest)
set_tests_properties(CheckpointPriceStateTest PROPERTIES TIMEOUT 60 LABELS "project;recovery")

# A participant's position and order-to-trade counters survive a checkpoint:
# maxPositionSize and /otr see what the engine that traded saw.
add_executable(CheckpointPositionTest CheckpointPositionTest.cpp)
target_link_libraries(CheckpointPositionTest PRIVATE OrderMatcher)
enable_assertions(CheckpointPositionTest)
add_test(NAME CheckpointPositionTest COMMAND CheckpointPositionTest)
set_tests_properties(CheckpointPositionTest PROPERTIES TIMEOUT 60 LABELS "project;recovery")

# The engine-wide position limit sees the same position after a restart —
# plain replay or checkpoint — as the engine that traded.
add_executable(RestartPositionLimitTest RestartPositionLimitTest.cpp)
target_link_libraries(RestartPositionLimitTest PRIVATE OrderMatcher)
enable_assertions(RestartPositionLimitTest)
add_test(NAME RestartPositionLimitTest COMMAND RestartPositionLimitTest)
set_tests_properties(RestartPositionLimitTest PROPERTIES TIMEOUT 60 LABELS "project;recovery")

# An iceberg's partly consumed slice survives a checkpoint: depth and the
# next aggressor see the remainder, not a fresh slice.
add_executable(CheckpointIcebergSliceTest CheckpointIcebergSliceTest.cpp)
target_link_libraries(CheckpointIcebergSliceTest PRIVATE OrderMatcher)
enable_assertions(CheckpointIcebergSliceTest)
add_test(NAME CheckpointIcebergSliceTest COMMAND CheckpointIcebergSliceTest)
set_tests_properties(CheckpointIcebergSliceTest PROPERTIES TIMEOUT 60 LABELS "project;recovery")

# Parked orders (stops, trailing stops, auction market and on-close orders)
# keep their queue order across a checkpoint.
add_executable(CheckpointParkedOrderTest CheckpointParkedOrderTest.cpp)
target_link_libraries(CheckpointParkedOrderTest PRIVATE OrderMatcher)
enable_assertions(CheckpointParkedOrderTest)
add_test(NAME CheckpointParkedOrderTest COMMAND CheckpointParkedOrderTest)
set_tests_properties(CheckpointParkedOrderTest PROPERTIES TIMEOUT 60 LABELS "project;recovery")

# A price level keeps its time priority across a checkpoint.
add_executable(CheckpointTimePriorityTest CheckpointTimePriorityTest.cpp)
target_link_libraries(CheckpointTimePriorityTest PRIVATE OrderMatcher)
enable_assertions(CheckpointTimePriorityTest)
add_test(NAME CheckpointTimePriorityTest COMMAND CheckpointTimePriorityTest)
set_tests_properties(CheckpointTimePriorityTest PROPERTIES TIMEOUT 60 LABELS "project;recovery")

# Pegged orders keep their price, queue order and reprice order across a checkpoint.
add_executable(CheckpointPeggedOrderTest CheckpointPeggedOrderTest.cpp)
target_link_libraries(CheckpointPeggedOrderTest PRIVATE OrderMatcher)
enable_assertions(CheckpointPeggedOrderTest)
add_test(NAME CheckpointPeggedOrderTest COMMAND CheckpointPeggedOrderTest)
set_tests_properties(CheckpointPeggedOrderTest PROPERTIES TIMEOUT 60 LABELS "project;recovery")

# Every order comes back from a checkpoint in every trading state, and the book
# takes its next transition as it would have; a halted or closed book restored
# empty.
add_executable(CheckpointTradingStateTest CheckpointTradingStateTest.cpp)
target_link_libraries(CheckpointTradingStateTest PRIVATE OrderMatcher)
enable_assertions(CheckpointTradingStateTest)
add_test(NAME CheckpointTradingStateTest COMMAND CheckpointTradingStateTest)
set_tests_properties(CheckpointTradingStateTest PROPERTIES TIMEOUT 120 LABELS "project;recovery")

# A checkpoint order the restart cannot put back stops the boot: replay used to
# discard the refusal and boot without it.
add_executable(CheckpointRestoreRefusedTest CheckpointRestoreRefusedTest.cpp)
target_link_libraries(CheckpointRestoreRefusedTest PRIVATE OrderMatcher)
enable_assertions(CheckpointRestoreRefusedTest)
add_test(NAME CheckpointRestoreRefusedTest COMMAND CheckpointRestoreRefusedTest)
set_tests_properties(CheckpointRestoreRefusedTest PROPERTIES TIMEOUT 60 LABELS "project;recovery")

# Property: after a checkpoint restart (B) and a plain-journal restart (C), the
# rest of a randomized flow gives the same trades, updates and books as the
# engine that never stopped (A).
add_executable(CheckpointEquivalenceTest CheckpointEquivalenceTest.cpp)
target_link_libraries(CheckpointEquivalenceTest PRIVATE OrderMatcher)
enable_assertions(CheckpointEquivalenceTest)
add_test(NAME CheckpointEquivalenceTest COMMAND CheckpointEquivalenceTest)
# 600: it runs every seed three times (breaker off, a tight band, and that with a
# dwell that ends), and every third one again on async engines; most of it is syncs.
set_tests_properties(CheckpointEquivalenceTest PROPERTIES TIMEOUT 600 LABELS "project;recovery")

# A journal entry applied live and refused on replay stops the boot.
add_executable(ReplayRefusedEntryTest ReplayRefusedEntryTest.cpp)
target_link_libraries(ReplayRefusedEntryTest PRIVATE OrderMatcher)
enable_assertions(ReplayRefusedEntryTest)
add_test(NAME ReplayRefusedEntryTest COMMAND ReplayRefusedEntryTest)
set_tests_properties(ReplayRefusedEntryTest PROPERTIES TIMEOUT 60 LABELS "project;recovery")

# A restart from a checkpoint decides as the engine that wrote it would have:
# order age, the anchored band, the volatility dwell (round 8).
add_executable(CheckpointCompleteStateTest CheckpointCompleteStateTest.cpp)
target_link_libraries(CheckpointCompleteStateTest PRIVATE OrderMatcher)
enable_assertions(CheckpointCompleteStateTest)
add_test(NAME CheckpointCompleteStateTest COMMAND CheckpointCompleteStateTest)
set_tests_properties(CheckpointCompleteStateTest PROPERTIES TIMEOUT 60 LABELS "project;recovery")

# A replace after a checkpoint applies against the order's executed quantity:
# Snapshot records carry cumQty (1.5-E1).
add_executable(ReplaceAfterCheckpointTest ReplaceAfterCheckpointTest.cpp)
target_link_libraries(ReplaceAfterCheckpointTest PRIVATE OrderMatcher)
enable_assertions(ReplaceAfterCheckpointTest)
add_test(NAME ReplaceAfterCheckpointTest COMMAND ReplaceAfterCheckpointTest)
set_tests_properties(ReplaceAfterCheckpointTest PROPERTIES TIMEOUT 60 LABELS "project;recovery")

# A CancelReplace record written before 1.5-E1 meant the new leaves; it still
# replays that way, and the journal is marked v3 before a total record lands.
add_executable(LegacyReplaceReplayTest LegacyReplaceReplayTest.cpp)
target_link_libraries(LegacyReplaceReplayTest PRIVATE OrderMatcher)
enable_assertions(LegacyReplaceReplayTest)
add_test(NAME LegacyReplaceReplayTest COMMAND LegacyReplaceReplayTest)
set_tests_properties(LegacyReplaceReplayTest PROPERTIES TIMEOUT 60 LABELS "project;recovery")

# Durable client acks cover every journaled request, not only new orders (D7).
add_executable(DurableGateCoverageTest DurableGateCoverageTest.cpp)
target_link_libraries(DurableGateCoverageTest PRIVATE OrderMatcher)
enable_assertions(DurableGateCoverageTest)
add_test(NAME DurableGateCoverageTest COMMAND DurableGateCoverageTest)
set_tests_properties(DurableGateCoverageTest PROPERTIES TIMEOUT 60 LABELS "project;recovery")

# Gateway Integration Tests
add_executable(GatewayIntegrationTest GatewayIntegrationTest.cpp)
target_link_libraries(GatewayIntegrationTest PRIVATE OrderMatcher)
enable_assertions(GatewayIntegrationTest)
add_test(NAME GatewayIntegrationTest COMMAND GatewayIntegrationTest)
set_tests_properties(GatewayIntegrationTest PROPERTIES TIMEOUT 120 LABELS "project;integration")

# Submit-result contract tests
add_executable(SubmitResultTest SubmitResultTest.cpp)
target_link_libraries(SubmitResultTest PRIVATE OrderMatcher)
enable_assertions(SubmitResultTest)
add_test(NAME SubmitResultTest COMMAND SubmitResultTest)
set_tests_properties(SubmitResultTest PROPERTIES TIMEOUT 120 LABELS "project;api")

# Hot-path pre-trade risk controls (P2-8 kill switch, P2-9 position limits,
# P2-10 fat-finger, P2-11 OTR throttle)
add_executable(RiskControlsTest RiskControlsTest.cpp)
target_link_libraries(RiskControlsTest PRIVATE OrderMatcher gtest_main)
enable_assertions(RiskControlsTest)
gtest_discover_tests(RiskControlsTest
    DISCOVERY_TIMEOUT 60
    XML_OUTPUT_DIR ${CMAKE_BINARY_DIR}/test-results
    PROPERTIES LABELS "project\;risk")

# Roadmap 1.9 I2/I3/I6: reservation ledger, hierarchical gate and graduated kill
# switch on the admission path, on both engine paths.
add_executable(RiskLedgerTest RiskLedgerTest.cpp)
target_link_libraries(RiskLedgerTest PRIVATE OrderMatcher gtest_main)
enable_assertions(RiskLedgerTest)
gtest_discover_tests(RiskLedgerTest
    DISCOVERY_TIMEOUT 60
    XML_OUTPUT_DIR ${CMAKE_BINARY_DIR}/test-results
    PROPERTIES LABELS "project\;risk")

# An admin read of a book waits for its worker's request in progress and no
# later one, and refuses if the journal halted meanwhile. No timing.
add_executable(AdminReadHandoverTest AdminReadHandoverTest.cpp)
target_link_libraries(AdminReadHandoverTest PRIVATE OrderMatcher)
enable_assertions(AdminReadHandoverTest)
add_test(NAME AdminReadHandoverTest COMMAND AdminReadHandoverTest)
set_tests_properties(AdminReadHandoverTest PROPERTIES TIMEOUT 120 LABELS "project;integration")

# AdminServer endpoint integration test (HTTP /prometheus, /health)
add_executable(AdminServerEndpointsTest AdminServerEndpointsTest.cpp)
target_link_libraries(AdminServerEndpointsTest PRIVATE OrderMatcher)
enable_assertions(AdminServerEndpointsTest)
add_test(NAME AdminServerEndpointsTest COMMAND AdminServerEndpointsTest)
# 120, not 30: its live-flow section runs 16 producers, and under TSan on a
# 2-CPU runner one pass took 9-20s.
set_tests_properties(AdminServerEndpointsTest PROPERTIES TIMEOUT 120
                     LABELS "project;ops;integration")

# Market data shared-memory schema compatibility / validation.
add_executable(MarketDataSchemaTest MarketDataSchemaTest.cpp)
target_link_libraries(MarketDataSchemaTest PRIVATE OrderMatcher)
enable_assertions(MarketDataSchemaTest)
add_test(NAME MarketDataSchemaTest COMMAND MarketDataSchemaTest)
set_tests_properties(MarketDataSchemaTest PROPERTIES TIMEOUT 30
                     LABELS "project;protocol;integration")

# Structured event sink — pluggable telemetry abstraction
add_executable(StructuredLogTest StructuredLogTest.cpp)
target_link_libraries(StructuredLogTest PRIVATE OrderMatcher)
enable_assertions(StructuredLogTest)
add_test(NAME StructuredLogTest COMMAND StructuredLogTest)
set_tests_properties(StructuredLogTest PROPERTIES TIMEOUT 30
                     LABELS "project;ops")
# A log nobody reads must not stop the shipped binary from trading.
add_test(NAME EngineStuckLogTest
         COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/engine_stuck_log.py $<TARGET_FILE:OrderEngine>)
set_tests_properties(EngineStuckLogTest PROPERTIES TIMEOUT 120 LABELS "project;ops;integration")

# Snapshot consistency under concurrent writes
add_executable(SnapshotConsistencyTest SnapshotConsistencyTest.cpp)
target_link_libraries(SnapshotConsistencyTest PRIVATE OrderMatcher)
enable_assertions(SnapshotConsistencyTest)
add_test(NAME SnapshotConsistencyTest COMMAND SnapshotConsistencyTest)
set_tests_properties(SnapshotConsistencyTest PROPERTIES TIMEOUT 30
                     LABELS "project;property")

# Property tests (assert-based randomized invariant checks)
add_executable(PropertyTest PropertyTest.cpp)
target_link_libraries(PropertyTest PRIVATE OrderMatcher)
enable_assertions(PropertyTest)
add_test(NAME PropertyTest COMMAND PropertyTest)
set_tests_properties(PropertyTest PROPERTIES TIMEOUT 180 LABELS "project;property")

# Differential fuzzer: the engine against RefMatcher.h, an independently
# written price-time FIFO matcher. Every other test here was written by
# whoever wrote the code under test; this one compares against a matcher
# derived from the DEFINITION of price-time priority, so it can disagree with
# the engine about something its author never considered.
#
# The registered run is a FIXED seed and a small operation count so CI is
# deterministic and quick. The soak is a flag, not something every push pays
# for: --seeds N --ops M (and --stats for measured generator bias).
# The corpus argument replays every recorded finding in tests/fuzz_corpus
# before fuzzing; any case that diverges fails the run.
add_executable(DifferentialFuzzTest DifferentialFuzzTest.cpp)
target_link_libraries(DifferentialFuzzTest PRIVATE OrderMatcher)
enable_assertions(DifferentialFuzzTest)
add_test(NAME DifferentialFuzzTest
         COMMAND DifferentialFuzzTest --corpus ${CMAKE_CURRENT_SOURCE_DIR}/fuzz_corpus)
# The timeout is PER ENVIRONMENT, because the environments differ by 50x and one
# number cannot serve both. Measured under ASan/UBSan:
#
#     GitHub x86 runner (the CI lane)            8.99s at dc807e1, 19.58s at 1bfa4fc
#     macOS, native                              13.8s
#     ubuntu:24.04 in Docker on Apple Silicon    470.93s, 479.27s   (native arm64)
#
# 180 is right for CI: a 9-20x margin that still fails a genuine hang in three
# minutes. The container is 25-50x slower for this test in particular —
# RefMatcher churns std::map and std::vector, and ASan's allocator in that VM is
# where the cost lands — so scripts/verify_linux.sh raises it for its own
# sanitizer lane with -DOB_DIFF_FUZZ_TIMEOUT. A single limit sized for the
# container would let CI pass a 45x slowdown or a near-hang for fifteen minutes.
#
# CORRECTION to 25a293b, which set this to 900 and is already pushed. Its message
# says this lane "has had no margin since the day it landed" and that my earlier
# claim that every lane was green at 1bfa4fc "was wrong". Both are false. CI's
# sanitizer lane passed at 1bfa4fc, in 19.58s against 180. Only the local
# container ever timed out; I read its number as though it were CI's.
set(OB_DIFF_FUZZ_TIMEOUT 180 CACHE STRING
    "ctest TIMEOUT for DifferentialFuzzTest; raise only for known-slow environments")
set_tests_properties(DifferentialFuzzTest PROPERTIES
    TIMEOUT ${OB_DIFF_FUZZ_TIMEOUT} LABELS "project;property")

# The widened differential fuzzer (1.3-C1; user decision 2): modify, replace,
# icebergs, STP modes, kill switch, execution reports. Built here but NOT an
# add_test: CI runs it under ASan/UBSan in its own blocking job
# (.github/workflows/ci.yml, wide-diff-fuzz). Exits 1 on divergence.
add_executable(WideDifferentialFuzz WideDifferentialFuzz.cpp)
target_link_libraries(WideDifferentialFuzz PRIVATE OrderMatcher)
enable_assertions(WideDifferentialFuzz)

# Stop-order fan-out bound (kMaxStopExecutionsPerSweep): one incoming order does
# bounded work, and every deferred election still fires.
add_executable(StopCascadeBoundTest StopCascadeBoundTest.cpp)
target_link_libraries(StopCascadeBoundTest PRIVATE OrderMatcher)
enable_assertions(StopCascadeBoundTest)
add_test(NAME StopCascadeBoundTest COMMAND StopCascadeBoundTest)
set_tests_properties(StopCascadeBoundTest PROPERTIES TIMEOUT 120 LABELS "project;property")

# Modify-to-zero is refused. Its own alarm(30) turns the pro-rata livelock into a
# signal, so the ctest timeout is only a backstop and never the thing that reports.
add_executable(ModifyToZeroTest ModifyToZeroTest.cpp)
target_link_libraries(ModifyToZeroTest PRIVATE OrderMatcher)
enable_assertions(ModifyToZeroTest)
add_test(NAME ModifyToZeroTest COMMAND ModifyToZeroTest)
set_tests_properties(ModifyToZeroTest PROPERTIES TIMEOUT 60 LABELS "project;property")

# The second route to the same livelock: an iceberg resting through the minQty
# path skipped the slice and entered the book at zero displayed quantity. Same
# shape as ModifyToZeroTest — both algorithms, invariant not return code, and an
# alarm(30) so the pro-rata spin fails rather than hangs.
add_executable(IcebergMinQtyTest IcebergMinQtyTest.cpp)
target_link_libraries(IcebergMinQtyTest PRIVATE OrderMatcher)
enable_assertions(IcebergMinQtyTest)
add_test(NAME IcebergMinQtyTest COMMAND IcebergMinQtyTest)
set_tests_properties(IcebergMinQtyTest PROPERTIES TIMEOUT 60 LABELS "project;property")

# Roadmap 1.8-H3 (PRIOR-5, AUCT-8): the volatility breaker trips on the first
# fill's price, never on a passive quote and never inside an auction; the
# auction reopens on a timer, and replay reproduces the trip.
add_executable(VolatilityBreakerTest VolatilityBreakerTest.cpp)
target_link_libraries(VolatilityBreakerTest PRIVATE OrderMatcher)
enable_assertions(VolatilityBreakerTest)
add_test(NAME VolatilityBreakerTest COMMAND VolatilityBreakerTest)
set_tests_properties(VolatilityBreakerTest PROPERTIES TIMEOUT 60 LABELS "project;auction")

# Roadmap 1.8-H2 (AUCT-2): parked market orders fill ahead of every limit at
# the uncross; they were queued behind limits at the clearing price.
add_executable(AuctionMarketPriorityTest AuctionMarketPriorityTest.cpp)
target_link_libraries(AuctionMarketPriorityTest PRIVATE OrderMatcher)
enable_assertions(AuctionMarketPriorityTest)
add_test(NAME AuctionMarketPriorityTest COMMAND AuctionMarketPriorityTest)
set_tests_properties(AuctionMarketPriorityTest PROPERTIES TIMEOUT 60 LABELS "project;auction")

# Roadmap 1.8-H6 (AUCT-6): clearing candidates have no cap, and an order that
# would overflow a parked list is refused before it is acked.
add_executable(AuctionCapacityTest AuctionCapacityTest.cpp)
target_link_libraries(AuctionCapacityTest PRIVATE OrderMatcher)
enable_assertions(AuctionCapacityTest)
add_test(NAME AuctionCapacityTest COMMAND AuctionCapacityTest)
set_tests_properties(AuctionCapacityTest PROPERTIES TIMEOUT 120 LABELS "project;auction")

# Roadmap 1.8-H7 (AUCT-14): market orders alone cross at the last trade price;
# the zero-imbalance tie rules of docs/MatchingRules.md Rule 7.2.
add_executable(AuctionReferencePriceTest AuctionReferencePriceTest.cpp)
target_link_libraries(AuctionReferencePriceTest PRIVATE OrderMatcher)
enable_assertions(AuctionReferencePriceTest)
add_test(NAME AuctionReferencePriceTest COMMAND AuctionReferencePriceTest)
set_tests_properties(AuctionReferencePriceTest PROPERTIES TIMEOUT 60 LABELS "project;auction")

# Roadmap 1.8-H5 (AUCT-3): self-crossing pairs are resolved by STP before
# price discovery, so they cannot move the indicative or the print.
add_executable(AuctionSelfCrossTest AuctionSelfCrossTest.cpp)
target_link_libraries(AuctionSelfCrossTest PRIVATE OrderMatcher)
enable_assertions(AuctionSelfCrossTest)
add_test(NAME AuctionSelfCrossTest COMMAND AuctionSelfCrossTest)
set_tests_properties(AuctionSelfCrossTest PROPERTIES TIMEOUT 60 LABELS "project;auction;stp")

# Roadmap 1.8-H4 (AUCT-4, MATCH-6): leaving an auction state runs the uncross
# under the same lock as the flip, and nothing else matches in an auction.
add_executable(AuctionOpenAtomicTest AuctionOpenAtomicTest.cpp)
target_link_libraries(AuctionOpenAtomicTest PRIVATE OrderMatcher)
enable_assertions(AuctionOpenAtomicTest)
add_test(NAME AuctionOpenAtomicTest COMMAND AuctionOpenAtomicTest)
set_tests_properties(AuctionOpenAtomicTest PROPERTIES TIMEOUT 60 LABELS "project;auction;session")

# Roadmap 1.8-H3 (AUCT-8, OTM-9): on-close orders still parked when the
# session ends are cancelled, not carried into tomorrow's close.
add_executable(OnCloseSessionEndTest OnCloseSessionEndTest.cpp)
target_link_libraries(OnCloseSessionEndTest PRIVATE OrderMatcher)
enable_assertions(OnCloseSessionEndTest)
add_test(NAME OnCloseSessionEndTest COMMAND OnCloseSessionEndTest)
set_tests_properties(OnCloseSessionEndTest PROPERTIES TIMEOUT 60 LABELS "project;auction;session")

# Roadmap 1.8-H7 (AUCT-7): a backward clock step is not a new trading day.
add_executable(SessionClockStepTest SessionClockStepTest.cpp)
target_link_libraries(SessionClockStepTest PRIVATE OrderMatcher)
enable_assertions(SessionClockStepTest)
add_test(NAME SessionClockStepTest COMMAND SessionClockStepTest)
set_tests_properties(SessionClockStepTest PROPERTIES TIMEOUT 60 LABELS "project;session;lifecycle")

# Roadmap 1.8-H1 (AUCT-1): trading-state changes and uncrosses are journaled
# and replayed, so the recovered book equals the live one after an auction.
add_executable(AuctionJournalReplayTest AuctionJournalReplayTest.cpp)
target_link_libraries(AuctionJournalReplayTest PRIVATE OrderMatcher)
enable_assertions(AuctionJournalReplayTest)
add_test(NAME AuctionJournalReplayTest COMMAND AuctionJournalReplayTest)
set_tests_properties(AuctionJournalReplayTest PROPERTIES TIMEOUT 60 LABELS "project;auction;journal")

# Roadmap 1.8-H8 (with 1.4-D9): the explicit session-end command retires DAY
# orders, SessionScheduler's close calls it, and --session-schedule parses.
add_executable(SessionEndTest SessionEndTest.cpp)
target_link_libraries(SessionEndTest PRIVATE OrderMatcher)
enable_assertions(SessionEndTest)
add_test(NAME SessionEndTest COMMAND SessionEndTest)
set_tests_properties(SessionEndTest PROPERTIES TIMEOUT 60 LABELS "project;session;lifecycle")

# Decision 7 (roadmap 1.8-H4): the session transition table is enforced, and
# PostClose -> PreOpen happens only for a later trading date.
add_executable(SessionTransitionTest SessionTransitionTest.cpp)
target_link_libraries(SessionTransitionTest PRIVATE OrderMatcher)
enable_assertions(SessionTransitionTest)
add_test(NAME SessionTransitionTest COMMAND SessionTransitionTest)
set_tests_properties(SessionTransitionTest PROPERTIES TIMEOUT 60 LABELS "project;session;auction")

# Roadmap 1.7-G1 (THR-1): a scheduler thread drives every session phase while
# the async workers take orders. Meaningful under TSan.
add_executable(SessionControlRaceTest SessionControlRaceTest.cpp)
target_link_libraries(SessionControlRaceTest PRIVATE OrderMatcher)
enable_assertions(SessionControlRaceTest)
add_test(NAME SessionControlRaceTest COMMAND SessionControlRaceTest)
set_tests_properties(SessionControlRaceTest PROPERTIES TIMEOUT 120
                     LABELS "project;session;concurrency")

# waitForDrain() must not count another producer's order for the caller's own.
add_executable(DrainWaitsForEveryMessageTest DrainWaitsForEveryMessageTest.cpp)
target_link_libraries(DrainWaitsForEveryMessageTest PRIVATE OrderMatcher)
enable_assertions(DrainWaitsForEveryMessageTest)
add_test(NAME DrainWaitsForEveryMessageTest COMMAND DrainWaitsForEveryMessageTest)
set_tests_properties(DrainWaitsForEveryMessageTest PROPERTIES TIMEOUT 120
                     LABELS "project;concurrency")

# Roadmap 0.12: Stop with price <= 0, Market with minQty and Pegged each left
# the book holding an order it must never hold; refused at admission.
add_executable(OrderTypeAdmissionTest OrderTypeAdmissionTest.cpp)
target_link_libraries(OrderTypeAdmissionTest PRIVATE OrderMatcher)
enable_assertions(OrderTypeAdmissionTest)
add_test(NAME OrderTypeAdmissionTest COMMAND OrderTypeAdmissionTest)
set_tests_properties(OrderTypeAdmissionTest PROPERTIES TIMEOUT 60 LABELS "project;unit")

# Stop is stop-market; trigger fields are validated (1.6-F2, OTM-4).
add_executable(StopMarketTest StopMarketTest.cpp)
target_link_libraries(StopMarketTest PRIVATE OrderMatcher)
enable_assertions(StopMarketTest)
add_test(NAME StopMarketTest COMMAND StopMarketTest)
set_tests_properties(StopMarketTest PROPERTIES TIMEOUT 60 LABELS "project;unit")

# Market+minQty behaves as IOC+minQty (1.6-F2, OTM-2).
add_executable(MarketMinQtyTest MarketMinQtyTest.cpp)
target_link_libraries(MarketMinQtyTest PRIVATE OrderMatcher)
enable_assertions(MarketMinQtyTest)
add_test(NAME MarketMinQtyTest COMMAND MarketMinQtyTest)
set_tests_properties(MarketMinQtyTest PROPERTIES TIMEOUT 60 LABELS "project;unit")

# The price band is configurable and enforced at admission (1.6-F6, STP-8).
add_executable(PriceRangeTest PriceRangeTest.cpp)
target_link_libraries(PriceRangeTest PRIVATE OrderMatcher)
enable_assertions(PriceRangeTest)
add_test(NAME PriceRangeTest COMMAND PriceRangeTest)
set_tests_properties(PriceRangeTest PROPERTIES TIMEOUT 60 LABELS "project;unit")

# The market-order collar: on by default, both algorithms (1.9 I4, MATCH-16).
add_executable(MarketCollarTest MarketCollarTest.cpp)
target_link_libraries(MarketCollarTest PRIVATE OrderMatcher gtest_main)
enable_assertions(MarketCollarTest)
gtest_discover_tests(MarketCollarTest
    NO_PRETTY_VALUES
    DISCOVERY_TIMEOUT 60
    XML_OUTPUT_DIR ${CMAKE_BINARY_DIR}/test-results
    PROPERTIES LABELS "project\;unit")

# Notional caps value Market and stop orders off the collar (1.9 I4, STP-12).
add_executable(MarketNotionalTest MarketNotionalTest.cpp)
target_link_libraries(MarketNotionalTest PRIVATE OrderMatcher gtest_main)
enable_assertions(MarketNotionalTest)
gtest_discover_tests(MarketNotionalTest
    DISCOVERY_TIMEOUT 60
    XML_OUTPUT_DIR ${CMAKE_BINARY_DIR}/test-results
    PROPERTIES LABELS "project\;risk")

# An expired GTD/DAY maker never trades, before the sweep reaches it (1.9 I9, THR-10).
add_executable(LazyExpiryTest LazyExpiryTest.cpp)
target_link_libraries(LazyExpiryTest PRIVATE OrderMatcher gtest_main)
enable_assertions(LazyExpiryTest)
gtest_discover_tests(LazyExpiryTest
    NO_PRETTY_VALUES
    DISCOVERY_TIMEOUT 60
    XML_OUTPUT_DIR ${CMAKE_BINARY_DIR}/test-results
    PROPERTIES LABELS "project\;session")

# GTD, and DAY with no session end, must carry an expiry (1.6-F6, PRIOR-7).
add_executable(ExpiryAdmissionTest ExpiryAdmissionTest.cpp)
target_link_libraries(ExpiryAdmissionTest PRIVATE OrderMatcher)
enable_assertions(ExpiryAdmissionTest)
add_test(NAME ExpiryAdmissionTest COMMAND ExpiryAdmissionTest)
set_tests_properties(ExpiryAdmissionTest PROPERTIES TIMEOUT 60 LABELS "project;unit;session")

# Roadmap 0.11 (MATCH-3): a repriced iceberg is re-sliced, so it never rests
# showing more than it holds.
add_executable(ReplaceIcebergSliceTest ReplaceIcebergSliceTest.cpp)
target_link_libraries(ReplaceIcebergSliceTest PRIVATE OrderMatcher)
enable_assertions(ReplaceIcebergSliceTest)
add_test(NAME ReplaceIcebergSliceTest COMMAND ReplaceIcebergSliceTest)
set_tests_properties(ReplaceIcebergSliceTest PROPERTIES TIMEOUT 60 LABELS "project;unit")

# Roadmap 0.11 (MATCH-4): a replace changes quantity only on an unfilled order
# and never above its original size — no over-execution, no wrapped fills.
add_executable(ReplaceQuantityTest ReplaceQuantityTest.cpp)
target_link_libraries(ReplaceQuantityTest PRIVATE OrderMatcher)
enable_assertions(ReplaceQuantityTest)
add_test(NAME ReplaceQuantityTest COMMAND ReplaceQuantityTest)
set_tests_properties(ReplaceQuantityTest PROPERTIES TIMEOUT 60 LABELS "project;unit")

# Roadmap 1.3-C2 (MATCH-14): validateIntegrity refuses a zero-quantity resting
# order, an over-showing iceberg, and fills + leaves that do not make the size.
add_executable(IntegrityOracleTest IntegrityOracleTest.cpp)
target_link_libraries(IntegrityOracleTest PRIVATE OrderMatcher)
enable_assertions(IntegrityOracleTest)
add_test(NAME IntegrityOracleTest COMMAND IntegrityOracleTest)
set_tests_properties(IntegrityOracleTest PROPERTIES TIMEOUT 60 LABELS "project;unit")

# Roadmap 1.6-F3 (MATCH-5): the stop, trailing and peg sweeps run after the
# incoming order is final, in addOrder and in cancelReplace.
add_executable(StopSweepOrderTest StopSweepOrderTest.cpp)
target_link_libraries(StopSweepOrderTest PRIVATE OrderMatcher)
enable_assertions(StopSweepOrderTest)
add_test(NAME StopSweepOrderTest COMMAND StopSweepOrderTest)
set_tests_properties(StopSweepOrderTest PROPERTIES TIMEOUT 60 LABELS "project;unit")

# GTDIFF-7: a fill's Trade reaches listeners before either side's OrderUpdate
# (MatchingRules Rule 2.5), on every path that fills.
add_executable(EventOrderTest EventOrderTest.cpp)
target_link_libraries(EventOrderTest PRIVATE OrderMatcher)
enable_assertions(EventOrderTest)
add_test(NAME EventOrderTest COMMAND EventOrderTest)
set_tests_properties(EventOrderTest PROPERTIES TIMEOUT 60 LABELS "project;unit")

# Market-data round: a book fires onTradingState once per actual change of its
# trading state, on every path, never for a refusal, never in replay.
add_executable(TradingStateEventTest TradingStateEventTest.cpp)
target_link_libraries(TradingStateEventTest PRIVATE OrderMatcher)
enable_assertions(TradingStateEventTest)
add_test(NAME TradingStateEventTest COMMAND TradingStateEventTest)
set_tests_properties(TradingStateEventTest PROPERTIES TIMEOUT 60 LABELS "project;unit")

# Market-data round: OrderBook::displayedSnapshot() is the displayed book as a
# BookSnapshotEvent, in the order forEachDisplayedOrder walks it.
add_executable(DisplayedSnapshotTest DisplayedSnapshotTest.cpp)
target_link_libraries(DisplayedSnapshotTest PRIVATE OrderMatcher)
enable_assertions(DisplayedSnapshotTest)
add_test(NAME DisplayedSnapshotTest COMMAND DisplayedSnapshotTest)
set_tests_properties(DisplayedSnapshotTest PROPERTIES TIMEOUT 60 LABELS "project;unit")

# Roadmap 1.6-F4 (STP-13): a peg never rests at or through the opposite touch
# and does not count pegs, itself included, in its reference.
add_executable(PegOrderTest PegOrderTest.cpp)
target_link_libraries(PegOrderTest PRIVATE OrderMatcher)
enable_assertions(PegOrderTest)
add_test(NAME PegOrderTest COMMAND PegOrderTest)
set_tests_properties(PegOrderTest PROPERTIES TIMEOUT 60 LABELS "project;unit")

# Roadmap 1.6-F5 (GTDIFF-2, OTM-11): the FOK and minQty pre-checks make the
# sweep's own STP decisions, count an iceberg's reserve, and skip auctions.
add_executable(FokStpLiquidityTest FokStpLiquidityTest.cpp)
target_link_libraries(FokStpLiquidityTest PRIVATE OrderMatcher)
enable_assertions(FokStpLiquidityTest)
add_test(NAME FokStpLiquidityTest COMMAND FokStpLiquidityTest)
set_tests_properties(FokStpLiquidityTest PROPERTIES TIMEOUT 60 LABELS "project;unit;stp")

# Roadmap 1.5-E2 (MATCH-2): match() asserts before printing a zero-quantity
# trade. The bad state is injected in a forked child, which must abort.
add_executable(ZeroQuantityTradeTest ZeroQuantityTradeTest.cpp)
target_link_libraries(ZeroQuantityTradeTest PRIVATE OrderMatcher)
enable_assertions(ZeroQuantityTradeTest)
add_test(NAME ZeroQuantityTradeTest COMMAND ZeroQuantityTradeTest)
set_tests_properties(ZeroQuantityTradeTest PROPERTIES TIMEOUT 60 LABELS "project;unit")

# Roadmap 1.5-E2 (MATCH-19): an iceberg is worked in at most
# kMaxIcebergSlices slices — admission and replace refuse a smaller display.
add_executable(IcebergMinDisplayTest IcebergMinDisplayTest.cpp)
target_link_libraries(IcebergMinDisplayTest PRIVATE OrderMatcher)
enable_assertions(IcebergMinDisplayTest)
add_test(NAME IcebergMinDisplayTest COMMAND IcebergMinDisplayTest)
set_tests_properties(IcebergMinDisplayTest PROPERTIES TIMEOUT 60 LABELS "project;unit")

# Roadmap 1.5-E3 (MATCH-11, MATCH-8, GTDIFF-4): every way an order ends or
# comes to rest is reported, on every path that finishes one.
add_executable(OrderLifecycleTest OrderLifecycleTest.cpp)
target_link_libraries(OrderLifecycleTest PRIVATE OrderMatcher)
enable_assertions(OrderLifecycleTest)
add_test(NAME OrderLifecycleTest COMMAND OrderLifecycleTest)
set_tests_properties(OrderLifecycleTest PROPERTIES TIMEOUT 60 LABELS "project;unit")

# JRN-4: a REAL write failure — RLIMIT_FSIZE landing mid-record, not a fault
# point — must never be reported durable, and must halt the journal (D4): the
# failed commit cut from the file, its entries kept in memory, nothing more
# written. The child reports every durability callback through a pipe.
add_executable(JournalWriteFailureTest JournalWriteFailureTest.cpp)
target_link_libraries(JournalWriteFailureTest PRIVATE OrderMatcher)
enable_assertions(JournalWriteFailureTest)
add_test(NAME JournalWriteFailureTest COMMAND JournalWriteFailureTest)
set_tests_properties(JournalWriteFailureTest PROPERTIES TIMEOUT 60 LABELS "project;recovery")

# D4: what the engine does once its journal halts — the failed request is not
# reported accepted and its events stay held, later orders and cancels are
# rejected JournalHalted (sync and async admission), no checkpoint runs, and a
# checkpoint whose own temp file fails leaves the live journal alone (h3).
add_executable(JournalHaltTest JournalHaltTest.cpp)
target_link_libraries(JournalHaltTest PRIVATE OrderMatcher)
enable_assertions(JournalHaltTest)
add_test(NAME JournalHaltTest COMMAND JournalHaltTest)
set_tests_properties(JournalHaltTest PROPERTIES TIMEOUT 60 LABELS "project;recovery")

# JOURNAL-6, DA-1, DA-2: once the journal halts no path moves a book — the kill
# switch (engine and TcpGateway), expiry, DAY and session sweeps, sync and async.
add_executable(JournalHaltFreezeTest JournalHaltFreezeTest.cpp)
target_link_libraries(JournalHaltFreezeTest PRIVATE OrderMatcher)
enable_assertions(JournalHaltFreezeTest)
add_test(NAME JournalHaltFreezeTest COMMAND JournalHaltFreezeTest)
set_tests_properties(JournalHaltFreezeTest PROPERTIES TIMEOUT 60 LABELS "project;recovery")

# JOURNAL-4: in OrderEngine's wiring every event the market-data feed receives
# finds its journal record already on disk.
add_executable(JournalRecordBeforeEventTest JournalRecordBeforeEventTest.cpp)
target_link_libraries(JournalRecordBeforeEventTest PRIVATE OrderMatcher)
enable_assertions(JournalRecordBeforeEventTest)
add_test(NAME JournalRecordBeforeEventTest COMMAND JournalRecordBeforeEventTest)
set_tests_properties(JournalRecordBeforeEventTest PROPERTIES TIMEOUT 60 LABELS "project;recovery")

# A new order, a session transition, an uncross and an expiry sweep whose record
# the disk refuses change nothing: the live book is the replayed book (Rule 2.7).
add_executable(JournalWriteAheadTest JournalWriteAheadTest.cpp)
target_link_libraries(JournalWriteAheadTest PRIVATE OrderMatcher)
enable_assertions(JournalWriteAheadTest)
add_test(NAME JournalWriteAheadTest COMMAND JournalWriteAheadTest)
set_tests_properties(JournalWriteAheadTest PROPERTIES TIMEOUT 120 LABELS "project;recovery")

# JRN-11: a refused io_uring_submit halts the journal instead of leaving the
# writer waiting forever on a chain the kernel never saw, and the refused SQEs
# never reach the disk. Fault-injection build on Linux with liburing; skips
# elsewhere.
add_executable(JournalSubmitFailureTest JournalSubmitFailureTest.cpp)
target_link_libraries(JournalSubmitFailureTest PRIVATE OrderMatcher)
enable_assertions(JournalSubmitFailureTest)
add_test(NAME JournalSubmitFailureTest COMMAND JournalSubmitFailureTest)
set_tests_properties(JournalSubmitFailureTest PROPERTIES TIMEOUT 60 LABELS "project;recovery;chaos")

# D3 (JRN-3): group commit is bounded in time. 40 acked orders, 200 ms quiet,
# SIGKILL: all 40 restored — async (OrderEngine's GroupCommit(64)) via the
# worker idle path, and a sync engine behind TcpGateway via its event loop.
# Ports 29100-29109.
add_executable(JournalSyncOutsideLockTest JournalSyncOutsideLockTest.cpp)
target_link_libraries(JournalSyncOutsideLockTest PRIVATE OrderMatcher)
enable_assertions(JournalSyncOutsideLockTest)
add_test(NAME JournalSyncOutsideLockTest COMMAND JournalSyncOutsideLockTest)
set_tests_properties(JournalSyncOutsideLockTest PROPERTIES TIMEOUT 60 LABELS "project;recovery")

add_executable(JournalCommitDelayTest JournalCommitDelayTest.cpp)
target_link_libraries(JournalCommitDelayTest PRIVATE OrderMatcher)
enable_assertions(JournalCommitDelayTest)
add_test(NAME JournalCommitDelayTest COMMAND JournalCommitDelayTest)
set_tests_properties(JournalCommitDelayTest PROPERTIES TIMEOUT 60 LABELS "project;recovery")

# D1 (JRN-1): sequence ids and trade ids never repeat across a checkpoint and a
# kill -9 — each engine life in its own process, since the allocator is global.
add_executable(JournalIdCountersTest JournalIdCountersTest.cpp)
target_link_libraries(JournalIdCountersTest PRIVATE OrderMatcher)
enable_assertions(JournalIdCountersTest)
add_test(NAME JournalIdCountersTest COMMAND JournalIdCountersTest)
set_tests_properties(JournalIdCountersTest PROPERTIES TIMEOUT 60 LABELS "project;recovery")

# The order-entry port must journal what it acknowledges. Driven against the real
# binary through the order port — acknowledge, restart, then cancel the order and
# read /book (a level changes = it survived), and cancel it again (nothing changes,
# so the probe can tell the two apart). Ports 31520-31539.
add_executable(GatewayJournalRestartTest GatewayJournalRestartTest.cpp)
target_link_libraries(GatewayJournalRestartTest PRIVATE OrderMatcher)
enable_assertions(GatewayJournalRestartTest)
add_test(NAME GatewayJournalRestartTest
         COMMAND GatewayJournalRestartTest $<TARGET_FILE:OrderEngine>)
set_tests_properties(GatewayJournalRestartTest PROPERTIES TIMEOUT 120 LABELS "project;recovery")

# Roadmap 1.2-B2: OrderEngine is the binary clients trade through. A client logs
# in on its order port, trades on symbol 1, kill -9, and the orders come back from
# the journal; a client without valid credentials is refused. Ports 31500-31509
# (order entry) and 31590-31599 (admin).
add_executable(OrderEngineGatewayTest OrderEngineGatewayTest.cpp)
target_link_libraries(OrderEngineGatewayTest PRIVATE OrderMatcher)
enable_assertions(OrderEngineGatewayTest)
add_test(NAME OrderEngineGatewayTest
         COMMAND OrderEngineGatewayTest $<TARGET_FILE:OrderEngine>)
set_tests_properties(OrderEngineGatewayTest PROPERTIES TIMEOUT 120
                     LABELS "project;recovery;security;integration")

# Lane tls: OrderEngine on its loopback order port behind the shipped stunnel
# sidecar (deploy/tls): login, orders, acks and an execution report through
# TLS; plaintext to the TLS port and the engine's port off loopback both fail;
# TLS 1.2+ with the config's suites only; the mTLS switch. Needs stunnel and
# openssl, which CI's "Ubuntu io_uring Journal" lane installs. Free ports.
add_executable(GatewayTlsSidecarTest GatewayTlsSidecarTest.cpp)
target_link_libraries(GatewayTlsSidecarTest PRIVATE OrderMatcher)
enable_assertions(GatewayTlsSidecarTest)
add_test(NAME GatewayTlsSidecarTest
         COMMAND GatewayTlsSidecarTest $<TARGET_FILE:OrderEngine> ${CMAKE_SOURCE_DIR}/deploy/tls)
set_tests_properties(GatewayTlsSidecarTest PROPERTIES TIMEOUT 180
                     SKIP_RETURN_CODE 77  # skip-ok: exits 77 only without stunnel/openssl or an address off loopback
                     LABELS "project;security;integration")

# Lane ops: the replication link through deploy/tls's mutual-TLS sidecars; a
# peer without the cluster's certificate for the right node gets nothing.
add_executable(ReplicationSidecarMtlsTest ReplicationSidecarMtlsTest.cpp)
target_link_libraries(ReplicationSidecarMtlsTest PRIVATE OrderMatcher)
enable_assertions(ReplicationSidecarMtlsTest)
add_test(NAME ReplicationSidecarMtlsTest
         COMMAND ReplicationSidecarMtlsTest ${CMAKE_SOURCE_DIR}/deploy/tls)
set_tests_properties(ReplicationSidecarMtlsTest PROPERTIES TIMEOUT 180
                     SKIP_RETURN_CODE 77  # skip-ok: exits 77 only without stunnel/openssl
                     LABELS "project;security;integration")

# Lane dropcopy: OrderEngine with --report-store and a drop-copy credential; a
# fill missed before kill -9 is resumed after the restart. Ports 31800-31809
# (order entry) and 31850-31859 (admin), below the ephemeral range.
add_executable(OrderEngineDropCopyTest OrderEngineDropCopyTest.cpp)
target_link_libraries(OrderEngineDropCopyTest PRIVATE OrderMatcher)
enable_assertions(OrderEngineDropCopyTest)
add_test(NAME OrderEngineDropCopyTest
         COMMAND OrderEngineDropCopyTest $<TARGET_FILE:OrderEngine>)
set_tests_properties(OrderEngineDropCopyTest PROPERTIES TIMEOUT 120
                     LABELS "project;recovery;security;integration")

# Roadmap 1.3-C4 (2.8): kill -9 OrderEngine at a random point in a stream of
# adds and cancels, restart on the same journal, and require every acknowledged
# order present and every acknowledged cancel still applied. Ports 31540-31559.
add_executable(CrashRecoveryE2ETest CrashRecoveryE2ETest.cpp)
target_link_libraries(CrashRecoveryE2ETest PRIVATE OrderMatcher)
enable_assertions(CrashRecoveryE2ETest)
add_test(NAME CrashRecoveryE2ETest
         COMMAND CrashRecoveryE2ETest $<TARGET_FILE:OrderEngine>)
set_tests_properties(CrashRecoveryE2ETest PROPERTIES TIMEOUT 120 LABELS "project;recovery")
# Lane pipeline: the binary syncs its journal in groups by default; the same
# kill -9 checks with one sync per append. One at a time: both take ports
# from 31540 up.
add_test(NAME CrashRecoveryE2ETest_Immediate
         COMMAND CrashRecoveryE2ETest $<TARGET_FILE:OrderEngine>)
set_tests_properties(CrashRecoveryE2ETest_Immediate PROPERTIES TIMEOUT 120
                     ENVIRONMENT "OB_JOURNAL_SYNC=immediate" LABELS "project;recovery")
set_tests_properties(CrashRecoveryE2ETest CrashRecoveryE2ETest_Immediate PROPERTIES
                     RESOURCE_LOCK crash_recovery_e2e_ports)

# A GTD order entered on the order port must be gone once its time passes.
# Black-box: a GTD due in 1 s, a GTD due in 1 h and a GTC; after the wait, /book
# holds the last two only. Ports 31560-31564 and 31570-31574.
add_executable(GatewayExpiresGtdTest GatewayExpiresGtdTest.cpp)
target_link_libraries(GatewayExpiresGtdTest PRIVATE OrderMatcher)
enable_assertions(GatewayExpiresGtdTest)
add_test(NAME GatewayExpiresGtdTest
         COMMAND GatewayExpiresGtdTest $<TARGET_FILE:OrderEngine>)
set_tests_properties(GatewayExpiresGtdTest PROPERTIES TIMEOUT 120 LABELS "project;lifecycle")

# OrderEngine's market-data ring takes one writer at a time (LF-2) though every
# worker publishes. Black-box; a race shows as a non-zero exit under
# ThreadSanitizer. Ports 31565-31569 and 31575-31579.
add_executable(GatewayMarketDataThreadTest GatewayMarketDataThreadTest.cpp)
target_link_libraries(GatewayMarketDataThreadTest PRIVATE OrderMatcher)
enable_assertions(GatewayMarketDataThreadTest)
add_test(NAME GatewayMarketDataThreadTest
         COMMAND GatewayMarketDataThreadTest $<TARGET_FILE:OrderEngine>)
set_tests_properties(GatewayMarketDataThreadTest PROPERTIES TIMEOUT 120
                     LABELS "project;concurrency")

# Immediate means durable when the append RETURNS, on every commit path. The
# io_uring path submitted the fsync and returned before it completed, so on Linux
# the order-entry Ack could precede durability. Passes on the synchronous path
# either way; the regression it pins is Linux io_uring, where it was found.
add_executable(JournalImmediateDurableTest JournalImmediateDurableTest.cpp)
target_link_libraries(JournalImmediateDurableTest PRIVATE OrderMatcher)
enable_assertions(JournalImmediateDurableTest)
add_test(NAME JournalImmediateDurableTest COMMAND JournalImmediateDurableTest)
set_tests_properties(JournalImmediateDurableTest PROPERTIES TIMEOUT 60 LABELS "project;recovery")

# Journal::lastIndex() names the same record for ever: across batches, refused
# commits, checkpoints, restarts and kill -9.
add_executable(JournalIndexAcrossCheckpointTest JournalIndexAcrossCheckpointTest.cpp)
target_link_libraries(JournalIndexAcrossCheckpointTest PRIVATE OrderMatcher)
enable_assertions(JournalIndexAcrossCheckpointTest)
add_test(NAME JournalIndexAcrossCheckpointTest COMMAND JournalIndexAcrossCheckpointTest)
set_tests_properties(JournalIndexAcrossCheckpointTest PROPERTIES TIMEOUT 120 LABELS "project;recovery")

# Journal format v4: the layout, a real v3 file, and what replay refuses.
add_executable(JournalFormatV4Test JournalFormatV4Test.cpp)
target_link_libraries(JournalFormatV4Test PRIVATE OrderMatcher)
target_compile_definitions(JournalFormatV4Test PRIVATE
    OB_JOURNAL_V3_FIXTURE="${CMAKE_CURRENT_SOURCE_DIR}/fixtures/journal_v3.wal")
enable_assertions(JournalFormatV4Test)
add_test(NAME JournalFormatV4Test COMMAND JournalFormatV4Test)
set_tests_properties(JournalFormatV4Test PROPERTIES TIMEOUT 120 LABELS "project;recovery")

# The journal's half of replication: appendReplicated, durableIndex, the tail
# reader and the rewrite gate.
add_executable(JournalReplicatedAppendTest JournalReplicatedAppendTest.cpp)
target_link_libraries(JournalReplicatedAppendTest PRIVATE OrderMatcher)
enable_assertions(JournalReplicatedAppendTest)
add_test(NAME JournalReplicatedAppendTest COMMAND JournalReplicatedAppendTest)
set_tests_properties(JournalReplicatedAppendTest PROPERTIES TIMEOUT 120 LABELS "project;recovery;concurrency")

# The replication link (ReplicationLink.h): the standby's journal is the
# primary's, record for record, wherever the connection breaks; both ends
# refuse a peer that differs; and a stream of a lower term is refused.
add_executable(ReplicationShipTest ReplicationShipTest.cpp)
target_link_libraries(ReplicationShipTest PRIVATE OrderMatcher)
enable_assertions(ReplicationShipTest)
add_test(NAME ReplicationShipTest COMMAND ReplicationShipTest)
set_tests_properties(ReplicationShipTest PROPERTIES TIMEOUT 300 LABELS "project;recovery;concurrency")
add_executable(ReplicationHandshakeTest ReplicationHandshakeTest.cpp)
target_link_libraries(ReplicationHandshakeTest PRIVATE OrderMatcher)
enable_assertions(ReplicationHandshakeTest)
add_test(NAME ReplicationHandshakeTest COMMAND ReplicationHandshakeTest)
set_tests_properties(ReplicationHandshakeTest PROPERTIES TIMEOUT 300 LABELS "project;recovery;concurrency")
add_executable(StandbyRefusesLowerTermTest StandbyRefusesLowerTermTest.cpp)
target_link_libraries(StandbyRefusesLowerTermTest PRIVATE OrderMatcher)
enable_assertions(StandbyRefusesLowerTermTest)
add_test(NAME StandbyRefusesLowerTermTest COMMAND StandbyRefusesLowerTermTest)
set_tests_properties(StandbyRefusesLowerTermTest PROPERTIES TIMEOUT 300 LABELS "project;recovery;concurrency")

# Quorum replication (ReplicationQuorum.h): a divergent suffix is cut durably
# before anything is written after it.
add_executable(ReplicaTruncatesDivergentSuffixTest ReplicaTruncatesDivergentSuffixTest.cpp)
target_link_libraries(ReplicaTruncatesDivergentSuffixTest PRIVATE OrderMatcher ${CMAKE_DL_LIBS})
enable_assertions(ReplicaTruncatesDivergentSuffixTest)
add_test(NAME ReplicaTruncatesDivergentSuffixTest COMMAND ReplicaTruncatesDivergentSuffixTest)
set_tests_properties(ReplicaTruncatesDivergentSuffixTest PROPERTIES TIMEOUT 300 LABELS "project;recovery;concurrency")

# The quorum protocol without sockets: three nodes, a hostile network, and the
# model's properties after every step.
add_executable(QuorumModelTest QuorumModelTest.cpp)
target_link_libraries(QuorumModelTest PRIVATE OrderMatcher ${CMAKE_DL_LIBS})
enable_assertions(QuorumModelTest)
add_test(NAME QuorumModelTest COMMAND QuorumModelTest)
set_tests_properties(QuorumModelTest PROPERTIES TIMEOUT 600 LABELS "project;property;recovery")

# The same protocol over sockets, and the vote across kill -9.
add_executable(QuorumCommitTest QuorumCommitTest.cpp)
target_link_libraries(QuorumCommitTest PRIVATE OrderMatcher)
enable_assertions(QuorumCommitTest)
add_test(NAME QuorumCommitTest COMMAND QuorumCommitTest)
set_tests_properties(QuorumCommitTest PROPERTIES TIMEOUT 300 LABELS "project;recovery")

add_executable(QuorumCopyTest QuorumCopyTest.cpp)
target_link_libraries(QuorumCopyTest PRIVATE OrderMatcher)
enable_assertions(QuorumCopyTest)
add_test(NAME QuorumCopyTest COMMAND QuorumCopyTest)
set_tests_properties(QuorumCopyTest PROPERTIES TIMEOUT 60 LABELS "project;recovery")

add_executable(RejoinAfterCheckpointTest RejoinAfterCheckpointTest.cpp)
target_link_libraries(RejoinAfterCheckpointTest PRIVATE OrderMatcher)
enable_assertions(RejoinAfterCheckpointTest)
add_test(NAME RejoinAfterCheckpointTest COMMAND RejoinAfterCheckpointTest)
set_tests_properties(RejoinAfterCheckpointTest PROPERTIES TIMEOUT 300 LABELS "project;recovery")

add_executable(VoteDurabilityTest VoteDurabilityTest.cpp)
target_link_libraries(VoteDurabilityTest PRIVATE OrderMatcher ${CMAKE_DL_LIBS})
enable_assertions(VoteDurabilityTest)
add_test(NAME VoteDurabilityTest COMMAND VoteDurabilityTest)
set_tests_properties(VoteDurabilityTest PROPERTIES TIMEOUT 120 LABELS "project;recovery")

# The node's durable term: never lower after a crash, and a damaged file stops
# the boot.
add_executable(TermStoreTest TermStoreTest.cpp)
target_link_libraries(TermStoreTest PRIVATE OrderMatcher)
enable_assertions(TermStoreTest)
add_test(NAME TermStoreTest COMMAND TermStoreTest)
set_tests_properties(TermStoreTest PROPERTIES TIMEOUT 120 LABELS "project;recovery")

# Journal replay determinism property test
add_executable(JournalReplayPropertyTest JournalReplayPropertyTest.cpp)
target_link_libraries(JournalReplayPropertyTest PRIVATE OrderMatcher)
enable_assertions(JournalReplayPropertyTest)
add_test(NAME JournalReplayPropertyTest COMMAND JournalReplayPropertyTest)
set_tests_properties(JournalReplayPropertyTest PROPERTIES TIMEOUT 60
                     LABELS "project;property")

# Fault-injection scaffold tests
add_executable(FaultInjectorTest FaultInjectorTest.cpp)
target_link_libraries(FaultInjectorTest PRIVATE OrderMatcher)
enable_assertions(FaultInjectorTest)
add_test(NAME FaultInjectorTest COMMAND FaultInjectorTest)
set_tests_properties(FaultInjectorTest PROPERTIES TIMEOUT 60 LABELS "project;chaos")

# Pool exhaustion chaos test — exercises CapacityExhausted reject path.
add_executable(PoolExhaustionTest PoolExhaustionTest.cpp)
target_link_libraries(PoolExhaustionTest PRIVATE OrderMatcher)
enable_assertions(PoolExhaustionTest)
add_test(NAME PoolExhaustionTest COMMAND PoolExhaustionTest)
set_tests_properties(PoolExhaustionTest PROPERTIES TIMEOUT 60 LABELS "project;chaos")

# Pool capacity monitoring + controlled degradation (P3-8): utilization gauge,
# 80% warn, 95% shed (PoolCapacityExceeded), 100% kill-switch-like alert.
add_executable(PoolCapacityTest PoolCapacityTest.cpp)
target_link_libraries(PoolCapacityTest PRIVATE OrderMatcher)
enable_assertions(PoolCapacityTest)
add_test(NAME PoolCapacityTest COMMAND PoolCapacityTest)
set_tests_properties(PoolCapacityTest PROPERTIES TIMEOUT 30 LABELS "project;ops")

# Order lifecycle audit trail (include/AuditLog.h)
add_executable(AuditLogTest AuditLogTest.cpp)
target_link_libraries(AuditLogTest PRIVATE OrderMatcher)
enable_assertions(AuditLogTest)
add_test(NAME AuditLogTest COMMAND AuditLogTest)
set_tests_properties(AuditLogTest PROPERTIES TIMEOUT 30 LABELS "project;compliance")

# Journal chaos test — only meaningful when ENABLE_FAULT_INJECTION=ON, but
# always built so the harness compiles in both configurations.
add_executable(JournalChaosTest JournalChaosTest.cpp)
target_link_libraries(JournalChaosTest PRIVATE OrderMatcher)
enable_assertions(JournalChaosTest)
add_test(NAME JournalChaosTest COMMAND JournalChaosTest)
set_tests_properties(JournalChaosTest PROPERTIES TIMEOUT 60 LABELS "project;chaos")

# Journal corruption test — bit-flip and fsync-fail faults.
add_executable(JournalCorruptionTest JournalCorruptionTest.cpp)
target_link_libraries(JournalCorruptionTest PRIVATE OrderMatcher)
enable_assertions(JournalCorruptionTest)
add_test(NAME JournalCorruptionTest COMMAND JournalCorruptionTest)
set_tests_properties(JournalCorruptionTest PROPERTIES TIMEOUT 60 LABELS "project;chaos")

# Journal ack-durability test — onDurable must fire strictly after a successful
# durable sync, never before / when fsync is skipped.
add_executable(JournalAckDurabilityTest JournalAckDurabilityTest.cpp)
target_link_libraries(JournalAckDurabilityTest PRIVATE OrderMatcher)
enable_assertions(JournalAckDurabilityTest)
add_test(NAME JournalAckDurabilityTest COMMAND JournalAckDurabilityTest)
set_tests_properties(JournalAckDurabilityTest PROPERTIES TIMEOUT 60 LABELS "project;chaos")

# Journal crash-replay test — kill -9 mid-journal-write, restart, replay, and
# assert the recovered state equals the pre-crash committed state with contiguous
# sequences across the crash boundary. Portable (fdatasync/F_FULLFSYNC path);
# richer torn-write coverage when configured with -DENABLE_FAULT_INJECTION=ON.
add_executable(JournalCrashReplayTest JournalCrashReplayTest.cpp)
target_link_libraries(JournalCrashReplayTest PRIVATE OrderMatcher)
enable_assertions(JournalCrashReplayTest)
add_test(NAME JournalCrashReplayTest COMMAND JournalCrashReplayTest)
set_tests_properties(JournalCrashReplayTest PROPERTIES TIMEOUT 60 LABELS "project;recovery;chaos")

# Gateway chaos test — fragmented recv + spurious EAGAIN.
add_executable(GatewayChaosTest GatewayChaosTest.cpp)
target_link_libraries(GatewayChaosTest PRIVATE OrderMatcher)
enable_assertions(GatewayChaosTest)
add_test(NAME GatewayChaosTest COMMAND GatewayChaosTest)
set_tests_properties(GatewayChaosTest PROPERTIES TIMEOUT 90 LABELS "project;chaos")

# Queue chaos test — spurious push failures + spurious pop empties.
add_executable(QueueChaosTest QueueChaosTest.cpp)
target_link_libraries(QueueChaosTest PRIVATE OrderMatcher)
enable_assertions(QueueChaosTest)
add_test(NAME QueueChaosTest COMMAND QueueChaosTest)
set_tests_properties(QueueChaosTest PROPERTIES TIMEOUT 60 LABELS "project;chaos")

# MpscQueue concurrency regression (H5) — multi-producer enqueueSafe against a
# draining consumer. Its real value is under TSan: pre-fix, the plain readPos_
# raced with pop(). Labelled "concurrency" so the TSan lane can select it.
add_executable(MpscQueueRaceTest MpscQueueRaceTest.cpp)
target_link_libraries(MpscQueueRaceTest PRIVATE OrderMatcher)
enable_assertions(MpscQueueRaceTest)
add_test(NAME MpscQueueRaceTest COMMAND MpscQueueRaceTest)
set_tests_properties(MpscQueueRaceTest PROPERTIES TIMEOUT 120 LABELS "project;concurrency")

# H1 — cancels racing gracefulShutdown() must not touch freed pool memory.
# Only meaningful under ASan/TSan; in Release it is a smoke test.
add_executable(ShutdownCancelRaceTest ShutdownCancelRaceTest.cpp)
target_link_libraries(ShutdownCancelRaceTest PRIVATE OrderMatcher)
enable_assertions(ShutdownCancelRaceTest)
add_test(NAME ShutdownCancelRaceTest COMMAND ShutdownCancelRaceTest)
set_tests_properties(ShutdownCancelRaceTest PROPERTIES TIMEOUT 120
                     LABELS "project;lifecycle;concurrency")

# The session-end DAY sweep runs on each book's worker in async mode: every
# event of a book on its worker, no DAY cancel released ahead of its sync.
add_executable(DaySweepWorkerTest DaySweepWorkerTest.cpp)
target_link_libraries(DaySweepWorkerTest PRIVATE OrderMatcher)
enable_assertions(DaySweepWorkerTest)
add_test(NAME DaySweepWorkerTest COMMAND DaySweepWorkerTest)
set_tests_properties(DaySweepWorkerTest PROPERTIES TIMEOUT 120
                     LABELS "project;session;lifecycle;recovery")

# Worker refusals (amend outcomes, apply-time rejects) while a session ends.
# Meaningful under TSan: no book mutated off its worker.
add_executable(DaySweepAmendRaceTest DaySweepAmendRaceTest.cpp)
target_link_libraries(DaySweepAmendRaceTest PRIVATE OrderMatcher)
enable_assertions(DaySweepAmendRaceTest)
add_test(NAME DaySweepAmendRaceTest COMMAND DaySweepAmendRaceTest)
set_tests_properties(DaySweepAmendRaceTest PROPERTIES TIMEOUT 120
                     LABELS "project;session;concurrency")

# Roadmap 1.7-G2 (LF-5): stopAsync() under live producers — no push into a
# freed queue, no acked order left unapplied. Meaningful under ASan/TSan.
add_executable(StopAsyncRaceTest StopAsyncRaceTest.cpp)
target_link_libraries(StopAsyncRaceTest PRIVATE OrderMatcher)
enable_assertions(StopAsyncRaceTest)
add_test(NAME StopAsyncRaceTest COMMAND StopAsyncRaceTest)
set_tests_properties(StopAsyncRaceTest PROPERTIES TIMEOUT 120
                     LABELS "project;lifecycle;concurrency")

# Async workers are pinned inside the CPUs the process may use (taskset, a
# cpuset), never to CPU <worker index> outside them. Linux only; skips (77)
# where there is no affinity mask, or fewer than 3 allowed CPUs.
add_executable(WorkerPinTest WorkerPinTest.cpp)
target_link_libraries(WorkerPinTest PRIVATE OrderMatcher)
enable_assertions(WorkerPinTest)
add_test(NAME WorkerPinTest COMMAND WorkerPinTest)
set_tests_properties(WorkerPinTest PROPERTIES TIMEOUT 60 SKIP_RETURN_CODE 77
                     LABELS "project;lifecycle;concurrency")

# Kill-switch completeness (C5) — the safety control must be complete, not
# best-effort: after setKillSwitch returns, zero resting orders may survive.
# Exercises the async path with a small ring and maxPushRetries=1, the only
# regime where the dropped-control-message bug manifests.
add_executable(KillSwitchCompletenessTest KillSwitchCompletenessTest.cpp)
target_link_libraries(KillSwitchCompletenessTest PRIVATE OrderMatcher)
enable_assertions(KillSwitchCompletenessTest)
add_test(NAME KillSwitchCompletenessTest COMMAND KillSwitchCompletenessTest)
set_tests_properties(KillSwitchCompletenessTest PROPERTIES TIMEOUT 120 LABELS "project;risk;concurrency")

# Checkpoint chaos test — rewriteAtomically atomicity under faults.
add_executable(CheckpointChaosTest CheckpointChaosTest.cpp)
target_link_libraries(CheckpointChaosTest PRIVATE OrderMatcher)
enable_assertions(CheckpointChaosTest)
add_test(NAME CheckpointChaosTest COMMAND CheckpointChaosTest)
set_tests_properties(CheckpointChaosTest PROPERTIES TIMEOUT 60 LABELS "project;chaos")

# Combined chaos test — full pipeline (gateway+queue+journal) soak.
add_executable(CombinedChaosTest CombinedChaosTest.cpp)
target_link_libraries(CombinedChaosTest PRIVATE OrderMatcher)
enable_assertions(CombinedChaosTest)
add_test(NAME CombinedChaosTest COMMAND CombinedChaosTest)
set_tests_properties(CombinedChaosTest PROPERTIES TIMEOUT 120 LABELS "project;chaos")

# ITCH 5.0 market-data publisher + codec tests
add_executable(ItchPublisherTest ItchPublisherTest.cpp)
target_link_libraries(ItchPublisherTest PRIVATE OrderMatcher)
enable_assertions(ItchPublisherTest)
add_test(NAME ItchPublisherTest COMMAND ItchPublisherTest)
set_tests_properties(ItchPublisherTest PROPERTIES TIMEOUT 30
                     LABELS "project;protocol")

# Gap recovery: publish over MoldUDP64, drop datagrams, recover the holes from
# the packet journal, and assert the replayed book still equals the engine's.
add_executable(GapRecoveryReconstructionTest GapRecoveryReconstructionTest.cpp)
target_link_libraries(GapRecoveryReconstructionTest PRIVATE OrderMatcher)
enable_assertions(GapRecoveryReconstructionTest)
add_test(NAME GapRecoveryReconstructionTest COMMAND GapRecoveryReconstructionTest)
set_tests_properties(GapRecoveryReconstructionTest PROPERTIES TIMEOUT 60
                     LABELS "project;protocol;recovery")

# L2 incremental feed fidelity: apply only onMarketData updates and assert the
# reconstructed depth equals the engine's. Covers the blind spot the L3 test
# cannot reach, since that one compares against getSnapshot() directly.
add_executable(MarketDataL2ReconstructionTest MarketDataL2ReconstructionTest.cpp)
target_link_libraries(MarketDataL2ReconstructionTest PRIVATE OrderMatcher)
enable_assertions(MarketDataL2ReconstructionTest)
add_test(NAME MarketDataL2ReconstructionTest COMMAND MarketDataL2ReconstructionTest)
set_tests_properties(MarketDataL2ReconstructionTest PROPERTIES TIMEOUT 60
                     LABELS "project;protocol")

# ITCH 5.0 feed fidelity: replay the wire stream into an independent book and
# assert it equals the engine's displayed depth (hidden excluded, iceberg
# sliced). Pins the L3 feed against the L2 snapshot so they cannot drift.
add_executable(ItchReconstructionTest ItchReconstructionTest.cpp)
target_link_libraries(ItchReconstructionTest PRIVATE OrderMatcher)
enable_assertions(ItchReconstructionTest)
add_test(NAME ItchReconstructionTest COMMAND ItchReconstructionTest)
set_tests_properties(ItchReconstructionTest PROPERTIES TIMEOUT 60
                     LABELS "project;protocol")

# LF-5 x MD-9: stopAsyncPublishing() with a resync pending while a matching
# thread publishes. The producer waits at the closed gate holding the book lock;
# the stop thread's resync must not need that lock.
add_executable(ItchStopResyncDeadlockTest ItchStopResyncDeadlockTest.cpp)
target_link_libraries(ItchStopResyncDeadlockTest PRIVATE OrderMatcher)
enable_assertions(ItchStopResyncDeadlockTest)
add_test(NAME ItchStopResyncDeadlockTest COMMAND ItchStopResyncDeadlockTest)
set_tests_properties(ItchStopResyncDeadlockTest PROPERTIES TIMEOUT 60
                     LABELS "project;protocol;concurrency")

# ITCH 5.0 exact wire byte-layout / field-offset tests (C / X / P)
add_executable(ItchByteLayoutTest ItchByteLayoutTest.cpp)
target_link_libraries(ItchByteLayoutTest PRIVATE OrderMatcher)
enable_assertions(ItchByteLayoutTest)
add_test(NAME ItchByteLayoutTest COMMAND ItchByteLayoutTest)
set_tests_properties(ItchByteLayoutTest PROPERTIES TIMEOUT 30
                     LABELS "project;protocol")

# SoupBinTCP transport: envelope codec, framer, session state machine
add_executable(SoupBinTcpTest SoupBinTcpTest.cpp)
target_link_libraries(SoupBinTcpTest PRIVATE OrderMatcher)
enable_assertions(SoupBinTcpTest)
add_test(NAME SoupBinTcpTest COMMAND SoupBinTcpTest)
set_tests_properties(SoupBinTcpTest PROPERTIES TIMEOUT 30
                     LABELS "project;protocol")

# MoldUDP64 multicast transport: header, batched publisher, gap-detecting subscriber
add_executable(MoldUDP64Test MoldUDP64Test.cpp)
target_link_libraries(MoldUDP64Test PRIVATE OrderMatcher)
enable_assertions(MoldUDP64Test)
add_test(NAME MoldUDP64Test COMMAND MoldUDP64Test)
set_tests_properties(MoldUDP64Test PROPERTIES TIMEOUT 30
                     LABELS "project;protocol")

# ITCH-over-MoldUDP64 transport over real loopback UDP
add_executable(ItchUdpTransportTest ItchUdpTransportTest.cpp)
target_link_libraries(ItchUdpTransportTest PRIVATE OrderMatcher)
enable_assertions(ItchUdpTransportTest)
add_test(NAME ItchUdpTransportTest COMMAND ItchUdpTransportTest)
set_tests_properties(ItchUdpTransportTest PROPERTIES TIMEOUT 30
                     LABELS "project;protocol;integration")

# ITCH gap-recovery: journal + retransmission service over loopback TCP
add_executable(ItchRetransmissionTest ItchRetransmissionTest.cpp)
target_link_libraries(ItchRetransmissionTest PRIVATE OrderMatcher)
enable_assertions(ItchRetransmissionTest)
add_test(NAME ItchRetransmissionTest COMMAND ItchRetransmissionTest)
set_tests_properties(ItchRetransmissionTest PROPERTIES TIMEOUT 30
                     LABELS "project;protocol;integration;recovery")

# Integrated MD publish stack: engine → ITCH → UDP + journal → retransmission
add_executable(ItchMarketDataFeedTest ItchMarketDataFeedTest.cpp)
target_link_libraries(ItchMarketDataFeedTest PRIVATE OrderMatcher)
enable_assertions(ItchMarketDataFeedTest)
add_test(NAME ItchMarketDataFeedTest COMMAND ItchMarketDataFeedTest)
set_tests_properties(ItchMarketDataFeedTest PROPERTIES TIMEOUT 30
                     LABELS "project;protocol;integration;recovery")

# The venue-wide ITCH feed: one MoldUDP64 session, sequence, journal and
# retransmission service for every book; the sequence survives a restart.
add_executable(ItchVenueFeedTest ItchVenueFeedTest.cpp)
target_link_libraries(ItchVenueFeedTest PRIVATE OrderMatcher)
enable_assertions(ItchVenueFeedTest)
add_test(NAME ItchVenueFeedTest COMMAND ItchVenueFeedTest)
set_tests_properties(ItchVenueFeedTest PROPERTIES TIMEOUT 60
                     LABELS "project;protocol;integration;recovery")
# The file-backed retransmission store: re-requests answered from disk however
# old, across a restart, a crash's sequence hole, a torn tail and a full disk.
add_executable(MoldStoreTest MoldStoreTest.cpp)
target_link_libraries(MoldStoreTest PRIVATE OrderMatcher)
enable_assertions(MoldStoreTest)
add_test(NAME MoldStoreTest COMMAND MoldStoreTest)
set_tests_properties(MoldStoreTest PROPERTIES TIMEOUT 60
                     LABELS "project;protocol;integration;recovery")

# The standard MoldUDP64 re-request over UDP: a 20-byte request, downstream
# packets back from the feed's journal; malformed requests ignored, the answer
# capped and rate-limited (it is a UDP amplifier).
add_executable(MoldRequestServerTest MoldRequestServerTest.cpp)
target_link_libraries(MoldRequestServerTest PRIVATE OrderMatcher)
enable_assertions(MoldRequestServerTest)
add_test(NAME MoldRequestServerTest COMMAND MoldRequestServerTest)
set_tests_properties(MoldRequestServerTest PROPERTIES TIMEOUT 60
                     LABELS "project;protocol;integration;recovery")

# The venue feed fills its datagrams: messages wait for the next tick() or a
# full datagram, numbered and journaled at publish time; a system event and
# stop() send what is pending; a halt sends only what the reservation covers.
add_executable(ItchVenueFeedBatchTest ItchVenueFeedBatchTest.cpp)
target_link_libraries(ItchVenueFeedBatchTest PRIVATE OrderMatcher)
enable_assertions(ItchVenueFeedBatchTest)
add_test(NAME ItchVenueFeedBatchTest COMMAND ItchVenueFeedBatchTest)
set_tests_properties(ItchVenueFeedBatchTest PROPERTIES TIMEOUT 120
                     LABELS "project;protocol;integration;recovery")
# P3-1: ITCH publication decoupled from the matching thread (async ring +
# dedicated publisher thread; matching thread only does a non-blocking push)
add_executable(ItchPublisherAsyncTest ItchPublisherAsyncTest.cpp)
target_link_libraries(ItchPublisherAsyncTest PRIVATE OrderMatcher)
enable_assertions(ItchPublisherAsyncTest)
add_test(NAME ItchPublisherAsyncTest COMMAND ItchPublisherAsyncTest)
set_tests_properties(ItchPublisherAsyncTest PROPERTIES TIMEOUT 60
                     LABELS "project;protocol;concurrency")

# Roadmap 1.7-G2 (LF-5): stopAsyncPublishing() under a live producer — no push
# into a freed ring, no event lost. Meaningful under ASan/TSan.
add_executable(ItchTeardownRaceTest ItchTeardownRaceTest.cpp)
target_link_libraries(ItchTeardownRaceTest PRIVATE OrderMatcher)
enable_assertions(ItchTeardownRaceTest)
add_test(NAME ItchTeardownRaceTest COMMAND ItchTeardownRaceTest)
set_tests_properties(ItchTeardownRaceTest PROPERTIES TIMEOUT 120
                     LABELS "project;protocol;concurrency")

# P3-2: 10k-packet burst gap recovery — service keeps up, live UDP feed not
# stalled by TCP retransmit, journal ring holds the backlog without overflow
add_executable(MoldUDP64BurstRecoveryTest MoldUDP64BurstRecoveryTest.cpp)
target_link_libraries(MoldUDP64BurstRecoveryTest PRIVATE OrderMatcher)
enable_assertions(MoldUDP64BurstRecoveryTest)
add_test(NAME MoldUDP64BurstRecoveryTest COMMAND MoldUDP64BurstRecoveryTest)
set_tests_properties(MoldUDP64BurstRecoveryTest PROPERTIES TIMEOUT 90
                     LABELS "project;protocol;integration;recovery")

# P3-3: MoldUDP64 sequence-number continuity across a restart (persist the
# high-water on each group commit; resume from it, never rewind to 1)
add_executable(MoldSeqPersistenceTest MoldSeqPersistenceTest.cpp)
target_link_libraries(MoldSeqPersistenceTest PRIVATE OrderMatcher)
enable_assertions(MoldSeqPersistenceTest)
add_test(NAME MoldSeqPersistenceTest COMMAND MoldSeqPersistenceTest)
set_tests_properties(MoldSeqPersistenceTest PROPERTIES TIMEOUT 30
                     LABELS "project;protocol;durability;recovery")

# UDP gap recovery: reorder buffer (hold-and-drain out-of-order datagrams, NAK
# only the new gap) + sender retransmit window.
add_executable(UdpGapRecoveryTest UdpGapRecoveryTest.cpp)
target_link_libraries(UdpGapRecoveryTest PRIVATE OrderMatcher)
enable_assertions(UdpGapRecoveryTest)
add_test(NAME UdpGapRecoveryTest COMMAND UdpGapRecoveryTest)
set_tests_properties(UdpGapRecoveryTest PROPERTIES TIMEOUT 30
                     LABELS "project;protocol;recovery")

# STP occupancy counter (P1-2): O(1) self-trade pre-check replacing the O(depth)
# scan. Parity test — the counter must always equal a ground-truth resting scan
# across fill/cancel/STP/expiry/iceberg-reorder/pro-rata/uncross.
add_executable(StpOccupancyTest StpOccupancyTest.cpp)
target_link_libraries(StpOccupancyTest PRIVATE OrderMatcher)
enable_assertions(StpOccupancyTest)
add_test(NAME StpOccupancyTest COMMAND StpOccupancyTest)
set_tests_properties(StpOccupancyTest PROPERTIES TIMEOUT 30
                     LABELS "project;matching;stp")

# GTD virtual clock deterministic replay tests
# Graceful shutdown with state persistence (P3-6): GTD/GTC persist + restore,
# DAY cancelled at session end, in-flight IOC/partial-fill drained.
add_executable(GracefulShutdownTest GracefulShutdownTest.cpp)
target_link_libraries(GracefulShutdownTest PRIVATE OrderMatcher)
enable_assertions(GracefulShutdownTest)
add_test(NAME GracefulShutdownTest COMMAND GracefulShutdownTest)
set_tests_properties(GracefulShutdownTest PROPERTIES TIMEOUT 60
                     LABELS "project;persistence")

# One checkpoint at a time (THR-6): a second is skipped, gracefulShutdown's
# waits. The overlap is forced by parking the first in a log sink, not raced.
add_executable(CheckpointConcurrencyTest CheckpointConcurrencyTest.cpp)
target_link_libraries(CheckpointConcurrencyTest PRIVATE OrderMatcher)
enable_assertions(CheckpointConcurrencyTest)
add_test(NAME CheckpointConcurrencyTest COMMAND CheckpointConcurrencyTest)
set_tests_properties(CheckpointConcurrencyTest PROPERTIES TIMEOUT 60
                     LABELS "project;persistence")

add_executable(GTDReplayTest GTDReplayTest.cpp)
target_link_libraries(GTDReplayTest PRIVATE OrderMatcher)
enable_assertions(GTDReplayTest)
add_test(NAME GTDReplayTest COMMAND GTDReplayTest)
set_tests_properties(GTDReplayTest PROPERTIES TIMEOUT 60
                     LABELS "project;property;replay")

# Market data feed schema compatibility tests
add_executable(MdFeedSchemaCompatTest MdFeedSchemaCompatTest.cpp)
target_link_libraries(MdFeedSchemaCompatTest PRIVATE OrderMatcher)
enable_assertions(MdFeedSchemaCompatTest)
add_test(NAME MdFeedSchemaCompatTest COMMAND MdFeedSchemaCompatTest)
set_tests_properties(MdFeedSchemaCompatTest PROPERTIES TIMEOUT 30
                     LABELS "project;protocol;schema")

# A lapped shared-memory subscriber must never accept a torn entry (LF-1).
add_executable(MarketDataTornReadTest MarketDataTornReadTest.cpp)
target_link_libraries(MarketDataTornReadTest PRIVATE OrderMatcher)
enable_assertions(MarketDataTornReadTest)
add_test(NAME MarketDataTornReadTest COMMAND MarketDataTornReadTest)
set_tests_properties(MarketDataTornReadTest PROPERTIES TIMEOUT 60
                     LABELS "project;protocol;concurrency")

# A lapped or orphaned shared-memory subscriber gets an explicit Gap/Reset (MD-12).
add_executable(MarketDataGapTest MarketDataGapTest.cpp)
target_link_libraries(MarketDataGapTest PRIVATE OrderMatcher)
enable_assertions(MarketDataGapTest)
add_test(NAME MarketDataGapTest COMMAND MarketDataGapTest)
set_tests_properties(MarketDataGapTest PROPERTIES TIMEOUT 30
                     LABELS "project;protocol;recovery")

# Config system tests
add_executable(ConfigTest ConfigTest.cpp)
target_link_libraries(ConfigTest PRIVATE OrderMatcher)
enable_assertions(ConfigTest)
add_test(NAME ConfigTest COMMAND ConfigTest)
set_tests_properties(ConfigTest PROPERTIES TIMEOUT 15
                     LABELS "project;config")

# Startup config validation (P3-7): fail-fast on bad instrument/participant/
# journal config.
add_executable(ConfigValidationTest ConfigValidationTest.cpp)
target_link_libraries(ConfigValidationTest PRIVATE OrderMatcher)
enable_assertions(ConfigValidationTest)
add_test(NAME ConfigValidationTest COMMAND ConfigValidationTest)
set_tests_properties(ConfigValidationTest PROPERTIES TIMEOUT 15
                     LABELS "project;config")

# Lane ops: the configuration hash the replication handshake compares.
add_executable(ConfigHashTest ConfigHashTest.cpp)
target_link_libraries(ConfigHashTest PRIVATE OrderMatcher)
enable_assertions(ConfigHashTest)
add_test(NAME ConfigHashTest COMMAND ConfigHashTest)
set_tests_properties(ConfigHashTest PROPERTIES TIMEOUT 15 LABELS "project;config")

# AlertDispatcher webhook tests
add_executable(AlertDispatcherTest AlertDispatcherTest.cpp)
target_link_libraries(AlertDispatcherTest PRIVATE OrderMatcher)
enable_assertions(AlertDispatcherTest)
add_test(NAME AlertDispatcherTest COMMAND AlertDispatcherTest)
set_tests_properties(AlertDispatcherTest PROPERTIES TIMEOUT 30
                     LABELS "project;ops")

# recordInterval must COUNT a sub-tick op, not drop it. The old guard threw away
# the fastest samples, biasing every published percentile upward.
add_executable(LatencyTrackerIntervalTest LatencyTrackerIntervalTest.cpp)
target_link_libraries(LatencyTrackerIntervalTest PRIVATE OrderMatcher)
enable_assertions(LatencyTrackerIntervalTest)
add_test(NAME LatencyTrackerIntervalTest COMMAND LatencyTrackerIntervalTest)
set_tests_properties(LatencyTrackerIntervalTest PROPERTIES TIMEOUT 30
                     LABELS "project;unit")

# Roadmap 1.7-G3 (BENCH-8): the engine's latency histograms read while the
# workers write them. Meaningful under TSan.
add_executable(E2ELatencyRaceTest E2ELatencyRaceTest.cpp)
target_link_libraries(E2ELatencyRaceTest PRIVATE OrderMatcher)
enable_assertions(E2ELatencyRaceTest)
add_test(NAME E2ELatencyRaceTest COMMAND E2ELatencyRaceTest)
set_tests_properties(E2ELatencyRaceTest PROPERTIES TIMEOUT 120
                     LABELS "project;concurrency")

# Sequence ids are now handed out in per-thread BLOCKS to remove a contended
# global fetch_add. Uniqueness across threads is the property that change could
# break, and SubmitResultTest only covers the single-threaded case.
add_executable(SequenceIdBlockTest SequenceIdBlockTest.cpp)
target_link_libraries(SequenceIdBlockTest PRIVATE OrderMatcher)
enable_assertions(SequenceIdBlockTest)
add_test(NAME SequenceIdBlockTest COMMAND SequenceIdBlockTest)
set_tests_properties(SequenceIdBlockTest PROPERTIES TIMEOUT 60
                     LABELS "project;unit")

# The single-publisher-thread invariant that lets MoldUDP64Publisher::nextSeq_
# stay a plain uint64_t: correct single-threaded and construct-here-publish-
# there use pass, a second thread advancing the sequence aborts (fork'd death
# test, assertions-on builds only).
add_executable(MoldPublishThreadTest MoldPublishThreadTest.cpp)
target_link_libraries(MoldPublishThreadTest PRIVATE OrderMatcher)
enable_assertions(MoldPublishThreadTest)
add_test(NAME MoldPublishThreadTest COMMAND MoldPublishThreadTest)
set_tests_properties(MoldPublishThreadTest PROPERTIES TIMEOUT 30
                     LABELS "project;protocol;concurrency")

# H18 — the capacity monitor is wired into a real engine, not just unit-tested
# in isolation: startAsync installs the resource callbacks and runs the
# monitor, a breach reaches the structured sink, stopAsync joins promptly.
add_executable(CapacityMonitorIntegrationTest CapacityMonitorIntegrationTest.cpp)
target_link_libraries(CapacityMonitorIntegrationTest PRIVATE OrderMatcher)
enable_assertions(CapacityMonitorIntegrationTest)
add_test(NAME CapacityMonitorIntegrationTest COMMAND CapacityMonitorIntegrationTest)
set_tests_properties(CapacityMonitorIntegrationTest PROPERTIES TIMEOUT 60
                     LABELS "project;ops")

# Session scheduler: deterministic daily-lifecycle sequencing via virtual clock
add_executable(SessionSchedulerTest TestSessionScheduler.cpp)
target_link_libraries(SessionSchedulerTest PRIVATE OrderMatcher)
enable_assertions(SessionSchedulerTest)
add_test(NAME SessionSchedulerTest COMMAND SessionSchedulerTest)
set_tests_properties(SessionSchedulerTest PROPERTIES TIMEOUT 30
                     LABELS "project;session;lifecycle")

# Auction price discovery, NOII indicative/imbalance, volatility-auction lifecycle
add_executable(AuctionSessionTest TestAuctionSession.cpp)
target_link_libraries(AuctionSessionTest PRIVATE OrderMatcher)
enable_assertions(AuctionSessionTest)
add_test(NAME AuctionSessionTest COMMAND AuctionSessionTest)
set_tests_properties(AuctionSessionTest PROPERTIES TIMEOUT 30
                     LABELS "project;session;auction")

# Advanced order types: MIT, market sweep protection, OCO via the engine
# Critical correctness regression tests (from AUDIT_REPORT.md section 1)
# C1 — what OrderStatus::CancelledBySTP is allowed to mean. Pins the
# classification (not a fill, not an OCO trigger, terminal, distinct from
# client-initiated Cancelled) independently of the matching paths that emit it.
add_executable(StpSemanticsTest StpSemanticsTest.cpp)
target_link_libraries(StpSemanticsTest PRIVATE OrderMatcher gtest_main)
gtest_discover_tests(StpSemanticsTest
    DISCOVERY_TIMEOUT 60
    XML_OUTPUT_DIR ${CMAKE_BINARY_DIR}/test-results
    PROPERTIES LABELS "project\;matching\;stp")

add_executable(CriticalFixesTest CriticalFixesTest.cpp)
target_link_libraries(CriticalFixesTest PRIVATE OrderMatcher gtest_main)
gtest_discover_tests(CriticalFixesTest
    DISCOVERY_TIMEOUT 60
    XML_OUTPUT_DIR ${CMAKE_BINARY_DIR}/test-results
    PROPERTIES LABELS "project\;correctness")

add_executable(AdvancedOrdersTest TestAdvancedOrders.cpp)
target_link_libraries(AdvancedOrdersTest PRIVATE OrderMatcher)
enable_assertions(AdvancedOrdersTest)
add_test(NAME AdvancedOrdersTest COMMAND AdvancedOrdersTest)
set_tests_properties(AdvancedOrdersTest PROPERTIES TIMEOUT 30
                     LABELS "project;orders;advanced")

# Maker-taker fee/rebate engine
add_executable(FeeEngineTest TestFeeEngine.cpp)
target_link_libraries(FeeEngineTest PRIVATE OrderMatcher)
enable_assertions(FeeEngineTest)
add_test(NAME FeeEngineTest COMMAND FeeEngineTest)
set_tests_properties(FeeEngineTest PROPERTIES TIMEOUT 30
                     LABELS "project;compliance;fees")

# CAT-format audit-trail reporter
add_executable(CatReporterTest TestCatReporter.cpp)
target_link_libraries(CatReporterTest PRIVATE OrderMatcher)
enable_assertions(CatReporterTest)
add_test(NAME CatReporterTest COMMAND CatReporterTest)
set_tests_properties(CatReporterTest PROPERTIES TIMEOUT 30
                     LABELS "project;compliance;audit")

# Multi-tier hierarchical risk limits + fat-finger
add_executable(HierarchicalRiskTest TestHierarchicalRisk.cpp)
target_link_libraries(HierarchicalRiskTest PRIVATE OrderMatcher)
enable_assertions(HierarchicalRiskTest)
add_test(NAME HierarchicalRiskTest COMMAND HierarchicalRiskTest)
set_tests_properties(HierarchicalRiskTest PROPERTIES TIMEOUT 30
                     LABELS "project;compliance;risk")

# Risk / fees / audit wired end-to-end through the engine
add_executable(ComplianceTest TestCompliance.cpp)
target_link_libraries(ComplianceTest PRIVATE OrderMatcher)
enable_assertions(ComplianceTest)
add_test(NAME ComplianceTest COMMAND ComplianceTest)
set_tests_properties(ComplianceTest PROPERTIES TIMEOUT 30
                     LABELS "project;compliance;integration")

# Shadow mode divergence detection test
add_executable(ShadowModeTest ShadowModeTest.cpp)
target_link_libraries(ShadowModeTest PRIVATE OrderMatcher gtest_main)
gtest_discover_tests(ShadowModeTest
    DISCOVERY_TIMEOUT 60
    XML_OUTPUT_DIR ${CMAKE_BINARY_DIR}/test-results
    PROPERTIES LABELS "project\;shadow\;integration")

# ContingencyManager OCO linkage tests (assert-based, engine-agnostic)
add_executable(ContingencyManagerTest TestContingencyManager.cpp)
target_link_libraries(ContingencyManagerTest PRIVATE OrderMatcher)
enable_assertions(ContingencyManagerTest)
add_test(NAME ContingencyManagerTest COMMAND ContingencyManagerTest)
set_tests_properties(ContingencyManagerTest PROPERTIES TIMEOUT 30
                     LABELS "project;orders;oco")

# Market impact models: Almgren-Chriss and square-root law (header-only)
add_executable(ImpactModelTest TestImpactModel.cpp)
target_link_libraries(ImpactModelTest PRIVATE OrderMatcher gtest_main)
gtest_discover_tests(ImpactModelTest
    DISCOVERY_TIMEOUT 60
    XML_OUTPUT_DIR ${CMAKE_BINARY_DIR}/test-results
    PROPERTIES LABELS "project\;quant\;impact")

# Agent-based market simulation: NoiseTrader, MarketMaker, InformedTrader, SimulationDriver
add_executable(SimulationTest TestSimulation.cpp)
target_link_libraries(SimulationTest PRIVATE OrderMatcherResearch gtest_main)
gtest_discover_tests(SimulationTest
    DISCOVERY_TIMEOUT 60
    XML_OUTPUT_DIR ${CMAKE_BINARY_DIR}/test-results
    PROPERTIES LABELS "project\;simulation")

# Roadmap 2.6: no research or simulation symbol in the engine library or a
# shipped binary. Labelled project so every lane checks its own build.
add_test(NAME NoResearchInEngineTest
         COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/no_research_in_engine.sh
                 $<TARGET_FILE:OrderMatcher> $<TARGET_FILE:OrderEngine>)
set_tests_properties(NoResearchInEngineTest PROPERTIES TIMEOUT 60 LABELS "project")

# Roadmap 2.4: every guarantee marked in README, Compliance, Verification and
# ProductionReadiness has a docs/CLAIMS.md row whose tests exist (ctest -N).
add_test(NAME ClaimsCheckTest
         COMMAND python3 ${CMAKE_SOURCE_DIR}/scripts/check_claims.py
                 ${CMAKE_SOURCE_DIR} ${CMAKE_BINARY_DIR} ${CMAKE_CTEST_COMMAND})
set_tests_properties(ClaimsCheckTest PROPERTIES TIMEOUT 60 LABELS "project")

# Research replay harness: journal-driven replay with trade/book-update callbacks
add_executable(TestResearchHarness TestResearchHarness.cpp)
target_link_libraries(TestResearchHarness PRIVATE OrderMatcher gtest_main)
gtest_discover_tests(TestResearchHarness
    DISCOVERY_TIMEOUT 60
    XML_OUTPUT_DIR ${CMAKE_BINARY_DIR}/test-results
    PROPERTIES LABELS "project\;research\;unit")

# Microstructure metrics: effective spread, realized spread, Kyle's lambda, Amihud, VPIN
add_executable(TestMicrostructureMetrics TestMicrostructureMetrics.cpp)
target_link_libraries(TestMicrostructureMetrics PRIVATE OrderMatcher gtest_main)
gtest_discover_tests(TestMicrostructureMetrics
    DISCOVERY_TIMEOUT 60
    XML_OUTPUT_DIR ${CMAKE_BINARY_DIR}/test-results
    PROPERTIES LABELS "project\;research\;unit")

# Almgren-Chriss optimal execution trajectory planner (header-only)
add_executable(OptimalExecutionTest TestOptimalExecution.cpp)
target_link_libraries(OptimalExecutionTest PRIVATE OrderMatcher gtest_main)
gtest_discover_tests(OptimalExecutionTest
    DISCOVERY_TIMEOUT 60
    XML_OUTPUT_DIR ${CMAKE_BINARY_DIR}/test-results
    PROPERTIES LABELS "project\;quant\;execution")

# Execution quality analytics: IS decomposition, VWAP/TWAP benchmarks, spread capture
add_executable(ExecutionAnalyticsTest TestExecutionAnalytics.cpp)
target_link_libraries(ExecutionAnalyticsTest PRIVATE OrderMatcher gtest_main)
gtest_discover_tests(ExecutionAnalyticsTest
    DISCOVERY_TIMEOUT 60
    XML_OUTPUT_DIR ${CMAKE_BINARY_DIR}/test-results
    PROPERTIES LABELS "project\;quant\;execution")

add_executable(OrderFlowAnalyticsTest TestOrderFlowAnalytics.cpp)
target_link_libraries(OrderFlowAnalyticsTest PRIVATE OrderMatcher gtest_main)
gtest_discover_tests(OrderFlowAnalyticsTest
    DISCOVERY_TIMEOUT 60
    XML_OUTPUT_DIR ${CMAKE_BINARY_DIR}/test-results
    PROPERTIES LABELS "project\;quant\;microstructure")

add_executable(ResearchSerializerTest TestResearchSerializer.cpp)
target_link_libraries(ResearchSerializerTest PRIVATE OrderMatcherResearch gtest_main)
gtest_discover_tests(ResearchSerializerTest
    DISCOVERY_TIMEOUT 60
    XML_OUTPUT_DIR ${CMAKE_BINARY_DIR}/test-results
    PROPERTIES LABELS "project\;quant\;serializer")

# VPIN (Volume-Synchronized Probability of Informed Trading) calculator
add_executable(VPINTest TestVPINCalculator.cpp)
target_link_libraries(VPINTest PRIVATE OrderMatcher gtest_main)
gtest_discover_tests(VPINTest
    DISCOVERY_TIMEOUT 60
    XML_OUTPUT_DIR ${CMAKE_BINARY_DIR}/test-results
    PROPERTIES LABELS "project\;quant\;microstructure")

add_executable(SpreadDecompositionTest TestSpreadDecomposition.cpp)
target_link_libraries(SpreadDecompositionTest PRIVATE OrderMatcher gtest_main)
gtest_discover_tests(SpreadDecompositionTest
    DISCOVERY_TIMEOUT 60
    XML_OUTPUT_DIR ${CMAKE_BINARY_DIR}/test-results
    PROPERTIES LABELS "project\;quant\;microstructure")

add_executable(CalibrationPipelineTest TestCalibrationPipeline.cpp)
target_link_libraries(CalibrationPipelineTest PRIVATE OrderMatcher gtest_main)
gtest_discover_tests(CalibrationPipelineTest
    DISCOVERY_TIMEOUT 60
    XML_OUTPUT_DIR ${CMAKE_BINARY_DIR}/test-results
    PROPERTIES LABELS "project\;quant\;backtest")

add_executable(BacktestEngineTest TestBacktestEngine.cpp)
target_link_libraries(BacktestEngineTest PRIVATE OrderMatcher gtest_main)
gtest_discover_tests(BacktestEngineTest
    DISCOVERY_TIMEOUT 60
    XML_OUTPUT_DIR ${CMAKE_BINARY_DIR}/test-results
    PROPERTIES LABELS "project\;quant\;backtest")

add_executable(SignalGeneratorTest TestSignalGenerator.cpp)
target_link_libraries(SignalGeneratorTest PRIVATE OrderMatcher gtest_main)
gtest_discover_tests(SignalGeneratorTest
    DISCOVERY_TIMEOUT 60
    XML_OUTPUT_DIR ${CMAKE_BINARY_DIR}/test-results
    PROPERTIES LABELS "project\;quant\;signals")

add_executable(ResearchDashboardTest TestResearchDashboard.cpp)
target_link_libraries(ResearchDashboardTest PRIVATE OrderMatcher gtest_main)
gtest_discover_tests(ResearchDashboardTest
    DISCOVERY_TIMEOUT 60
    XML_OUTPUT_DIR ${CMAKE_BINARY_DIR}/test-results
    PROPERTIES LABELS "project\;quant\;dashboard")

# Signal-driven paper trading loop (header-only PaperTrader)
add_executable(PaperTraderTest TestPaperTrader.cpp)
target_link_libraries(PaperTraderTest PRIVATE OrderMatcher gtest_main)
target_include_directories(PaperTraderTest PRIVATE include)
gtest_discover_tests(PaperTraderTest
    DISCOVERY_TIMEOUT 60
    XML_OUTPUT_DIR ${CMAKE_BINARY_DIR}/test-results
    PROPERTIES LABELS "project\;quant\;paper-trading")

# MOC/LOC on-close order types
add_executable(MocLocTest TestMocLocOrders.cpp)
target_link_libraries(MocLocTest PRIVATE OrderMatcher gtest_main)
gtest_discover_tests(MocLocTest
    DISCOVERY_TIMEOUT 60
    XML_OUTPUT_DIR ${CMAKE_BINARY_DIR}/test-results
    PROPERTIES LABELS "project\;auction\;moc\;loc")

# LMM/DMM market-maker role allocation
add_executable(LmmDmmTest TestLmmDmmAllocation.cpp)
target_link_libraries(LmmDmmTest PRIVATE OrderMatcher gtest_main)
gtest_discover_tests(LmmDmmTest
    DISCOVERY_TIMEOUT 60
    XML_OUTPUT_DIR ${CMAKE_BINARY_DIR}/test-results
    PROPERTIES LABELS "project\;allocation\;dmm")

# Admin bearer token + /readyz endpoint tests
add_executable(AdminAuthTest AdminAuthTest.cpp)
target_link_libraries(AdminAuthTest PRIVATE OrderMatcher)
enable_assertions(AdminAuthTest)
add_test(NAME AdminAuthTest COMMAND AdminAuthTest)
set_tests_properties(AdminAuthTest PROPERTIES TIMEOUT 30
                     LABELS "project;ops;security")

# Lane ops: POST /promote refuses everything but a confirmed request with the
# token on a standby whose primary is gone; GET /replication and its gauges.
# What stops trading sends one alert: the rule, and the real binary with a
# journal that hits a file-size limit and a standby that has no primary.
add_executable(FailureWatchTest FailureWatchTest.cpp)
target_link_libraries(FailureWatchTest PRIVATE OrderMatcher)
enable_assertions(FailureWatchTest)
add_test(NAME FailureWatchTest COMMAND FailureWatchTest)
set_tests_properties(FailureWatchTest PROPERTIES TIMEOUT 30 LABELS "project;ops;unit")
add_test(NAME EngineFailureAlertsTest
         COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/engine_failure_alerts.py $<TARGET_FILE:OrderEngine>)
set_tests_properties(EngineFailureAlertsTest PROPERTIES TIMEOUT 300 LABELS "project;ops;integration")

# The warning before a disk fills: once per disk, again after it recovered.
add_executable(DiskWatchTest DiskWatchTest.cpp)
target_link_libraries(DiskWatchTest PRIVATE OrderMatcher)
enable_assertions(DiskWatchTest)
add_test(NAME DiskWatchTest COMMAND DiskWatchTest)
set_tests_properties(DiskWatchTest PROPERTIES TIMEOUT 30 LABELS "project;ops;unit")

add_executable(AdminControlsTest AdminControlsTest.cpp)
target_link_libraries(AdminControlsTest PRIVATE OrderMatcher)
enable_assertions(AdminControlsTest)
add_test(NAME AdminControlsTest COMMAND AdminControlsTest)
set_tests_properties(AdminControlsTest PROPERTIES TIMEOUT 60
                     LABELS "project;ops;security;risk")

add_executable(AdminPromoteTest AdminPromoteTest.cpp)
target_link_libraries(AdminPromoteTest PRIVATE OrderMatcher)
enable_assertions(AdminPromoteTest)
add_test(NAME AdminPromoteTest COMMAND AdminPromoteTest)
set_tests_properties(AdminPromoteTest PROPERTIES TIMEOUT 60
                     LABELS "project;ops;security")

# RateLimiter live reconfiguration test
add_executable(RateLimiterReconfigureTest RateLimiterReconfigureTest.cpp)
target_link_libraries(RateLimiterReconfigureTest PRIVATE OrderMatcher)
enable_assertions(RateLimiterReconfigureTest)
add_test(NAME RateLimiterReconfigureTest COMMAND RateLimiterReconfigureTest)
set_tests_properties(RateLimiterReconfigureTest PROPERTIES TIMEOUT 15
                     LABELS "project;ops;rate-limit")

# One volatility check for every continuous print: fresh orders, replaces,
# elected and latched stops; the reference comes from a print (MR-1, MR-2, FORMAL-1).
# A price level's displayed totals are maintained, not recomputed by a walk,
# and every published L2 level equals a recomputation (PERF-1).
add_executable(LevelTotalsTest LevelTotalsTest.cpp)
target_link_libraries(LevelTotalsTest PRIVATE OrderMatcher gtest_main)
enable_assertions(LevelTotalsTest)
gtest_discover_tests(LevelTotalsTest
    NO_PRETTY_VALUES
    DISCOVERY_TIMEOUT 60
    XML_OUTPUT_DIR ${CMAKE_BINARY_DIR}/test-results
    PROPERTIES LABELS "project")

add_executable(PrintBandTest PrintBandTest.cpp)
target_link_libraries(PrintBandTest PRIVATE OrderMatcher gtest_main)
enable_assertions(PrintBandTest)
gtest_discover_tests(PrintBandTest
    NO_PRETTY_VALUES
    DISCOVERY_TIMEOUT 60
    XML_OUTPUT_DIR ${CMAKE_BINARY_DIR}/test-results
    PROPERTIES LABELS "project\;auction")

# A resting order's minQty (Rule 9.5), DecreaseAndCancel's report to the
# resting owner and CancelBoth in continuous matching (MR-5, MR-7).
add_executable(RestingOrderRulesTest RestingOrderRulesTest.cpp)
target_link_libraries(RestingOrderRulesTest PRIVATE OrderMatcher gtest_main)
enable_assertions(RestingOrderRulesTest)
gtest_discover_tests(RestingOrderRulesTest
    NO_PRETTY_VALUES
    DISCOVERY_TIMEOUT 60
    XML_OUTPUT_DIR ${CMAKE_BINARY_DIR}/test-results
    PROPERTIES LABELS "project\;unit")
# MIDS-3, MIDS-7: order ids are scoped by participant at the gateway, and an
# out-of-range participant id (the kill-all sentinel among them) is refused.
add_executable(GatewayParticipantIsolationTest GatewayParticipantIsolationTest.cpp)
target_link_libraries(GatewayParticipantIsolationTest PRIVATE OrderMatcher)
enable_assertions(GatewayParticipantIsolationTest)
add_test(NAME GatewayParticipantIsolationTest COMMAND GatewayParticipantIsolationTest)
set_tests_properties(GatewayParticipantIsolationTest PROPERTIES TIMEOUT 60 LABELS "project;security;integration")

# N6 / DA-3, DA-4: fills, engine cancels and post-ack rejects reach the owning
# sessions, only once durable, without a slow reader stalling matching; the
# market-data feed is held to the same rule.
add_executable(GatewayExecutionReportTest GatewayExecutionReportTest.cpp)
target_link_libraries(GatewayExecutionReportTest PRIVATE OrderMatcher)
enable_assertions(GatewayExecutionReportTest)
add_test(NAME GatewayExecutionReportTest COMMAND GatewayExecutionReportTest)
set_tests_properties(GatewayExecutionReportTest PROPERTIES TIMEOUT 120 LABELS "project;integration;recovery")

# Lane pipeline: the order port answers every other session while one
# request waits at its step end or the report store's sync is held.
add_executable(GatewayPipelineTest GatewayPipelineTest.cpp)
target_link_libraries(GatewayPipelineTest PRIVATE OrderMatcher)
enable_assertions(GatewayPipelineTest)
add_test(NAME GatewayPipelineTest COMMAND GatewayPipelineTest)
set_tests_properties(GatewayPipelineTest PROPERTIES TIMEOUT 120 LABELS "project;integration;recovery")

# Lane dropcopy: a participant that reconnects, restarts or was reaped for not
# reading resumes its report stream and gets what it missed, once, in order; a
# drop copy hears the participants it covers and sends no order.
add_executable(GatewayReportReplayTest GatewayReportReplayTest.cpp)
target_link_libraries(GatewayReportReplayTest PRIVATE OrderMatcher)
enable_assertions(GatewayReportReplayTest)
add_test(NAME GatewayReportReplayTest COMMAND GatewayReportReplayTest)
set_tests_properties(GatewayReportReplayTest PROPERTIES TIMEOUT 180 LABELS "project;integration;recovery")

# Lane reports: every event and every numbered report is a function of the
# journal: a replay with events on tells what the live engine told.
add_executable(ReportDeterminismTest ReportDeterminismTest.cpp)
target_link_libraries(ReportDeterminismTest PRIVATE OrderMatcher)
enable_assertions(ReportDeterminismTest)
add_test(NAME ReportDeterminismTest COMMAND ReportDeterminismTest)
set_tests_properties(ReportDeterminismTest PROPERTIES TIMEOUT 300 LABELS "project;integration;recovery")

# Lane reports: a report a crash kept from the store is made again, once, with
# its number (a venue killed with its store sync held; the store cut anywhere).
add_executable(ReportRegenerationTest ReportRegenerationTest.cpp)
target_link_libraries(ReportRegenerationTest PRIVATE OrderMatcher)
enable_assertions(ReportRegenerationTest)
add_test(NAME ReportRegenerationTest COMMAND ReportRegenerationTest)
set_tests_properties(ReportRegenerationTest PROPERTIES TIMEOUT 300 LABELS "project;integration;recovery")

# The heartbeat frame: a quiet session stays, an unauthenticated one does not.
add_executable(GatewayHeartbeatTest GatewayHeartbeatTest.cpp)
target_link_libraries(GatewayHeartbeatTest PRIVATE OrderMatcher)
enable_assertions(GatewayHeartbeatTest)
add_test(NAME GatewayHeartbeatTest COMMAND GatewayHeartbeatTest)
set_tests_properties(GatewayHeartbeatTest PROPERTIES TIMEOUT 180 LABELS "project;integration")

# The gateway's per-order fill state ends with the order, and only then.
add_executable(GatewayOrderLegsTest GatewayOrderLegsTest.cpp)
target_link_libraries(GatewayOrderLegsTest PRIVATE OrderMatcher)
enable_assertions(GatewayOrderLegsTest)
add_test(NAME GatewayOrderLegsTest COMMAND GatewayOrderLegsTest)
set_tests_properties(GatewayOrderLegsTest PROPERTIES TIMEOUT 120 LABELS "project;integration;recovery")

# The report store's file: numbering across reopen, torn tail cut, damage refused.
add_executable(ReportStoreTest ReportStoreTest.cpp)
target_link_libraries(ReportStoreTest PRIVATE OrderMatcher)
enable_assertions(ReportStoreTest)
add_test(NAME ReportStoreTest COMMAND ReportStoreTest)
set_tests_properties(ReportStoreTest PROPERTIES TIMEOUT 60 LABELS "project;recovery")

# Market-data round: a feed behind the gateway's durable report path hears
# trading-state changes, and events the report queue drops are repaired by a
# snapshot delivered in order, built only at a durable step end.
add_executable(GatewayFeedResyncTest GatewayFeedResyncTest.cpp)
target_link_libraries(GatewayFeedResyncTest PRIVATE OrderMatcher)
enable_assertions(GatewayFeedResyncTest)
add_test(NAME GatewayFeedResyncTest COMMAND GatewayFeedResyncTest)
set_tests_properties(GatewayFeedResyncTest PROPERTIES TIMEOUT 120 LABELS "project;integration;recovery")

# The uncross keeps arrival order among parked orders, resolves only self-crossing
# pairs that can meet at the clearing price, and a halted close cancels
# on-close and parked orders (MIDS-4, MIDS-5).
add_executable(AuctionUncrossRulesTest AuctionUncrossRulesTest.cpp)
target_link_libraries(AuctionUncrossRulesTest PRIVATE OrderMatcher gtest_main)
enable_assertions(AuctionUncrossRulesTest)
gtest_discover_tests(AuctionUncrossRulesTest
    NO_PRETTY_VALUES
    DISCOVERY_TIMEOUT 60
    XML_OUTPUT_DIR ${CMAKE_BINARY_DIR}/test-results
    PROPERTIES LABELS "project\;unit")

# The uncross against an independent reference written from Rules 4.4, 7.2 and
# 7.3: price, volume, per-order fills and the STP set on random books.
add_executable(UncrossOracleTest UncrossOracleTest.cpp)
target_link_libraries(UncrossOracleTest PRIVATE OrderMatcher gtest_main)
enable_assertions(UncrossOracleTest)
gtest_discover_tests(UncrossOracleTest
    NO_PRETTY_VALUES
    DISCOVERY_TIMEOUT 60
    XML_OUTPUT_DIR ${CMAKE_BINARY_DIR}/test-results
    PROPERTIES LABELS "project\;unit")

# An OCO link names one live order on one symbol; the sibling cancel releases
# its reserved position (MIDS-2, MIDS-9).
add_executable(OcoScopeTest OcoScopeTest.cpp)
target_link_libraries(OcoScopeTest PRIVATE OrderMatcher gtest_main)
enable_assertions(OcoScopeTest)
gtest_discover_tests(OcoScopeTest
    NO_PRETTY_VALUES
    DISCOVERY_TIMEOUT 60
    XML_OUTPUT_DIR ${CMAKE_BINARY_DIR}/test-results
    PROPERTIES LABELS "project\;unit")

# Pro-rata allocates over the whole level and elected stops match pro-rata (MR-4).
add_executable(ProRataLevelTest ProRataLevelTest.cpp)
target_link_libraries(ProRataLevelTest PRIVATE OrderMatcher gtest_main)
enable_assertions(ProRataLevelTest)
gtest_discover_tests(ProRataLevelTest
    NO_PRETTY_VALUES
    DISCOVERY_TIMEOUT 60
    XML_OUTPUT_DIR ${CMAKE_BINARY_DIR}/test-results
    PROPERTIES LABELS "project\;unit")

# Admission: an order past its expiry is refused; IOC/FOK with DAY need no
# session end (MR-6, MR-8).
add_executable(AdmissionTifTest AdmissionTifTest.cpp)
target_link_libraries(AdmissionTifTest PRIVATE OrderMatcher gtest_main)
enable_assertions(AdmissionTifTest)
gtest_discover_tests(AdmissionTifTest
    NO_PRETTY_VALUES
    DISCOVERY_TIMEOUT 60
    XML_OUTPUT_DIR ${CMAKE_BINARY_DIR}/test-results
    PROPERTIES LABELS "project\;unit")

# The C++ book's Limit/Cancel/Modify/Replace traces checked by TLC to be
# behaviours of spec/MatchingEngine.tla (spec/TraceMatchingEngine.tla). SKIPs
# without java and spec/tla2tools.jar; the TLA+ workflow runs it with both.
add_executable(TraceValidationTest TraceValidationTest.cpp)
target_link_libraries(TraceValidationTest PRIVATE OrderMatcher gtest_main)
target_compile_definitions(TraceValidationTest PRIVATE SPEC_DIR="${CMAKE_SOURCE_DIR}/spec")
enable_assertions(TraceValidationTest)
gtest_discover_tests(TraceValidationTest
    NO_PRETTY_VALUES
    DISCOVERY_TIMEOUT 60
    XML_OUTPUT_DIR ${CMAKE_BINARY_DIR}/test-results
    PROPERTIES TIMEOUT 300 LABELS "project\;unit")

# The test-side ITCH subscriber (ItchFeedClient.h) against the library feed and
# hand-built frames: rebuilds books, recovers dropped datagrams over SoupBinTCP,
# applies the resync and start-of-messages rules, tracks 'H'. Port 0 only.
add_executable(ItchFeedClientTest ItchFeedClientTest.cpp)
target_link_libraries(ItchFeedClientTest PRIVATE OrderMatcher gtest_main)
enable_assertions(ItchFeedClientTest)
gtest_discover_tests(ItchFeedClientTest
    DISCOVERY_TIMEOUT 60
    XML_OUTPUT_DIR ${CMAKE_BINARY_DIR}/test-results
    PROPERTIES TIMEOUT 30 LABELS "project\;protocol\;recovery")

# A late joiner can get the book: the feed-side mirror built from the feed's
# own messages, the SoupBinTCP snapshot service, and both through ItchVenueFeed.
# Port 0, or 32600-32699 for a destination nobody binds.
add_executable(ItchSnapshotTest ItchSnapshotTest.cpp)
target_link_libraries(ItchSnapshotTest PRIVATE OrderMatcher gtest_main)
enable_assertions(ItchSnapshotTest)
gtest_discover_tests(ItchSnapshotTest
    DISCOVERY_TIMEOUT 60
    XML_OUTPUT_DIR ${CMAKE_BINARY_DIR}/test-results
    PROPERTIES TIMEOUT 60 LABELS "project\;protocol\;recovery")

# OrderEngine's --itch-* flags fail closed: validateItchFeed rule by rule, then
# the binary refusing bad values from flags and the environment, naming the flag.
add_executable(OrderEngineItchFlagsTest OrderEngineItchFlagsTest.cpp)
target_link_libraries(OrderEngineItchFlagsTest PRIVATE OrderMatcher gtest_main)
target_compile_definitions(OrderEngineItchFlagsTest PRIVATE
    ORDER_ENGINE_BIN="$<TARGET_FILE:OrderEngine>")
add_dependencies(OrderEngineItchFlagsTest OrderEngine)
enable_assertions(OrderEngineItchFlagsTest)
gtest_discover_tests(OrderEngineItchFlagsTest
    DISCOVERY_TIMEOUT 60
    XML_OUTPUT_DIR ${CMAKE_BINARY_DIR}/test-results
    PROPERTIES TIMEOUT 60 LABELS "project\;security")

# What clients and subscribers go through when the primary is replaced: two
# engines and a witness, real processes (docs/HighAvailability.md 11, phase 3).
# Fixed ports 30480-30499, so one case at a time.
add_executable(FailoverClientsTest FailoverClientsTest.cpp)
target_link_libraries(FailoverClientsTest PRIVATE OrderMatcher gtest_main)
target_include_directories(FailoverClientsTest PRIVATE ${CMAKE_SOURCE_DIR}/tools ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(FailoverClientsTest PRIVATE
    ORDER_ENGINE_BIN="$<TARGET_FILE:OrderEngine>")
add_dependencies(FailoverClientsTest OrderEngine)
enable_assertions(FailoverClientsTest)
gtest_discover_tests(FailoverClientsTest
    DISCOVERY_TIMEOUT 60
    XML_OUTPUT_DIR ${CMAKE_BINARY_DIR}/test-results
    PROPERTIES TIMEOUT 180 RESOURCE_LOCK failover_client_ports LABELS "project\;recovery")

# The ITCH feed of the shipped binary, end to end (OrderEngineItchFeedTest.cpp):
# the client's rebuilt book equals /book, a restart continues the sequence and
# rebuilds the book from the start-of-day snapshot, lost datagrams are recovered
# over SoupBinTCP, scheduled transitions arrive as 'H', /metrics carries the
# feed's counters. Ports 32300-32399.
# OrderEngineFixedClock is OrderEngine with its session clock fixed on a weekday,
# for the scheduled transitions. A test executable: never installed or shipped.
add_executable(OrderEngineFixedClock ${CMAKE_SOURCE_DIR}/src/main.cpp)
target_link_libraries(OrderEngineFixedClock PRIVATE OrderMatcher)
target_compile_definitions(OrderEngineFixedClock PRIVATE OB_TEST_FIXED_SESSION_CLOCK)
add_executable(OrderEngineItchFeedTest OrderEngineItchFeedTest.cpp)
target_link_libraries(OrderEngineItchFeedTest PRIVATE OrderMatcher gtest_main)
target_compile_definitions(OrderEngineItchFeedTest PRIVATE
    ORDER_ENGINE_BIN="$<TARGET_FILE:OrderEngine>"
    ORDER_ENGINE_FIXED_CLOCK_BIN="$<TARGET_FILE:OrderEngineFixedClock>")
add_dependencies(OrderEngineItchFeedTest OrderEngine OrderEngineFixedClock)
enable_assertions(OrderEngineItchFeedTest)
gtest_discover_tests(OrderEngineItchFeedTest
    DISCOVERY_TIMEOUT 60
    XML_OUTPUT_DIR ${CMAKE_BINARY_DIR}/test-results
    PROPERTIES TIMEOUT 120 LABELS "project\;integration\;protocol\;recovery")

# Tier 2 of the binary's ITCH feed, end to end (OrderEngineItchTier2Test.cpp):
# a late joiner from --itch-snapshot-port equals /book, --itch-store serves the
# same bytes across a restart, dropped datagrams come back over
# --itch-request-port alone, a burst shares datagrams, an idle feed heartbeats
# and a stop sends 'C' then End of Session. Ports 32700-32759.
add_executable(OrderEngineItchTier2Test OrderEngineItchTier2Test.cpp)
target_link_libraries(OrderEngineItchTier2Test PRIVATE OrderMatcher gtest_main)
target_compile_definitions(OrderEngineItchTier2Test PRIVATE
    ORDER_ENGINE_BIN="$<TARGET_FILE:OrderEngine>")
add_dependencies(OrderEngineItchTier2Test OrderEngine)
enable_assertions(OrderEngineItchTier2Test)
gtest_discover_tests(OrderEngineItchTier2Test
    DISCOVERY_TIMEOUT 60
    XML_OUTPUT_DIR ${CMAKE_BINARY_DIR}/test-results
    PROPERTIES TIMEOUT 120 LABELS "project\;integration\;protocol\;recovery")

# Lane standby: a standby holds what a primary cut at the same record holds:
# books, positions, kill switches and report streams; and stops when it cannot.
add_executable(StandbyBookEqualsPrimaryTest StandbyBookEqualsPrimaryTest.cpp)
target_link_libraries(StandbyBookEqualsPrimaryTest PRIVATE OrderMatcher)
enable_assertions(StandbyBookEqualsPrimaryTest)
add_test(NAME StandbyBookEqualsPrimaryTest COMMAND StandbyBookEqualsPrimaryTest)
set_tests_properties(StandbyBookEqualsPrimaryTest PROPERTIES TIMEOUT 300 LABELS "project;integration;recovery")

# Lane standby: a promotion is durable step by step: a crash or a failure at any
# of them leaves a standby or a primary of the new term.
add_executable(StandbyPromoteTest StandbyPromoteTest.cpp)
target_link_libraries(StandbyPromoteTest PRIVATE OrderMatcher)
enable_assertions(StandbyPromoteTest)
add_test(NAME StandbyPromoteTest COMMAND StandbyPromoteTest)
set_tests_properties(StandbyPromoteTest PROPERTIES TIMEOUT 300 LABELS "project;integration;recovery")

# The same on the real binary: what main.cpp opens at a promotion and not before.
add_test(NAME EngineStandbyTest
         COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/engine_standby.py $<TARGET_FILE:OrderEngine>)
set_tests_properties(EngineStandbyTest PROPERTIES TIMEOUT 900 LABELS "project;integration;recovery")

# The shipped binary's own session clock, through the real time (the ITCH test
# above it has a test-only build whose clock stands still). On a weekend it
# checks that nothing fires. Nearly all of its minute and a half is sleep.
add_test(NAME EngineSessionClockTest
         COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/engine_session_clock.py $<TARGET_FILE:OrderEngine>)
set_tests_properties(EngineSessionClockTest PROPERTIES TIMEOUT 300 LABELS "project;integration"
                     SKIP_RETURN_CODE 77)  # skip-ok: exits 77 only within minutes of midnight UTC

# Lane gate (phase 2): nothing leaves for a record no quorum has, a deposed
# primary tells nobody anything, and a replica applies committed records only.
add_executable(QuorumAckTest QuorumAckTest.cpp)
target_link_libraries(QuorumAckTest PRIVATE OrderMatcher)
enable_assertions(QuorumAckTest)
add_test(NAME QuorumAckTest COMMAND QuorumAckTest)
set_tests_properties(QuorumAckTest PROPERTIES TIMEOUT 300 LABELS "project;integration;recovery")

add_executable(DeposedPrimaryCannotAckTest DeposedPrimaryCannotAckTest.cpp)
target_link_libraries(DeposedPrimaryCannotAckTest PRIVATE OrderMatcher)
enable_assertions(DeposedPrimaryCannotAckTest)
add_test(NAME DeposedPrimaryCannotAckTest COMMAND DeposedPrimaryCannotAckTest)
set_tests_properties(DeposedPrimaryCannotAckTest PROPERTIES TIMEOUT 300 LABELS "project;integration;recovery")

add_executable(UncommittedNeverLeavesTest UncommittedNeverLeavesTest.cpp)
target_link_libraries(UncommittedNeverLeavesTest PRIVATE OrderMatcher)
enable_assertions(UncommittedNeverLeavesTest)
add_test(NAME UncommittedNeverLeavesTest COMMAND UncommittedNeverLeavesTest)
set_tests_properties(UncommittedNeverLeavesTest PROPERTIES TIMEOUT 300 LABELS "project;integration;recovery")

add_executable(ReplicaAppliesCommittedOnlyTest ReplicaAppliesCommittedOnlyTest.cpp)
target_link_libraries(ReplicaAppliesCommittedOnlyTest PRIVATE OrderMatcher)
enable_assertions(ReplicaAppliesCommittedOnlyTest)
add_test(NAME ReplicaAppliesCommittedOnlyTest COMMAND ReplicaAppliesCommittedOnlyTest)
set_tests_properties(ReplicaAppliesCommittedOnlyTest PROPERTIES TIMEOUT 300 LABELS "project;integration;recovery")
