// Isolates the buffer pool's own cost under concurrency (no B+ tree).
//
//   ./build/bench_pool_contention [seconds=1] [reps=3]
//
// Two micro-workloads, each at 1/2/4 threads, all pages in memory:
//   fetch+unpin   FetchPage + UnpinPage of a random page out of 1,000:
//                 measures the pool's single mutex (taken twice per access).
//   read latch    FetchPageRead + release of the SAME page by every thread:
//                 the pool mutex plus one shared latch everybody updates,
//                 like the tree's header and root pages.
// Used to explain why the B+ tree benchmark (bench_concurrency) does not
// scale with threads.

#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "minidb/buffer_pool_manager.h"
#include "minidb/page_guard.h"

using namespace minidb;

int main(int argc, char** argv) {
    const double seconds = (argc > 1) ? std::atof(argv[1]) : 1.0;
    const int reps = (argc > 2) ? std::atoi(argv[2]) : 3;
    const std::string path = "bench_pool_" + std::to_string(::getpid()) + ".db";
    std::remove(path.c_str());

    DiskManager dm(path);
    BufferPoolManager bpm(1024, &dm);
    for (int i = 0; i < 1000; ++i) {
        page_id_t p;
        bpm.NewPage(&p);
        bpm.UnpinPage(p, true);
    }

    std::printf("# bench_pool_contention: %.1f s per run, %d reps (median), hardware threads: %u\n",
                seconds, reps, std::thread::hardware_concurrency());
    std::printf("| workload | threads | page accesses/sec | vs 1 thread |\n|---|---|---|---|\n");

    for (bool latch : {false, true}) {
        double base = 0;
        for (int threads : {1, 2, 4}) {
            std::vector<double> results;
            for (int rep = 0; rep < reps; ++rep) {
                std::atomic<bool> stop{false};
                std::vector<std::uint64_t> counts(threads, 0);
                std::vector<std::thread> pool;
                for (int t = 0; t < threads; ++t) {
                    pool.emplace_back([&, t] {
                        std::mt19937 rng(rep * 100 + t);
                        std::uniform_int_distribution<int> page(0, 999);
                        std::uint64_t n = 0;
                        while (!stop.load(std::memory_order_relaxed)) {
                            if (latch) {
                                PageGuard g = FetchPageRead(&bpm, 0);
                            } else {
                                page_id_t p = page(rng);
                                bpm.FetchPage(p);
                                bpm.UnpinPage(p, false);
                            }
                            ++n;
                        }
                        counts[t] = n;
                    });
                }
                auto start = std::chrono::steady_clock::now();
                std::this_thread::sleep_for(std::chrono::duration<double>(seconds));
                stop.store(true);
                for (std::thread& th : pool) th.join();
                double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
                std::uint64_t total = 0;
                for (std::uint64_t c : counts) total += c;
                results.push_back(static_cast<double>(total) / elapsed);
            }
            std::sort(results.begin(), results.end());
            double median = results[results.size() / 2];
            if (threads == 1) base = median;
            std::printf("| %s | %d | %.0f | %.2fx |\n", latch ? "read latch, same page" : "fetch+unpin, random page",
                        threads, median, median / base);
            std::fflush(stdout);
        }
    }
    std::remove(path.c_str());
    return 0;
}
