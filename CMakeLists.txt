# Build system for REAL. Single source of truth for compilation: warning
# policy, per-compiler/per-platform adjustments, and the sanitizer/coverage
# build variants. The root Makefile is a thin orchestrator over these targets.
#
# Consumers depend on the header-only library via the real::real target
# (add_subdirectory or FetchContent). Tests build only when REAL is the
# top-level project.
cmake_minimum_required(VERSION 3.16)

# compile_commands.json (build/) for clangd/IDE tooling and any script that wants the exact
# per-file flags CMake computed -- generated automatically, never hand-maintained.
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Single source of truth for the version: pyproject.toml (which `make release`
# bumps and setup.py reads). Deriving it here means the CMake package version can
# never drift from the Python package — the defect that had left this frozen at
# 2026.6.6 while the wheels shipped 2026.6.8.
file(READ "${CMAKE_CURRENT_LIST_DIR}/pyproject.toml" _real_pyproject)
if(NOT _real_pyproject MATCHES "[\r\n]version = \"([0-9]+\\.[0-9]+\\.[0-9]+)\"")
  message(FATAL_ERROR "REAL: could not parse the project version from pyproject.toml")
endif()
project(real VERSION "${CMAKE_MATCH_1}" LANGUAGES CXX)

# Use ccache as a compiler launcher when available (a no-op otherwise): the
# coverage / sanitizer / dual-compiler gates rebuild from scratch, so caching
# object files makes repeat runs near-instant. Override with -DUSE_CCACHE=OFF.
option(USE_CCACHE "Use ccache as the compiler launcher when found" ON)
if(USE_CCACHE)
    find_program(CCACHE_PROGRAM ccache)
    if(CCACHE_PROGRAM)
        set(CMAKE_CXX_COMPILER_LAUNCHER "${CCACHE_PROGRAM}")
    endif()
endif()

option(REAL_SANITIZE "Build the tests with AddressSanitizer + UndefinedBehaviorSanitizer" OFF)
option(REAL_COVERAGE "Build the tests with LLVM source-based coverage instrumentation" OFF)

# The header-only library itself needs nothing but a C++20 compiler. The test SUITE needs the
# SciForge harness — so tests are gated on the standard BUILD_TESTING option. Packagers
# (brew/vcpkg/apt/dnf) configure with -DBUILD_TESTING=OFF: library only, no SciForge.
option(BUILD_TESTING "Build the REAL test suite (requires the SciForge test harness)" ON)

# Header-only library: consumers link real::real to get the include path.
add_library(real INTERFACE)
add_library(real::real ALIAS real)
target_include_directories(real INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>)
target_compile_features(real INTERFACE cxx_std_20)

include(GNUInstallDirs)
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})

