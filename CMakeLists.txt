# miniDB top-level build.
#
# Layout:
#   engine/  storage engine library (pages, buffer pool, indexes) + its tests
#   bench/   benchmark programs (never part of the library)
#   server/  HTTP API server, visitor sessions, live events, crash lab (M7)
#
# Typical use:
#   cmake -B build -G Ninja && cmake --build build && ctest --test-dir build
cmake_minimum_required(VERSION 3.16)

project(miniDB LANGUAGES CXX)

# ---------------------------------------------------------------
# Language standard
# ---------------------------------------------------------------
# C++17 gives us std::optional, std::string_view, std::shared_mutex and
# structured bindings without needing a bleeding-edge compiler.
# EXTENSIONS OFF means -std=c++17 instead of -std=gnu++17, so we do not
# accidentally depend on GCC-only language extensions.
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Default to an optimised build: benchmarks are meaningless at -O0.
# Sanitizer builds pass -DCMAKE_BUILD_TYPE=Debug explicitly.
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

# Put every executable directly in build/ (not build/engine/...), so scripts
# and docs can always say ./build/<program>.
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})

add_compile_options(-Wall -Wextra -Wpedantic)

# ---------------------------------------------------------------
# Sanitizers (one at a time: ASan and TSan cannot be combined)
# ---------------------------------------------------------------
# ASan  = AddressSanitizer: out-of-bounds, use-after-free, leaks.
# UBSan = UndefinedBehaviorSanitizer: signed overflow, bad casts, misaligned loads.
# TSan  = ThreadSanitizer: data races (matters from M3, when threads arrive).
#   cmake -B build-asan -DCMAKE_BUILD_TYPE=Debug -DENABLE_SANITIZERS=ON
#   cmake -B build-tsan -DCMAKE_BUILD_TYPE=Debug -DENABLE_TSAN=ON
option(ENABLE_SANITIZERS "Build with ASan and UBSan" OFF)
option(ENABLE_TSAN "Build with ThreadSanitizer" OFF)

if(ENABLE_SANITIZERS AND ENABLE_TSAN)
    message(FATAL_ERROR "ENABLE_SANITIZERS and ENABLE_TSAN cannot be used together")
endif()

if(ENABLE_SANITIZERS)
    # -fno-sanitize-recover makes UBSan abort (so the test fails) instead of
    # printing a warning that CI would silently ignore.
    add_compile_options(-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined)
endif()

if(ENABLE_TSAN)
    add_compile_options(-fsanitize=thread -fno-omit-frame-pointer)
    add_link_options(-fsanitize=thread)
endif()

# ---------------------------------------------------------------
# GoogleTest: use the system copy if installed, otherwise download a
# pinned version (pinned so a new upstream release cannot break CI).
# ---------------------------------------------------------------
option(MINIDB_BUILD_TESTS "Build unit tests" ON)
option(MINIDB_BUILD_BENCH "Build benchmarks and tools" ON)

if(MINIDB_BUILD_TESTS)
    enable_testing()
    find_package(GTest QUIET)
    if(NOT GTest_FOUND)
        include(FetchContent)
        FetchContent_Declare(
            googletest
            GIT_REPOSITORY https://github.com/google/googletest.git
            GIT_TAG        v1.14.0
        )
        set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
        FetchContent_MakeAvailable(googletest)
    endif()
    include(GoogleTest)
endif()

# Threads (std::thread) for the engine's tests, tools and benchmarks.
find_package(Threads REQUIRED)

add_subdirectory(engine)

if(MINIDB_BUILD_BENCH)
    add_subdirectory(bench)
endif()

# HTTP API server (M7): needs cpp-httplib, fetched at configure time.
option(MINIDB_BUILD_SERVER "Build the HTTP API server" ON)
if(MINIDB_BUILD_SERVER)
    add_subdirectory(server)
endif()
