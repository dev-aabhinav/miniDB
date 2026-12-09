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
    src/lock_types.cpp
    src/lock_manager.cpp
    src/transactional_tree.cpp
    src/schema.cpp
    src/key_codec.cpp
    src/slotted_page.cpp
    src/table_heap.cpp
    src/catalog.cpp
    src/table_manager.cpp
    src/sql/lexer.cpp
    src/sql/parser.cpp
    src/sql/expression.cpp
    src/sql/binder.cpp
    src/sql/stats.cpp
    src/sql/executor.cpp
    src/sql/planner.cpp
    src/sql/session.cpp
    src/sql/deadline.cpp
    src/events.cpp
)

# The lock manager runs a deadlock-detector thread.
target_link_libraries(minidb_engine PUBLIC Threads::Threads)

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
        tests/b_plus_tree_bytes_test.cpp
        tests/b_plus_tree_insert_test.cpp
        tests/b_plus_tree_delete_test.cpp
        tests/extendible_hash_table_test.cpp
        tests/wal_test.cpp
        tests/recovery_test.cpp
        tests/crash_recovery_test.cpp
        tests/concurrency_test.cpp
        tests/lock_manager_test.cpp
        tests/isolation_test.cpp
        tests/schema_test.cpp
        tests/table_heap_test.cpp
        tests/catalog_test.cpp
        tests/sql_parser_test.cpp
        tests/sql_test.cpp
        tests/sql_differential_test.cpp
        tests/events_test.cpp
        tests/sql_policy_test.cpp
        tests/txn_logging_test.cpp
    )
    # The concurrency tests start threads.
    target_link_libraries(unit_tests PRIVATE Threads::Threads)
    target_link_libraries(unit_tests PRIVATE minidb_engine GTest::gtest_main)

    # Registers each TEST() as its own ctest entry, so a failure names the test.
    # Tests create temporary .db files, so run them in the build directory.
    #
    # Under ThreadSanitizer, ignore lock-order reports about page latches only
    # (frames are reused for different pages; see tests/tsan.supp for why).
    # Data races and every other mutex are still checked, and any report
    # fails the test (halt_on_error).
    if(ENABLE_TSAN)
        gtest_discover_tests(unit_tests WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
            PROPERTIES ENVIRONMENT
            "TSAN_OPTIONS=suppressions=${CMAKE_CURRENT_SOURCE_DIR}/tests/tsan.supp:halt_on_error=1:second_deadlock_stack=1")
    else()
        gtest_discover_tests(unit_tests WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
    endif()
endif()

if(MINIDB_BUILD_BENCH)
    # Prints B+ tree height / leaf count / fill factor after N inserts.
    add_executable(tree_shape tools/tree_shape.cpp)
    target_link_libraries(tree_shape PRIVATE minidb_engine)

    # Long-running randomized crash test (shares its workload with the unit test).
    add_executable(crash_test tools/crash_test.cpp)
    target_link_libraries(crash_test PRIVATE minidb_engine Threads::Threads)
    target_include_directories(crash_test PRIVATE tests)
endif()

# Interactive SQL shell (M6).
add_executable(minidb_sql tools/sql_shell.cpp)
target_link_libraries(minidb_sql PRIVATE minidb_engine Threads::Threads)
