# Fuzzing harnesses for the bytes other processes send: a client's on the order
# port, a peer's on the replication port (fuzz_replication_frames, the same two
# ways).
#
# Per harness, two targets are defined:
#   fuzz_gateway_engine_replay  Always built (Clang/GCC). Standalone driver that
#                               runs the harness against files passed on the
#                               command line. Use this on toolchains without
#                               libFuzzer.
#   fuzz_gateway_engine         Built only if the compiler supports
#                               -fsanitize=fuzzer (mainline Clang). Real
#                               coverage-guided fuzzer.

# ---- libFuzzer binary (optional) ------------------------------------------

set(_FUZZER_FLAG "-fsanitize=fuzzer,address,undefined")
# Probe with an entry point. check_cxx_compiler_flag links its own int main(),
# which clashes with libFuzzer's: GNU ld refuses the two mains, so on Linux the
# probe failed with a working libFuzzer and no libFuzzer target ever built
# there (macOS ld64 let it through).
include(CheckCXXSourceCompiles)
set(CMAKE_REQUIRED_FLAGS "${_FUZZER_FLAG}")
check_cxx_source_compiles("
#include <cstddef>
#include <cstdint>
extern \"C\" int LLVMFuzzerTestOneInput(const uint8_t*, size_t) { return 0; }
" HAVE_LIBFUZZER)
unset(CMAKE_REQUIRED_FLAGS)

if(HAVE_LIBFUZZER)
    message(STATUS "libFuzzer available — building the coverage-guided fuzzers")
else()
    message(STATUS "libFuzzer not available with this toolchain — only the replay binaries will be built")
endif()

# ---- Engine target: wire bytes -> TcpGateway -> submitOrder -> integrity ----
#
# fuzz_gateway_engine drives the engine itself, so it is compiled TOGETHER with
# the OrderMatcher sources under its own flags: libFuzzer only steers by
# coverage it instrumented, and the sanitizers only see code they compiled.
# -UNDEBUG keeps the engine's asserts as an oracle; UBSan halts.
get_target_property(_om_sources OrderMatcher SOURCES)
list(TRANSFORM _om_sources PREPEND "${CMAKE_SOURCE_DIR}/")

function(add_engine_fuzz_target name flags)
    add_executable(${name} ${_om_sources} ${ARGN})
    target_include_directories(${name} PRIVATE ${CMAKE_SOURCE_DIR}/include)
    target_compile_features(${name} PRIVATE cxx_std_20)
    target_compile_options(${name} PRIVATE ${flags} -fno-sanitize-recover=all
                           -fno-omit-frame-pointer -g -UNDEBUG)
    target_link_options(${name} PRIVATE ${flags})
    target_link_libraries(${name} PRIVATE Threads::Threads)
endfunction()

if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    add_engine_fuzz_target(fuzz_gateway_engine_replay "-fsanitize=address,undefined"
                           fuzz_gateway_engine.cpp standalone_main.cpp)
    add_engine_fuzz_target(fuzz_replication_frames_replay "-fsanitize=address,undefined"
                           fuzz_replication_frames.cpp standalone_main.cpp)
endif()
if(HAVE_LIBFUZZER)
    add_engine_fuzz_target(fuzz_gateway_engine "${_FUZZER_FLAG}" fuzz_gateway_engine.cpp)
    add_engine_fuzz_target(fuzz_replication_frames "${_FUZZER_FLAG}" fuzz_replication_frames.cpp)
endif()
