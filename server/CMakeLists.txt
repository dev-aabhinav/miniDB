# HTTP API server (M7).
#
# cpp-httplib (single header, MIT, ADR 0004) is fetched at a pinned tag so
# an upstream change cannot alter the build.
include(FetchContent)
FetchContent_Declare(
    httplib
    GIT_REPOSITORY https://github.com/yhirose/cpp-httplib.git
    GIT_TAG        v0.18.3
    GIT_SHALLOW    TRUE
)
FetchContent_GetProperties(httplib)
if(NOT httplib_POPULATED)
    # Only the header is used: no need to run its CMake project.
    FetchContent_Populate(httplib)
endif()

# Everything except main(), so the tests can run the server in-process.
add_library(minidb_server_lib STATIC
    src/json.cpp
    src/visitors.cpp
    src/seed.cpp
    src/crash_lab.cpp
    src/load_test.cpp
    src/checkpointer.cpp
    src/api.cpp
)
target_include_directories(minidb_server_lib PUBLIC include)
# SYSTEM: warnings inside the third-party header are not ours to fix.
target_include_directories(minidb_server_lib SYSTEM PUBLIC ${httplib_SOURCE_DIR})
target_link_libraries(minidb_server_lib PUBLIC minidb_engine Threads::Threads)

add_executable(minidb_server src/main.cpp)
target_link_libraries(minidb_server PRIVATE minidb_server_lib)

# The crash lab's worker: a separate program the server starts and kills.
add_executable(minidb_crashlab src/crashlab_worker.cpp)
target_link_libraries(minidb_crashlab PRIVATE minidb_engine Threads::Threads)
# For tabletest::CheckTableConsistency (heap and indexes agree), shared with the tests.
target_include_directories(minidb_crashlab PRIVATE ${CMAKE_SOURCE_DIR}/engine/tests)

if(MINIDB_BUILD_TESTS)
    add_executable(server_tests tests/server_test.cpp)
    target_link_libraries(server_tests PRIVATE minidb_server_lib GTest::gtest_main)
    target_include_directories(server_tests PRIVATE ${CMAKE_SOURCE_DIR}/engine/tests)
    # The crash lab test runs the real worker binary.
    target_compile_definitions(server_tests PRIVATE MINIDB_CRASHLAB_BIN="$<TARGET_FILE:minidb_crashlab>")
    add_dependencies(server_tests minidb_crashlab)
    # Same TSan setup as the engine's tests (see engine/tests/tsan.supp).
    if(ENABLE_TSAN)
        gtest_discover_tests(server_tests WORKING_DIRECTORY ${CMAKE_BINARY_DIR} DISCOVERY_TIMEOUT 60
            PROPERTIES ENVIRONMENT
            "TSAN_OPTIONS=suppressions=${CMAKE_SOURCE_DIR}/engine/tests/tsan.supp:halt_on_error=1:second_deadlock_stack=1")
    else()
        gtest_discover_tests(server_tests WORKING_DIRECTORY ${CMAKE_BINARY_DIR} DISCOVERY_TIMEOUT 60)
    endif()
endif()
