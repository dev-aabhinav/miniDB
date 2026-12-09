// Long-running crash test: the same kill loop as the unit test
// (engine/tests/crash_workload.h), with more iterations and a summary.
//
//   ./build/crash_test [iterations=200] [power_loss=0|1] [seed=1] [max_delay_us=25000] [threads=1]
//
// Exit status 0 = every recovery produced exactly the committed data and a
// valid B+ tree.

#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "crash_workload.h"

using namespace minidb;
using namespace minidb::crashtest;

int main(int argc, char** argv) {
    CrashLoopOptions opt;
    opt.iterations = (argc > 1) ? std::atoi(argv[1]) : 200;
    opt.power_loss = (argc > 2) && std::atoi(argv[2]) != 0;
    opt.seed = (argc > 3) ? std::strtoull(argv[3], nullptr, 10) : 1;
    opt.max_delay_us = (argc > 4) ? std::atoi(argv[4]) : 25000;
    opt.threads = (argc > 5) ? std::atoi(argv[5]) : 1;
    if (opt.threads > 1) {
        opt.child_pool_frames = 16 * static_cast<std::size_t>(opt.threads);
    }

    std::printf("# crash_test: iterations=%d power_loss=%d seed=%llu max_delay_us=%d threads=%d "
                "(pool %zu frames, leaf/internal max %d/%d, checkpoint every %d txns)\n",
                opt.iterations, opt.power_loss ? 1 : 0, static_cast<unsigned long long>(opt.seed),
                opt.max_delay_us, opt.threads, opt.child_pool_frames, opt.leaf_max, opt.internal_max,
                opt.checkpoint_every);

    const std::string prefix = "crash_tool_" + std::to_string(::getpid());
    CrashLoopResult r = RunCrashLoop(prefix, opt);

    std::vector<double> ms = r.recovery_ms;
    std::sort(ms.begin(), ms.end());
    auto pct = [&](double p) { return ms.empty() ? 0.0 : ms[static_cast<std::size_t>(p * (ms.size() - 1))]; };

    std::printf("kills: %d\n", r.kills);
    std::printf("transactions decided at the end: %llu\n", static_cast<unsigned long long>(r.transactions));
    std::printf("kills where the unacknowledged transaction had committed: %llu\n",
                static_cast<unsigned long long>(r.in_flight_committed));
    std::printf("recoveries that rolled back losers: %llu\n", static_cast<unsigned long long>(r.recoveries_with_losers));
    std::printf("recoveries that undid a half-finished operation (physical undo): %llu\n",
                static_cast<unsigned long long>(r.recoveries_with_physical_undo));
    std::printf("recoveries that cut off a torn log tail: %llu\n",
                static_cast<unsigned long long>(r.recoveries_with_torn_tail));
    std::printf("recovery time (ms): p50 %.3f, p99 %.3f, max %.3f\n", pct(0.5), pct(0.99), ms.empty() ? 0.0 : ms.back());
    std::vector<double> kb = r.recovery_log_bytes;
    std::sort(kb.begin(), kb.end());
    if (!kb.empty()) {
        std::printf("log scanned per recovery (KB): p50 %.1f, max %.1f\n",
                    kb[kb.size() / 2] / 1024, kb.back() / 1024);
    }
    std::printf("result: %s\n", r.error.empty() ? "PASS" : ("FAIL: " + r.error).c_str());
    return r.error.empty() ? 0 : 1;
}
