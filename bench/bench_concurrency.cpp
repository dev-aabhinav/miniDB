// B+ tree throughput and latency with 1/2/4 threads.
//
//   ./build/bench_concurrency [seconds=2] [reps=3] [keys=200000]
//
// Setup: a B+ tree with `keys` even keys (real node sizes), buffer pool big
// enough to hold all of it: the benchmark measures latching and the buffer
// pool's mutex, NOT the disk. No log manager (index concurrency only).
//
// Workloads (each operation picks a random key):
//   read-heavy  95% Find, 5% Insert/Remove
//   mixed       50% Find, 25% Insert, 25% Remove
//   write-heavy 10% Find, 45% Insert, 45% Remove
// Inserts use odd keys (so they usually succeed), removes any key.
//
// For each (workload, threads, latching mode): run for `seconds`, `reps`
// times; report the median ops/sec, and p50/p99 latency of the median run.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "bench_util.h"
#include "minidb/b_plus_tree.h"

using namespace minidb;
using Clock = std::chrono::steady_clock;

namespace {

struct Workload {
    const char* name;
    int find_pct;
    int insert_pct;   // the rest are removes
};

struct RunResult {
    double ops_per_sec = 0;
    double p50_us = 0;
    double p99_us = 0;
    double retry_pct = 0;
};

double Percentile(std::vector<double>& v, double p) {
    if (v.empty()) return 0;
    std::size_t k = static_cast<std::size_t>(p * static_cast<double>(v.size() - 1));
    std::nth_element(v.begin(), v.begin() + static_cast<long>(k), v.end());
    return v[k];
}

RunResult RunOnce(const Workload& w, int threads, bool optimistic, double seconds, std::int64_t keys,
                  int rep) {
    const std::string path = "bench_concurrency_" + std::to_string(::getpid()) + ".db";
    std::remove(path.c_str());
    DiskManager dm(path);
    BufferPoolManager bpm(32768, &dm);   // 128 MB: everything stays in memory
    BPlusTree tree(&bpm);
    tree.SetOptimisticWrites(optimistic);

    {
        std::vector<std::int64_t> order(keys);
        for (std::int64_t i = 0; i < keys; ++i) order[i] = 2 * i;
        std::shuffle(order.begin(), order.end(), std::mt19937_64(42));
        for (std::int64_t k : order) tree.Insert(k, k);
    }

    std::atomic<bool> stop{false};
    std::vector<std::uint64_t> ops(threads, 0);
    std::vector<std::vector<double>> latencies(threads);

    std::vector<std::thread> pool;
    for (int t = 0; t < threads; ++t) {
        pool.emplace_back([&, t] {
            std::mt19937_64 rng(1000 * rep + t);
            std::uniform_int_distribution<std::int64_t> key(0, 2 * keys);
            std::uniform_int_distribution<int> pct(0, 99);
            latencies[t].reserve(1 << 22);
            std::uint64_t n = 0;
            while (!stop.load(std::memory_order_relaxed)) {
                std::int64_t k = key(rng);
                int p = pct(rng);
                auto t0 = Clock::now();
                if (p < w.find_pct) {
                    (void)tree.Find(k);
                } else if (p < w.find_pct + w.insert_pct) {
                    tree.Insert(k | 1, k);
                } else {
                    tree.Remove(k);
                }
                auto t1 = Clock::now();
                if ((n & 7) == 0) {   // sample 1 in 8 latencies (enough for p99, less overhead)
                    latencies[t].push_back(std::chrono::duration<double, std::micro>(t1 - t0).count());
                }
                ++n;
            }
            ops[t] = n;
        });
    }

    auto start = Clock::now();
    std::this_thread::sleep_for(std::chrono::duration<double>(seconds));
    stop.store(true);
    for (std::thread& th : pool) th.join();
    double elapsed = std::chrono::duration<double>(Clock::now() - start).count();

    std::uint64_t total = 0;
    std::vector<double> all;
    for (int t = 0; t < threads; ++t) {
        total += ops[t];
        all.insert(all.end(), latencies[t].begin(), latencies[t].end());
    }

    RunResult r;
    r.ops_per_sec = static_cast<double>(total) / elapsed;
    r.p50_us = Percentile(all, 0.50);
    r.p99_us = Percentile(all, 0.99);
    std::uint64_t writes = total * static_cast<std::uint64_t>(100 - w.find_pct) / 100;
    r.retry_pct = writes ? 100.0 * static_cast<double>(tree.OptimisticRetries()) / static_cast<double>(writes) : 0;

    std::string integrity = tree.CheckIntegrity();
    if (!integrity.empty()) {
        std::fprintf(stderr, "TREE INVALID after run: %s\n", integrity.c_str());
        std::exit(1);
    }
    std::remove(path.c_str());
    return r;
}

}  // namespace


int main(int argc, char** argv) {
    const double seconds = (argc > 1) ? std::atof(argv[1]) : 2.0;
    const int reps = (argc > 2) ? std::atoi(argv[2]) : 3;
    const std::int64_t keys = (argc > 3) ? std::atoll(argv[3]) : 200000;

    std::printf("# bench_concurrency: %lld preloaded keys, %.1f s per run, %d reps (median ops/s; "
                "latency percentiles of the median run, 1 in 8 operations sampled), hardware threads: %u\n",
                static_cast<long long>(keys), seconds, reps, std::thread::hardware_concurrency());
    std::printf("# compiler %s, %s\n", __VERSION__,
#ifdef NDEBUG
                "NDEBUG (Release)"
#else
                "asserts ON (not a Release build!)"
#endif
    );
    std::printf("| workload | latching | threads | ops/sec | speedup vs 1 thread | p50 us | p99 us | optimistic retries %% of writes |\n");
    std::printf("|---|---|---|---|---|---|---|---|\n");

    const Workload workloads[] = {{"read-heavy", 95, 3}, {"mixed", 50, 25}, {"write-heavy", 10, 45}};
    for (const Workload& w : workloads) {
        for (bool optimistic : {true, false}) {
            double base = 0;
            for (int threads : {1, 2, 4}) {
                std::vector<RunResult> runs;
                for (int rep = 0; rep < reps; ++rep) {
                    runs.push_back(RunOnce(w, threads, optimistic, seconds, keys, rep));
                }
                std::sort(runs.begin(), runs.end(),
                          [](const RunResult& a, const RunResult& b) { return a.ops_per_sec < b.ops_per_sec; });
                const RunResult& m = runs[runs.size() / 2];
                if (threads == 1) base = m.ops_per_sec;
                std::printf("| %s | %s | %d | %.0f | %.2fx | %.2f | %.2f | %s |\n", w.name,
                            optimistic ? "optimistic" : "pessimistic", threads, m.ops_per_sec,
                            m.ops_per_sec / base, m.p50_us, m.p99_us,
                            optimistic ? (std::to_string(m.retry_pct).substr(0, 4)).c_str() : "-");
                std::fflush(stdout);
            }
        }
    }
    return 0;
}
