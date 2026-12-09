// Randomized crash testing: a child process runs a stream of transactions
// (inserts, removes, commits, aborts, checkpoints) and is killed with SIGKILL
// at a random moment, over and over, on the SAME database files. A kill can
// land anywhere: mid-operation, mid-commit, mid-rollback, mid-checkpoint, or
// during the recovery the next child runs when it opens the database.
//
// After every kill the database is recovered (on a copy) and must contain
// exactly the committed transactions, with a valid B+ tree. The loop itself
// is in crash_workload.h, shared with tools/crash_test.cpp for long runs.
//
// Power-loss mode additionally throws away a random part of the log that was
// never fsynced, which is what a power cut can do (often mid-record: a torn tail). That catches a commit that
// returns before its COMMIT record is durable, or a page written before its
// log records (a WAL-rule violation).

#include <gtest/gtest.h>

#include <unistd.h>

#include <cstdio>
#include <string>

#include "crash_workload.h"

namespace minidb {
namespace {

using namespace crashtest;

// Sanitizer builds run 5-15x slower, so a child needs longer than the normal
// kill window just to open the database and start its threads. Without a
// wider window the test would kill every child before any transaction
// finished, and the "made progress" check below would (rightly) fail.
int KillWindowUs() {
#if defined(__SANITIZE_THREAD__) || defined(__SANITIZE_ADDRESS__)
    return 25000 * 8;
#else
    return 25000;
#endif
}

std::string Prefix(const char* name) {
    return std::string("crash_test_") + std::to_string(::getpid()) + "_" + name;
}

void Report(const char* label, const CrashLoopResult& r) {
    std::printf("    [%s] %d kills, %llu transactions decided, %llu recoveries with losers, "
                "%llu killed mid-operation, %llu torn tails\n",
                label, r.kills, static_cast<unsigned long long>(r.transactions),
                static_cast<unsigned long long>(r.recoveries_with_losers),
                static_cast<unsigned long long>(r.recoveries_with_physical_undo),
                static_cast<unsigned long long>(r.recoveries_with_torn_tail));
}

TEST(CrashRecoveryTest, RandomKillsPreserveCommittedDataAndTreeInvariants) {
    CrashLoopOptions opt;
    opt.max_delay_us = KillWindowUs();
    opt.iterations = 30;
    opt.seed = 2026;
    CrashLoopResult r = RunCrashLoop(Prefix("kill"), opt);
    EXPECT_EQ(r.error, "");
    EXPECT_EQ(r.kills, 30);
    EXPECT_GT(r.transactions, 0u);   // the workload made progress across crashes
    Report("crash test", r);
}

TEST(CrashRecoveryTest, RandomKillsWithSimulatedPowerLoss) {
    CrashLoopOptions opt;
    opt.max_delay_us = KillWindowUs();
    opt.iterations = 30;
    opt.seed = 7;
    opt.power_loss = true;
    CrashLoopResult r = RunCrashLoop(Prefix("power"), opt);
    EXPECT_EQ(r.error, "");
    EXPECT_EQ(r.kills, 30);
    EXPECT_GT(r.transactions, 0u);
    Report("crash test, power loss", r);
}

// Four workload threads share one tree (and its pages, splits and merges) but
// not keys. A kill leaves several operations half-done at once. Physical undo
// of each is only correct because an operation keeps every page it changed
// write-latched until its OP_END is logged (ADR 0017), so no two unfinished
// operations can have touched the same page.
TEST(CrashRecoveryTest, RandomKillsWithFourConcurrentThreads) {
    CrashLoopOptions opt;
    opt.max_delay_us = KillWindowUs();
    opt.iterations = 25;
    opt.seed = 99;
    opt.threads = 4;
    opt.child_pool_frames = 64;   // 4 threads may each hold several pins at once
    CrashLoopResult r = RunCrashLoop(Prefix("threads"), opt);
    EXPECT_EQ(r.error, "");
    EXPECT_EQ(r.kills, 25);
    EXPECT_GT(r.transactions, 0u);
    Report("crash test, 4 threads", r);
}

TEST(CrashRecoveryTest, RandomKillsWithFourThreadsAndPowerLoss) {
    CrashLoopOptions opt;
    opt.max_delay_us = KillWindowUs();
    opt.iterations = 25;
    opt.seed = 123;
    opt.threads = 4;
    opt.child_pool_frames = 64;
    opt.power_loss = true;
    CrashLoopResult r = RunCrashLoop(Prefix("threads_power"), opt);
    EXPECT_EQ(r.error, "");
    EXPECT_EQ(r.kills, 25);
    EXPECT_GT(r.transactions, 0u);
    Report("crash test, 4 threads, power loss", r);
}

}  // namespace
}  // namespace minidb
