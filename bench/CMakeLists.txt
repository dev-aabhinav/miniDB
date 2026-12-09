# Benchmark programs. Run them from the Release build only; numbers from a
# Debug or sanitizer build are not meaningful. Results go in bench/results/.
foreach(prog bench_range_scan bench_lookup cache_probe hash_growth bench_flooding bench_recovery bench_concurrency bench_pool_contention bench_table bench_sql)
    add_executable(${prog} ${prog}.cpp)
    target_link_libraries(${prog} PRIVATE minidb_engine Threads::Threads)
endforeach()

# map_node_gaps measures std::map only, so it does not need the engine.
add_executable(map_node_gaps map_node_gaps.cpp)
