#include "minidb_server/load_test.h"

#include <algorithm>
#include <atomic>
#include <memory>
#include <random>

#include "minidb/sql/session.h"

namespace minidb {
namespace server {

namespace {

using Clock = std::chrono::steady_clock;

// The private table of the "mixed" workload. The "v_" prefix makes it
// invisible to visitors and dropped at the next server start, like a
// visitor's table; "lt" is not hex, so no visitor prefix can collide with it.
constexpr const char* kTable = "v_lt_items";

// One worker's results since the runner last collected them. The worker
// appends under its own mutex; the runner swaps the vectors out every window,
// so the two only meet for a moment four times a second.
struct WorkerLog {
    std::mutex mu;
    std::vector<std::uint32_t> latency_us;
    std::int64_t reads = 0;
    std::int64_t writes = 0;
    std::int64_t errors = 0;
};

// The p-th percentile (0..1) of `v` (reorders it). 0 for an empty vector.
double Percentile(std::vector<std::uint32_t>& v, double p) {
    if (v.empty()) return 0;
    std::size_t k = static_cast<std::size_t>(p * static_cast<double>(v.size() - 1));
    std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(k), v.end());
    return v[k];
}

}  // namespace


const char* LoadTest::ToString(Phase p) {
    switch (p) {
        case Phase::kIdle: return "idle";
        case Phase::kRunning: return "running";
        case Phase::kDone: return "done";
        case Phase::kFailed: return "failed";
    }
    return "?";
}


LoadTest::LoadTest(Database* db, LoadTestOptions options) : db_(db), options_(options) {}


LoadTest::~LoadTest() { Wait(); }


void LoadTest::Wait() {
    if (runner_.joinable()) runner_.join();
}


bool LoadTest::Start(const std::string& workload, std::string* reason) {
    std::lock_guard<std::mutex> lock(mu_);
    if (status_.phase == Phase::kRunning) {
        *reason = "a load test is already running";
        return false;
    }
    if (ever_ran_ && Clock::now() - last_end_ < options_.cooldown) {
        *reason = "the load test is cooling down; try again in a few seconds";
        return false;
    }
    if (runner_.joinable()) runner_.join();   // the previous run has finished its work
    int run = status_.run + 1;
    status_ = Status{};
    status_.run = run;
    status_.phase = Phase::kRunning;
    status_.workload = workload;
    status_.threads = options_.threads;
    ever_ran_ = true;
    runner_ = std::thread([this, run, workload] { Run(run, workload); });
    return true;
}


LoadTest::Status LoadTest::GetStatus() const {
    std::lock_guard<std::mutex> lock(mu_);
    return status_;
}


void LoadTest::Run(int run, std::string workload) {
    (void)run;
    try {
        TableInfo* users = db_->Catalog()->GetTable("users");
        if (users == nullptr) throw std::runtime_error("no shared users table");
        const std::int64_t max_id = std::max<std::int64_t>(1, db_->Stats()->Get(users).rows);
        const bool mixed = workload == "mixed";
        if (mixed) {
            sql::Session admin(db_);
            if (db_->Catalog()->GetTable(kTable) != nullptr) admin.Execute(std::string("DROP TABLE ") + kTable);
            for (const std::string& q : {std::string("CREATE TABLE ") + kTable + " (id INTEGER NOT NULL, note VARCHAR(32))",
                                        std::string("CREATE UNIQUE INDEX v_lt_items_id ON ") + kTable + " (id)"}) {
                sql::QueryResult r = admin.Execute(q);
                if (!r.ok) throw std::runtime_error(r.error);
            }
        }

        std::vector<std::unique_ptr<WorkerLog>> logs;
        for (int t = 0; t < options_.threads; ++t) logs.push_back(std::make_unique<WorkerLog>());
        std::atomic<bool> stop{false};
        std::atomic<int> inserts_left{mixed ? options_.max_inserts : 0};
        std::atomic<std::int64_t> next_id{1};
        std::uint64_t hits0 = db_->Bpm()->Hits(), misses0 = db_->Bpm()->Misses();

        std::vector<std::thread> workers;
        for (int t = 0; t < options_.threads; ++t) {
            workers.emplace_back([&, t] {
                sql::Session s(db_);
                std::mt19937_64 r(std::random_device{}() + static_cast<unsigned>(t));
                WorkerLog& log = *logs[static_cast<std::size_t>(t)];
                while (!stop.load(std::memory_order_relaxed)) {
                    bool write = mixed && r() % 10 == 0 && inserts_left.fetch_sub(1) > 0;
                    std::string q = write ? std::string("INSERT INTO ") + kTable + " VALUES (" +
                                                std::to_string(next_id.fetch_add(1)) + ", 'load test')"
                                          : "SELECT name FROM users WHERE id = " +
                                                std::to_string(1 + static_cast<std::int64_t>(r() % static_cast<std::uint64_t>(max_id)));
                    auto t0 = Clock::now();
                    bool ok = s.Execute(q).ok;
                    auto us = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - t0).count();
                    std::lock_guard<std::mutex> lock(log.mu);
                    log.latency_us.push_back(static_cast<std::uint32_t>(std::min<long long>(us, UINT32_MAX)));
                    if (!ok) ++log.errors;
                    else if (write) ++log.writes;
                    else ++log.reads;
                }
            });
        }

        // Collect every window until the duration is over.
        std::vector<std::uint32_t> all;
        std::int64_t writes = 0, errors = 0;
        auto start = Clock::now();
        auto collect = [&](double t_ms, double window_s) {
            std::vector<std::uint32_t> lat;
            Window w;
            for (auto& log : logs) {
                std::lock_guard<std::mutex> lock(log->mu);
                lat.insert(lat.end(), log->latency_us.begin(), log->latency_us.end());
                log->latency_us.clear();
                w.reads += log->reads;
                w.writes += log->writes;
                errors += log->errors;
                log->reads = log->writes = log->errors = 0;
            }
            writes += w.writes;
            w.t_ms = t_ms;
            w.ops_per_s = static_cast<double>(lat.size()) / window_s;
            all.insert(all.end(), lat.begin(), lat.end());
            w.p50_us = Percentile(lat, 0.50);
            w.p99_us = Percentile(lat, 0.99);
            std::lock_guard<std::mutex> lock(mu_);
            status_.series.push_back(w);
        };
        auto window_end = start + options_.window;
        while (window_end <= start + options_.duration) {
            std::this_thread::sleep_until(window_end);
            double t_ms = std::chrono::duration<double, std::milli>(window_end - start).count();
            collect(t_ms, std::chrono::duration<double>(options_.window).count());
            window_end += options_.window;
        }
        stop = true;
        for (auto& w : workers) w.join();
        double elapsed_s = std::chrono::duration<double>(Clock::now() - start).count();
        // Operations that finished after the last window still count in the totals.
        for (auto& log : logs) {
            all.insert(all.end(), log->latency_us.begin(), log->latency_us.end());
            writes += log->writes;
            errors += log->errors;
        }

        std::lock_guard<std::mutex> lock(mu_);
        status_.duration_ms = elapsed_s * 1000;
        status_.ops = static_cast<std::int64_t>(all.size());
        status_.writes = writes;
        status_.errors = errors;
        status_.ops_per_s = static_cast<double>(all.size()) / elapsed_s;
        status_.max_us = all.empty() ? 0 : *std::max_element(all.begin(), all.end());
        status_.p50_us = Percentile(all, 0.50);
        status_.p99_us = Percentile(all, 0.99);
        status_.pool_hits = db_->Bpm()->Hits() - hits0;
        status_.pool_misses = db_->Bpm()->Misses() - misses0;
        status_.phase = Phase::kDone;
        last_end_ = Clock::now();
    } catch (const std::exception& e) {
        std::lock_guard<std::mutex> lock(mu_);
        status_.phase = Phase::kFailed;
        status_.error = e.what();
        last_end_ = Clock::now();
    }
}

}  // namespace server
}  // namespace minidb
