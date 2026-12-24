# Replay CLI (Phase 3, Week 9)
add_executable(JournalReplayCLI JournalReplayCLI.cpp)
target_link_libraries(JournalReplayCLI PRIVATE OrderMatcher)
if(BUILD_TESTS)
    # The tools an operator reads a journal with show every order in it.
    add_test(NAME JournalReplayCLITest
             COMMAND sh ${CMAKE_SOURCE_DIR}/tests/journal_replay_cli.sh
                     $<TARGET_FILE:OrderEngine> $<TARGET_FILE:JournalReplayCLI>
                     $<TARGET_FILE:TimeMachine>)
    set_tests_properties(JournalReplayCLITest PROPERTIES TIMEOUT 180 LABELS "project;recovery")
endif()

# Mutation Fuzzer (Phase 3, Week 11)
add_executable(JournalMutationFuzzer JournalMutationFuzzer.cpp)
target_link_libraries(JournalMutationFuzzer PRIVATE OrderMatcher)

# Time Machine — regulatory audit / postmortem replay tool
add_executable(TimeMachine time_machine.cpp)
target_link_libraries(TimeMachine PRIVATE OrderMatcher)
set_target_properties(TimeMachine PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

# NASDAQ TotalView-ITCH 5.0 replay + book-reconstruction validator.
# With a file argument it replays a real ftp.nasdaqtrader.com sample; with no
# arguments it runs a self-contained SYNTHETIC self-test (registered below as a
# ctest) that exercises the replay+compare path end-to-end. Real-data
# validation still requires feeding a decompressed .NASDAQ_ITCH50 sample.
add_executable(NasdaqItchReplay NasdaqItchReplay.cpp)
target_link_libraries(NasdaqItchReplay PRIVATE OrderMatcher)
set_target_properties(NasdaqItchReplay PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
if(BUILD_TESTS)
    add_test(NAME NasdaqItchReplaySynthetic COMMAND NasdaqItchReplay)
    set_tests_properties(NasdaqItchReplaySynthetic PROPERTIES TIMEOUT 60
                         LABELS "project;tools;replay")
endif()

# Soak harness (docs/Runbook.md §12): runs the OrderEngine binary as deployed,
# drives it over the order port, kill -9s and restarts it, and judges the run.
# Reuses the order-port framing of tests/GatewayStreamClient.h.
add_executable(SoakHarness SoakHarness.cpp)
target_include_directories(SoakHarness PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/tests)
target_link_libraries(SoakHarness PRIVATE OrderMatcher)
# A primary killed under the soak's flow and its standby promoted
# (scripts/standby_failover.sh, docs/Runbook.md §10).
add_executable(FailoverHarness FailoverHarness.cpp)
target_include_directories(FailoverHarness PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/tests)
target_link_libraries(FailoverHarness PRIVATE OrderMatcher)
# Three nodes in a quorum under faults (scripts/chaos_ha.sh, docs/Runbook.md §10).
# SlowDisk is loaded into the engines it runs, never linked into one.
add_library(SlowDisk SHARED chaos/SlowDisk.cpp)
target_link_libraries(SlowDisk PRIVATE ${CMAKE_DL_LIBS})
add_executable(ChaosHarness ChaosHarness.cpp)
target_include_directories(ChaosHarness PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/tests)
target_link_libraries(ChaosHarness PRIVATE OrderMatcher)
add_dependencies(ChaosHarness SlowDisk)
if(BUILD_TESTS)
    # The checker's rules on histories with one thing wrong in each, and the
    # fault proxy on real sockets: seconds, so every lane runs it. Ports 30460-30461.
    add_test(NAME ChaosHarnessSelfTest COMMAND ChaosHarness --self-test)
    set_tests_properties(ChaosHarnessSelfTest PROPERTIES TIMEOUT 120 LABELS "project;tools")
    # The short soak (scripts/soak_test.sh short): six minutes, two kill -9
    # restarts, through a session's close. Label `soak` only, so `-L project`
    # (CI and the default suite) never runs it: `ctest -L soak`. Ports 30220-30223.
    set(SOAK_SHORT_OUT ${CMAKE_BINARY_DIR}/soak-short)
    add_test(NAME SoakShort
             COMMAND sh -c "rm -rf '${SOAK_SHORT_OUT}' && exec '$<TARGET_FILE:SoakHarness>' --engine '$<TARGET_FILE:OrderEngine>' --out '${SOAK_SHORT_OUT}' --minutes 6 --interval 10 --warmup-min 1 --restart-every-min 2 --port-base 30220")
    set_tests_properties(SoakShort PROPERTIES TIMEOUT 1200 LABELS "soak")
    # The harness's judging rules on series with a known answer (a leak, a
    # drift, a gap): seconds, so every lane runs it.
    add_test(NAME SoakHarnessSelfTest COMMAND SoakHarness --self-test)
    set_tests_properties(SoakHarnessSelfTest PROPERTIES TIMEOUT 60 LABELS "project;tools")
endif()