# The compiled library, opt-in: the engine built once into real::capi, reached through the C ABI
# (real_capi.h) or the C++ façade over it (real_compiled.hpp), so a consumer's translation units parse
# neither the engine nor its Unicode tables. Static or shared per BUILD_SHARED_LIBS. The shared
# library's SOVERSION is the header's REAL_ABI_VERSION, which moves only on an incompatible change.
option(REAL_BUILD_CAPI "Build the compiled library real::capi (C ABI + real_compiled.hpp)" OFF)
if(REAL_BUILD_CAPI)
    file(STRINGS ${CMAKE_CURRENT_SOURCE_DIR}/bindings/c/real_capi.h REAL_ABI_LINE
         REGEX "^#define REAL_ABI_VERSION [0-9]+$")
    string(REGEX REPLACE "^#define REAL_ABI_VERSION " "" REAL_ABI_VERSION "${REAL_ABI_LINE}")
    add_library(real_capi bindings/c/real_capi.cpp)
    add_library(real::capi ALIAS real_capi)
    target_link_libraries(real_capi PRIVATE real)
    target_include_directories(real_capi PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/bindings/c>
        $<INSTALL_INTERFACE:include>)
    target_compile_features(real_capi PUBLIC cxx_std_20)
    set_target_properties(real_capi PROPERTIES
        VERSION ${PROJECT_VERSION}
        SOVERSION ${REAL_ABI_VERSION}
        EXPORT_NAME capi
        WINDOWS_EXPORT_ALL_SYMBOLS ON)
    install(TARGETS real_capi EXPORT realTargets
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
    install(FILES bindings/c/real_capi.h bindings/c/real_compiled.hpp
        DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
endif()

# find_package(real CONFIG) support: export the interface target and generate a
# config package, so a downstream CMake project can consume the installed
# library idiomatically, exactly as it consumes any system library:
#   find_package(real CONFIG REQUIRED)
#   target_link_libraries(app PRIVATE real::real)
install(TARGETS real EXPORT realTargets)
install(EXPORT realTargets
    NAMESPACE real::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/real)
include(CMakePackageConfigHelpers)
configure_package_config_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/cmake/realConfig.cmake.in
    ${CMAKE_CURRENT_BINARY_DIR}/realConfig.cmake
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/real)
write_basic_package_version_file(
    ${CMAKE_CURRENT_BINARY_DIR}/realConfigVersion.cmake
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY SameMajorVersion)
install(FILES
    ${CMAKE_CURRENT_BINARY_DIR}/realConfig.cmake
    ${CMAKE_CURRENT_BINARY_DIR}/realConfigVersion.cmake
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/real)

# pkg-config support for non-CMake consumers (Make/Meson/autotools, and the system packagers —
# Homebrew/vcpkg). GNUInstallDirs-aware: a noarch packager passing -DCMAKE_INSTALL_LIBDIR=lib
# lands real.pc in lib/pkgconfig and the CMake config in lib/cmake/real, both on standard search
# paths. PROJECT_VERSION is the pyproject-derived version, so the .pc can never drift.
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/cmake/real.pc.in
               ${CMAKE_CURRENT_BINARY_DIR}/real.pc @ONLY)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/real.pc
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/pkgconfig)

# Everything above (the interface target, the install rules, the config package and pkg-config)
# is harness-free. Everything below — SciForge resolution and the test target — is built only
# when REAL is the top-level project AND tests are wanted. A packager (-DBUILD_TESTING=OFF) stops
# here: it installs the library without ever touching SciForge.
if(NOT CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR OR NOT BUILD_TESTING)
    return()
endif()

enable_testing()

# The test harness (framework.hpp) is owned by SciForge — the ecosystem's shared
# infrastructure repository — and is never carried as a local copy. Resolution
# mirrors how REAL's own consumers find REAL, two modes:
#  * Default (local development): a sibling checkout, used live. The maintainer's
#    layout uses ../sciforge; override with -DSCIFORGE_INCLUDE_DIR=/path.
#  * CI / reproducible builds: -DREAL_FETCH_SCIFORGE=ON fetches SciForge with
#    FetchContent from a configurable repository + tag. SCIFORGE_TAG is the same pin
#    as every workflow's and moves with them (sciforge tools/check-pins.sh reads it).
option(REAL_FETCH_SCIFORGE "Fetch SciForge (test harness) with FetchContent" OFF)
set(SCIFORGE_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../sciforge/include"
    CACHE PATH "Path to SciForge's include directory (maintainer's default; override for your layout)")
set(SCIFORGE_REPO "${CMAKE_CURRENT_SOURCE_DIR}/../sciforge"
    CACHE STRING "SciForge git repository (path or URL) when fetching")
set(SCIFORGE_TAG "v2026.12.1" CACHE STRING "SciForge git tag when fetching")

