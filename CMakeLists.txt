cmake_minimum_required(VERSION 3.25)

if(NOT DEFINED CMAKE_TOOLCHAIN_FILE AND DEFINED ENV{VCPKG_ROOT} AND NOT "$ENV{VCPKG_ROOT}" STREQUAL "")
    set(CMAKE_TOOLCHAIN_FILE "$ENV{VCPKG_ROOT}/scripts/buildsystems/vcpkg.cmake"
        CACHE FILEPATH "vcpkg toolchain file")
endif()

project(TsumegoCoreMVP VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include(CheckCXXSourceCompiles)
set(_tsumego_saved_flags "${CMAKE_REQUIRED_FLAGS}")
if(MSVC)
    set(CMAKE_REQUIRED_FLAGS "/std:c++20 /EHsc")
else()
    set(CMAKE_REQUIRED_FLAGS "-std=c++20")
endif()
check_cxx_source_compiles("
#include <bit>
#include <concepts>
#include <coroutine>
#include <stop_token>
#include <thread>
int main() {
    std::stop_source ss;
    std::stop_token st = ss.get_token();
    std::jthread t([](std::stop_token) {});
    return (std::popcount(7u) == 3 && !st.stop_requested()) ? 0 : 1;
}
" TSUMEGO_HAS_CXX20_STOP_TOKEN_AND_JTHREAD)
set(CMAKE_REQUIRED_FLAGS "${_tsumego_saved_flags}")

if(NOT TSUMEGO_HAS_CXX20_STOP_TOKEN_AND_JTHREAD)
    message(FATAL_ERROR
        "C++20 <stop_token>, std::jthread, <coroutine>, <concepts>, and <bit> are required. "
        "Please upgrade your compiler toolchain (MSVC >= 19.34, GCC >= 12, Clang >= 15, or Homebrew LLVM/GCC on macOS).")
endif()

if((CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 12)
   OR (CMAKE_CXX_COMPILER_ID MATCHES "Clang" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 15))
    message(FATAL_ERROR "GCC >= 12 or Clang >= 15 is required.")
endif()

add_library(tsumego_compiler_options INTERFACE)
target_compile_features(tsumego_compiler_options INTERFACE cxx_std_20)
if(MSVC)
    if(MSVC_VERSION LESS 1934)
        message(FATAL_ERROR "MSVC >= 19.34 (Visual Studio 2022 v143) is required.")
    endif()
    if(DEFINED VCPKG_PLATFORM_TOOLSET AND NOT "${VCPKG_PLATFORM_TOOLSET}" STREQUAL "")
        if(VCPKG_PLATFORM_TOOLSET STREQUAL "v143" AND (MSVC_VERSION LESS 1930 OR MSVC_VERSION GREATER_EQUAL 1950))
            message(FATAL_ERROR "VCPKG_PLATFORM_TOOLSET=v143 conflicts with outer MSVC_VERSION=${MSVC_VERSION} (need v143 19.3x/19.4x compiler)")
        endif()
        if(VCPKG_PLATFORM_TOOLSET STREQUAL "v145" AND MSVC_VERSION LESS 1950)
            message(FATAL_ERROR "VCPKG_PLATFORM_TOOLSET=v145 conflicts with outer MSVC_VERSION=${MSVC_VERSION} (need v145 19.5x+ compiler)")
        endif()
    endif()
    message(STATUS "Tsumego MSVC identity: compiler=${CMAKE_CXX_COMPILER}, version=${CMAKE_CXX_COMPILER_VERSION}, MSVC_VERSION=${MSVC_VERSION}, VCPKG_PLATFORM_TOOLSET=${VCPKG_PLATFORM_TOOLSET}")
    target_compile_options(tsumego_compiler_options INTERFACE
        /utf-8
        /Zc:__cplusplus
        /permissive-
        /W4
        /WX
    )
    target_compile_definitions(tsumego_compiler_options INTERFACE
        NOMINMAX
        WIN32_LEAN_AND_MEAN
        _WIN32_WINNT=0x0A00
    )
else()
    target_compile_options(tsumego_compiler_options INTERFACE
        -Wall
        -Wextra
        -Wpedantic
        -Werror
    )
endif()

find_package(boost_asio CONFIG REQUIRED)
find_package(boost_process CONFIG REQUIRED)
find_package(simdjson CONFIG REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)
find_package(tl-expected CONFIG REQUIRED)
find_package(CLI11 CONFIG REQUIRED)
find_package(spdlog CONFIG REQUIRED)
find_package(GTest CONFIG REQUIRED)

add_library(tsumego_v1 INTERFACE)
target_include_directories(tsumego_v1 INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
)
target_include_directories(tsumego_v1 SYSTEM INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/third_party>
)
target_link_libraries(tsumego_v1 INTERFACE
    tsumego_compiler_options
    tl::expected
    Boost::asio
)

add_library(tsumego_common STATIC
    src/common/zobrist.cpp
    src/common/board_state.cpp
    src/common/board_history.cpp
    src/common/sgf_codec.cpp
)
target_include_directories(tsumego_common PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src>
)
target_link_libraries(tsumego_common PUBLIC
    tsumego_v1
)

add_library(tsumego_topology STATIC
    src/topology/topology_analyzer.cpp
    src/topology/benson.cpp
    src/topology/focus_scanner.cpp
)
target_include_directories(tsumego_topology PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src>
)
target_link_libraries(tsumego_topology PUBLIC
    tsumego_common
)

enable_testing()

add_executable(toolchain_smoke_test
    tests/toolchain_smoke_test.cpp
)
target_link_libraries(toolchain_smoke_test PRIVATE
    tsumego_v1
    Boost::process
    simdjson::simdjson
    nlohmann_json::nlohmann_json
    CLI11::CLI11
    spdlog::spdlog
    GTest::gtest_main
)

add_executable(contract_concepts_test
    tests/contract_concepts_test.cpp
    tests/domain_isolation_check.cpp
)
target_link_libraries(contract_concepts_test PRIVATE
    tsumego_v1
    GTest::gtest_main
)

add_executable(board_state_test
    tests/common/board_state_test.cpp
)
target_link_libraries(board_state_test PRIVATE
    tsumego_common
    GTest::gtest_main
)

add_executable(history_origin_test
    tests/common/history_origin_test.cpp
)
target_link_libraries(history_origin_test PRIVATE
    tsumego_common
    GTest::gtest_main
)

add_executable(sgf_codec_test
    tests/common/sgf_codec_test.cpp
)
target_link_libraries(sgf_codec_test PRIVATE
    tsumego_common
    GTest::gtest_main
)

add_executable(polarity_and_target_test
    tests/topology/polarity_and_target_test.cpp
)
target_link_libraries(polarity_and_target_test PRIVATE
    tsumego_topology
    GTest::gtest_main
)

add_executable(original_board_proof_test
    tests/topology/original_board_proof_test.cpp
)
target_link_libraries(original_board_proof_test PRIVATE
    tsumego_topology
    GTest::gtest_main
)

add_library(tsumego_framing STATIC
    src/framing/sente_dame.cpp
    src/framing/ko_threat_bank.cpp
    src/framing/tsumego_framer.cpp
    src/framing/standalone_acceptance.cpp
)
target_include_directories(tsumego_framing PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src>
)
target_link_libraries(tsumego_framing PUBLIC
    tsumego_topology
)
target_link_libraries(tsumego_framing PRIVATE
    nlohmann_json::nlohmann_json
)

add_executable(ko_threat_bank_test
    tests/framing/ko_threat_bank_test.cpp
)
target_link_libraries(ko_threat_bank_test PRIVATE
    tsumego_framing
    GTest::gtest_main
)

add_executable(tsumego_framer_test
    tests/framing/tsumego_framer_test.cpp
)
target_compile_definitions(tsumego_framer_test PRIVATE
    TSUMEGO_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
)
target_link_libraries(tsumego_framer_test PRIVATE
    tsumego_framing
    GTest::gtest_main
)

add_executable(tsumego-framing-accept
    src/framing/standalone_acceptance_main.cpp
)
target_link_libraries(tsumego-framing-accept PRIVATE
    tsumego_framing
    CLI11::CLI11
    nlohmann_json::nlohmann_json
)

add_executable(framing_standalone_acceptance_test
    tests/framing/standalone_acceptance_test.cpp
)
target_compile_definitions(framing_standalone_acceptance_test PRIVATE
    TSUMEGO_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
    TSUMEGO_FRAMING_ACCEPT_BIN="$<TARGET_FILE:tsumego-framing-accept>"
)
target_link_libraries(framing_standalone_acceptance_test PRIVATE
    Boost::process
    tsumego_framing
    nlohmann_json::nlohmann_json
    GTest::gtest_main
)
add_dependencies(framing_standalone_acceptance_test tsumego-framing-accept)

add_library(tsumego_solver STATIC
    src/solver/budget_tracker.cpp
    src/solver/probe_orchestrator.cpp
    src/solver/subtree_verifier.cpp
    src/solver/seki_checker.cpp
    src/solver/status_classifier.cpp
    src/solver/ranker.cpp
    src/solver/tree_distiller.cpp
    src/solver/katago_framed_solver.cpp
)
target_include_directories(tsumego_solver PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src>
)
target_link_libraries(tsumego_solver PUBLIC
    tsumego_framing
)
target_link_libraries(tsumego_solver PRIVATE
    nlohmann_json::nlohmann_json
)

add_executable(budget_tracker_test
    tests/solver/budget_tracker_test.cpp
)
target_link_libraries(budget_tracker_test PRIVATE
    tsumego_solver
    GTest::gtest_main
)

add_executable(probe_gate_test
    tests/solver/probe_gate_test.cpp
)
target_link_libraries(probe_gate_test PRIVATE
    tsumego_solver
    GTest::gtest_main
)

add_executable(subtree_and_shortcircuit_test
    tests/solver/subtree_and_shortcircuit_test.cpp
)
target_link_libraries(subtree_and_shortcircuit_test PRIVATE
    tsumego_solver
    GTest::gtest_main
)

add_executable(seki_and_matrix_test
    tests/solver/seki_and_matrix_test.cpp
)
target_link_libraries(seki_and_matrix_test PRIVATE
    tsumego_solver
    GTest::gtest_main
)

add_executable(ranker_s1_s9_test
    tests/solver/ranker_s1_s9_test.cpp
)
target_link_libraries(ranker_s1_s9_test PRIVATE
    tsumego_solver
    nlohmann_json::nlohmann_json
    GTest::gtest_main
)

add_executable(progress_sink_test
    tests/solver/progress_sink_test.cpp
)
target_link_libraries(progress_sink_test PRIVATE
    tsumego_solver
    nlohmann_json::nlohmann_json
    GTest::gtest_main
)

include(GoogleTest)
gtest_discover_tests(toolchain_smoke_test PROPERTIES TIMEOUT 600)
gtest_discover_tests(contract_concepts_test PROPERTIES TIMEOUT 600)
gtest_discover_tests(board_state_test PROPERTIES TIMEOUT 600)
gtest_discover_tests(history_origin_test PROPERTIES TIMEOUT 600)
gtest_discover_tests(sgf_codec_test PROPERTIES TIMEOUT 600)
gtest_discover_tests(polarity_and_target_test PROPERTIES TIMEOUT 600)
gtest_discover_tests(original_board_proof_test PROPERTIES TIMEOUT 600)
gtest_discover_tests(ko_threat_bank_test PROPERTIES TIMEOUT 600)
gtest_discover_tests(tsumego_framer_test PROPERTIES TIMEOUT 600)
gtest_discover_tests(framing_standalone_acceptance_test PROPERTIES TIMEOUT 600)
gtest_discover_tests(budget_tracker_test PROPERTIES TIMEOUT 600)
gtest_discover_tests(probe_gate_test PROPERTIES TIMEOUT 600)
gtest_discover_tests(subtree_and_shortcircuit_test PROPERTIES TIMEOUT 600)
gtest_discover_tests(seki_and_matrix_test PROPERTIES TIMEOUT 600)
gtest_discover_tests(ranker_s1_s9_test PROPERTIES TIMEOUT 600)
gtest_discover_tests(progress_sink_test PROPERTIES TIMEOUT 600)

# T3.1: engine manifest loader, the independent C++ re-verification of bench/manifests/engine_manifest.<os>.json
add_library(tsumego_engine_manifest STATIC
    src/engine/canonical_json.cpp
    src/engine/manifest_loader.cpp
)
target_include_directories(tsumego_engine_manifest PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src>
)
target_link_libraries(tsumego_engine_manifest PUBLIC
    tsumego_v1
    nlohmann_json::nlohmann_json
)

add_executable(manifest_loader_test
    tests/engine/manifest_loader_test.cpp
)
target_compile_definitions(manifest_loader_test PRIVATE
    TSUMEGO_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
)
target_link_libraries(manifest_loader_test PRIVATE
    tsumego_engine_manifest
    GTest::gtest_main
)
gtest_discover_tests(manifest_loader_test PROPERTIES TIMEOUT 600)

# T3.2: KataGo v1.18.2 protocol codec (request serialization, simdjson response parsing, defender view)
add_library(tsumego_engine_protocol STATIC
    src/engine/protocol_codec.cpp
)
target_include_directories(tsumego_engine_protocol PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src>
)
target_link_libraries(tsumego_engine_protocol PUBLIC
    tsumego_v1
    nlohmann_json::nlohmann_json
    simdjson::simdjson
)
if(MSVC)
    # simdjson turns on its own iteration checks in debug builds; they leave an unreachable return in
    # array::begin / object::begin that /W4 reports even though the header is external.
    target_compile_options(tsumego_engine_protocol PRIVATE /wd4702)
endif()

add_executable(protocol_codec_test
    tests/engine/protocol_codec_test.cpp
)
target_link_libraries(protocol_codec_test PRIVATE
    tsumego_engine_protocol
    GTest::gtest_main
)
gtest_discover_tests(protocol_codec_test PROPERTIES TIMEOUT 600)

# T3.3: KataGo daemon-pool client over Boost.Process v2 + Asio, with the Windows Job Object guard
add_library(tsumego_engine_client STATIC
    src/engine/katago_client.cpp
    src/engine/win_job_guard.cpp
)
target_include_directories(tsumego_engine_client PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src>
)
target_link_libraries(tsumego_engine_client PUBLIC
    tsumego_engine_manifest
    tsumego_engine_protocol
    Boost::asio
    Boost::process
)
if(NOT WIN32)
    # Boost.Process's launcher tells the launching io_context about the fork, and the forked child answers
    # that by locking a mutex that belongs to the whole process (asio's signal state). A fork taken while
    # another thread holds that mutex leaves the child waiting before exec and its parent waiting for the
    # exec. An engine child only execs and needs no fork notice, so the notice is off. PUBLIC on purpose: the
    # switch changes a header-only template, so every translation unit of a program that links this library
    # has to agree on it (boostorg/process#430).
    target_compile_definitions(tsumego_engine_client PUBLIC BOOST_PROCESS_V2_DISABLE_NOTIFY_FORK)
endif()

add_executable(katago_client_mock_test
    tests/engine/katago_client_mock_test.cpp
)
target_compile_definitions(katago_client_mock_test PRIVATE
    TSUMEGO_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
)
# The test has its own main: the executable doubles as the mock engine and as the host of the kill test.
target_link_libraries(katago_client_mock_test PRIVATE
    tsumego_engine_client
    GTest::gtest
)
# Each case in a process of its own, with a limit: an engine launch that hangs cannot be ended from inside
# the case (the suite ends its own process after 300 s; CTest ends it here at the latest).
gtest_discover_tests(katago_client_mock_test PROPERTIES TIMEOUT 600)

# T3.4: the smoke test against the real engine. One CTest entry, not one per case: a single run verifies the
# manifest and starts the engines once, and every case shares them. It is skipped (exit 0, "SKIPPED" in the
# output) unless TSUMEGO_LIVE_MANIFEST names a platform manifest.
add_executable(katago_live_smoke_test
    tests/engine/katago_live_smoke_test.cpp
)
target_compile_definitions(katago_live_smoke_test PRIVATE
    TSUMEGO_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
)
# The test has its own main: it reports what it measured after the cases.
target_link_libraries(katago_live_smoke_test PRIVATE
    tsumego_engine_client
    GTest::gtest
)
add_test(NAME KataGoLiveSmokeTest COMMAND katago_live_smoke_test)
set_tests_properties(KataGoLiveSmokeTest PROPERTIES
    LABELS live
    SKIP_REGULAR_EXPRESSION "SKIPPED"
    TIMEOUT 1800
)

# ---- T5.1 (role B): solver service and the JSONL batch-evaluation CLI ---------------------------------------
# tsumego_service is the SDK under the CLI: a problem record read into a TsumegoProblem, the summary line
# tsumego-eval prints, and the service that runs the real solver on an engine started from a manifest.
add_library(tsumego_service STATIC
    src/service/solver_service.cpp
)
target_include_directories(tsumego_service PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src>
)
target_link_libraries(tsumego_service PUBLIC
    tsumego_solver
    tsumego_engine_client
    nlohmann_json::nlohmann_json
)

# The CLI. Its acceptance command names it at build/<preset>/src/service/tsumego-eval.
add_executable(tsumego-eval
    src/service/eval_cli_main.cpp
)
set_target_properties(tsumego-eval PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/src/service"
)
target_link_libraries(tsumego-eval PRIVATE
    tsumego_service
    CLI11::CLI11
)

# The service in process: problem records read and refused, the summary line, and the real solver on a
# scripted engine through TsumegoSolverService (a solve ended by the caller, the latencies of a cancelled
# query, the wall-clock guard, several callers at once). The test has its own main.
add_executable(solver_service_test
    tests/service/solver_service_test.cpp
)
target_link_libraries(solver_service_test PRIVATE
    tsumego_service
    nlohmann_json::nlohmann_json
    GTest::gtest
)
gtest_discover_tests(solver_service_test PROPERTIES TIMEOUT 300)

# The stand-in engine of the CLI test: it prints KataGo's banner and then does what the first line of its
# config names (end at its start, end at the first request, or read its stdin to the end). Nothing of the
# project is in it, only the C++ runtime, so it starts anywhere and its hash is quickly taken.
add_executable(tsumego-eval-stand-in
    tests/service/eval_cli_stand_in_main.cpp
)
target_link_libraries(tsumego-eval-stand-in PRIVATE
    tsumego_compiler_options
)

# The command line as a child process, over pipes: the exit codes, the bytes in and out, the traces, and
# their read-back by bench/scripts/verify_eval_output.py. An engine that dies is had from the stand-in
# behind a manifest derived from the platform's. The cases against the real engine run when the source tree
# has the platform's engine_manifest.<os>.json (or TSUMEGO_LIVE_MANIFEST names one) and the engine is
# installed where the manifest looks ($TSUMEGO_ENGINE_ROOT); otherwise they are skipped and say so.
# The read-back needs a Python interpreter: the one CMake finds, or the one TSUMEGO_PYTHON names at run time.
# The test has its own main.
find_package(Python3 COMPONENTS Interpreter QUIET)
add_executable(eval_cli_test
    tests/service/eval_cli_test.cpp
)
target_compile_definitions(eval_cli_test PRIVATE
    TSUMEGO_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
    TSUMEGO_EVAL_BIN="$<TARGET_FILE:tsumego-eval>"
    TSUMEGO_STANDIN_BIN="$<TARGET_FILE:tsumego-eval-stand-in>"
)
if(WIN32)
    set(_tsumego_platform_os windows)
elseif(APPLE)
    set(_tsumego_platform_os macos)
else()
    set(_tsumego_platform_os linux)
endif()
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/bench/manifests/engine_manifest.${_tsumego_platform_os}.json")
    target_compile_definitions(eval_cli_test PRIVATE
        TSUMEGO_PLATFORM_MANIFEST="${CMAKE_CURRENT_SOURCE_DIR}/bench/manifests/engine_manifest.${_tsumego_platform_os}.json"
    )
endif()
unset(_tsumego_platform_os)
if(Python3_FOUND)
    target_compile_definitions(eval_cli_test PRIVATE
        TSUMEGO_PYTHON="${Python3_EXECUTABLE}"
    )
endif()
target_link_libraries(eval_cli_test PRIVATE
    tsumego_service
    nlohmann_json::nlohmann_json
    Boost::process
    GTest::gtest
)
gtest_discover_tests(eval_cli_test PROPERTIES
    LABELS live
    TIMEOUT 1500
)

# T8.3: Windows Job Object and Linux parent-death process lifecycle.
if(WIN32 OR CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_executable(process_lifecycle_test
        tests/engine/process_lifecycle_test.cpp
    )
    target_link_libraries(process_lifecycle_test PRIVATE
        tsumego_engine_client
        Boost::process
        GTest::gtest
    )
    gtest_discover_tests(process_lifecycle_test PROPERTIES TIMEOUT 120)
endif()

if(WIN32)
    add_executable(stack_sampler
        scripts/stack_sampler_main.cpp
    )
    target_link_libraries(stack_sampler PRIVATE
        tsumego_compiler_options
        ntdll
    )
endif()

# T8.3 engineering install baseline (T5.5 production engine bundle / clean-machine GPU acceptance is separate).
include(GNUInstallDirs)
if(WIN32)
    install(TARGETS tsumego-eval
        RUNTIME_DEPENDENCY_SET tsumego_eval_runtime_deps
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    )
    install(RUNTIME_DEPENDENCY_SET tsumego_eval_runtime_deps
        PRE_EXCLUDE_REGEXES "api-ms-.*" "ext-ms-.*"
        POST_EXCLUDE_REGEXES ".*[Ss][Yy][Ss][Tt][Ee][Mm]32.*" ".*[Ww][Ii][Nn][Ss][Xx][Ss].*"
        DIRECTORIES "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/bin"
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    )
else()
    install(TARGETS tsumego-eval
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    )
endif()
