# The storage engine: one static library that every other part links against.
add_library(minidb_engine
    src/disk_manager.cpp
    src/lru_replacer.cpp
    src/lru_k_replacer.cpp
    src/buffer_pool_manager.cpp
    src/b_plus_tree.cpp
    src/extendible_hash_table.cpp
    src/log_record.cpp
    src/log_manager.cpp
    src/page_guard.cpp
    src/transaction_manager.cpp
    src/recovery_manager.cpp
    src/database.cpp
)

# PUBLIC: anything linking minidb_engine can write #include "minidb/..."
target_include_directories(minidb_engine PUBLIC include)

if(MINIDB_BUILD_TESTS)
    add_executable(unit_tests
        tests/disk_manager_test.cpp
        tests/lru_cache_test.cpp
        tests/lru_replacer_test.cpp
        tests/lru_k_replacer_test.cpp
        tests/buffer_pool_manager_test.cpp
        tests/page_guard_test.cpp
        tests/b_plus_tree_search_test.cpp
        tests/b_plus_tree_insert_test.cpp
        tests/b_plus_tree_delete_test.cpp
        tests/extendible_hash_table_test.cpp
        tests/wal_test.cpp
        tests/recovery_test.cpp
        tests/crash_recovery_test.cpp
    )
    target_link_libraries(unit_tests PRIVATE minidb_engine GTest::gtest_main)

    # Registers each TEST() as its own ctest entry, so a failure names the test.
    # Tests create temporary .db files, so run them in the build directory.
    gtest_discover_tests(unit_tests WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
endif()

if(MINIDB_BUILD_BENCH)
    # Prints B+ tree height / leaf count / fill factor after N inserts.
    add_executable(tree_shape tools/tree_shape.cpp)
    target_link_libraries(tree_shape PRIVATE minidb_engine)

    # Long-running randomized crash test (shares its workload with the unit test).
    add_executable(crash_test tools/crash_test.cpp)
    target_link_libraries(crash_test PRIVATE minidb_engine)
    target_include_directories(crash_test PRIVATE tests)
endif()