if(REAL_FETCH_SCIFORGE)
    include(FetchContent)
    # Source only (header-only): SciForge's own CMake must not join this build. From 3.18 a
    # SOURCE_SUBDIR that does not exist gives MakeAvailable exactly that; FetchContent_Populate, the
    # older spelling, is deprecated from 3.30 (CMP0169) and stays only for the 3.16/3.17 floor.
    if(CMAKE_VERSION VERSION_GREATER_EQUAL 3.18)
        FetchContent_Declare(sciforge GIT_REPOSITORY "${SCIFORGE_REPO}" GIT_TAG "${SCIFORGE_TAG}"
                             SOURCE_SUBDIR no-cmake-here)
        FetchContent_MakeAvailable(sciforge)
    else()
        FetchContent_Declare(sciforge GIT_REPOSITORY "${SCIFORGE_REPO}" GIT_TAG "${SCIFORGE_TAG}")
        FetchContent_GetProperties(sciforge)
        if(NOT sciforge_POPULATED)
            FetchContent_Populate(sciforge)
        endif()
    endif()
    set(SCIFORGE_INCLUDE_DIR "${sciforge_SOURCE_DIR}/include")
endif()

if(NOT EXISTS "${SCIFORGE_INCLUDE_DIR}/sciforge/test/framework.hpp")
    message(FATAL_ERROR
        "SciForge test harness not found at SCIFORGE_INCLUDE_DIR='${SCIFORGE_INCLUDE_DIR}'. "
        "Use -DREAL_FETCH_SCIFORGE=ON, or set -DSCIFORGE_INCLUDE_DIR=/path/to/sciforge/include.")
endif()

file(GLOB_RECURSE REAL_TEST_SOURCES CONFIGURE_DEPENDS tests/*.cpp)
# Standalone ThreadSanitizer programs with their own main() (run by `make tsan` / `make tsan-core`),
# not part of the framework suite — exclude them from the test binary.
list(FILTER REAL_TEST_SOURCES EXCLUDE REGEX "tests/compat/tsan_compat\\.cpp$")
list(FILTER REAL_TEST_SOURCES EXCLUDE REGEX "tests/engine/tsan_core\\.cpp$")
# Target name avoids a clash with CMake's generated RUN_TESTS on
# case-insensitive generators (Visual Studio).
add_executable(real_tests_bin ${REAL_TEST_SOURCES})
target_link_libraries(real_tests_bin PRIVATE real::real)
# Test-only prefilter work counter (O(n) smoke); never defined for production/wheel builds.
target_compile_definitions(real_tests_bin PRIVATE REAL_TEST_INSTRUMENT=1)
# The harness include path comes from SciForge, not from a local tests/ copy.
target_include_directories(real_tests_bin PRIVATE "${SCIFORGE_INCLUDE_DIR}")
# The C ABI shim is compiled into the test binary (tests/bindings/test_capi.cpp drives it) so real_capi.cpp is
# covered by the coverage floor and run under ASan/UBSan in the sanitize build — the same nets as the engine.
target_sources(real_tests_bin PRIVATE bindings/c/real_capi.cpp)
target_include_directories(real_tests_bin PRIVATE bindings/c)
set_target_properties(real_tests_bin PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON)

# Warnings-as-errors everywhere. IntelLLVM (icpx) and AppleClang accept the
# Clang flag set; only MSVC differs.
if(MSVC)
    # /Zc:__cplusplus makes __cplusplus report 202002L. C4268/C4269 fire on the
    # constexpr static_regex fixtures in tests/test_static.cpp (false positives
    # for the stateless compile-time wrappers); scoped to the test target.
    target_compile_options(real_tests_bin PRIVATE
        /W4 /WX /Zc:__cplusplus /EHsc /utf-8 /wd4268 /wd4269)
else()
    # -Wshadow is MSVC /W4's C4456/C4457/C4459 (a name hiding a local, a parameter or a global), and
    # -Wconversion -Wfloat-conversion its C4244/C4267 (a conversion that may lose data), which a POSIX-only
    # local gate would otherwise first see in CI.
    target_compile_options(real_tests_bin PRIVATE
        -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wsign-conversion -Wfloat-conversion -Werror)
    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        # Test-only, GCC-only: -Warray-bounds reports a false positive on the
        # small_vec union when its heap state is not visible to the optimizer;
        # -Wmismatched-new-delete fires because the allocation-counting test
        # hook in tests/test_static.cpp pairs malloc/free with operator new.
        target_compile_options(real_tests_bin PRIVATE
            -Wno-array-bounds -Wno-mismatched-new-delete)
    endif()
endif()

if(REAL_SANITIZE)
    if(MSVC)
        message(FATAL_ERROR "REAL_SANITIZE requires a GCC/Clang-family compiler")
    endif()
    # -g1: line tables are all a sanitizer report reads (function, file, line, inlined frames).
    # Full -g costs a third more compile time on every test TU, each of which instantiates the engine.
    # -fno-sanitize-recover: undefined behaviour stops the run; recovering, UBSan printed a line and the test
    # passed (a signed overflow in `\U` parsing went through the gate that way).
    target_compile_options(real_tests_bin PRIVATE
        -fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer -g1 -O1)
    target_link_options(real_tests_bin PRIVATE -fsanitize=address,undefined -fno-sanitize-recover=undefined)
    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        # libstdc++ <regex> _State std::function middle-end -Wmaybe-uninitialized FP under -O1.
        # Scoped to the sanitize build (ASan/UBSan is its purpose); the normal build keeps
        # -Werror=maybe-uninitialized on our code, so a real one is still caught there.
        target_compile_options(real_tests_bin PRIVATE -Wno-error=maybe-uninitialized)
    endif()
endif()

if(REAL_COVERAGE)
    # LLVM source-based coverage (Clang family). The Makefile coverage target
    # drives report generation with llvm-profdata / llvm-cov.
    if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        message(FATAL_ERROR "REAL_COVERAGE requires a Clang-family compiler")
    endif()
    target_compile_options(real_tests_bin PRIVATE
        -fprofile-instr-generate -fcoverage-mapping -O0 -g)
    target_link_options(real_tests_bin PRIVATE -fprofile-instr-generate)
endif()

# $<TARGET_FILE:...> resolves the per-config output path on multi-config
# generators (Visual Studio, Xcode).
add_test(NAME run_tests COMMAND $<TARGET_FILE:real_tests_bin>)

# Every resource limit lowered below its default (core/config.hpp), in a program of its own: the limits are
# per program, so the main suite keeps the defaults and this one checks that a lowered limit is enforced.
add_executable(real_limits_bin tests_limits/test_lowered_limits.cpp)
target_link_libraries(real_limits_bin PRIVATE real::real)
target_include_directories(real_limits_bin PRIVATE "${SCIFORGE_INCLUDE_DIR}")
target_compile_definitions(real_limits_bin PRIVATE
    REAL_MAX_REPEAT_COUNT=10 REAL_MAX_GROUP_COUNT=5 REAL_MAX_NESTING_DEPTH=8 REAL_MAX_LOOKAROUND_LENGTH=4
    REAL_MAX_PROGRAM_SIZE=256 REAL_MAX_DFA_STATES=16)
set_target_properties(real_limits_bin PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON)
if(NOT MSVC)
    target_compile_options(real_limits_bin PRIVATE
        -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wsign-conversion -Wfloat-conversion -Werror)
endif()
add_test(NAME lowered_limits COMMAND $<TARGET_FILE:real_limits_bin>)
if(NOT MSVC)
    # Raising a limit above its default must not compile; the expression names the refusal, so a build that
    # fails for any other reason does not pass.
    add_test(NAME raised_limit_refused
             COMMAND ${CMAKE_CXX_COMPILER} -std=c++20 -fsyntax-only -I${CMAKE_CURRENT_SOURCE_DIR}/include
                     -DREAL_MAX_REPEAT_COUNT=5000 ${CMAKE_CURRENT_SOURCE_DIR}/tests_limits/raised_limit.cpp)
    set_tests_properties(raised_limit_refused PROPERTIES
                         PASS_REGULAR_EXPRESSION "REAL_MAX_REPEAT_COUNT may only lower the default")
endif()
