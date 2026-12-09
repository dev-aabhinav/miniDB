#include "minidb_server/crash_lab.h"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <random>
#include <sstream>

namespace minidb {
namespace server {

namespace {

using Clock = std::chrono::steady_clock;

// A child process whose stdout and stderr come back through a pipe.
struct Child {
    pid_t pid = -1;
    int fd = -1;        // read end
    std::string pending;   // bytes read but not yet a full line
};

Child Spawn(const std::string& path, const std::string& mode, const std::string& prefix) {
    int p[2];
    // O_CLOEXEC on both ends: the child gets the write end as its stdout /
    // stderr through dup2 (which clears the flag on the copies); nothing else
    // of ours survives its exec. (A second child must not hold this pipe.)
    if (::pipe2(p, O_CLOEXEC) != 0) throw std::runtime_error(std::string("pipe: ") + std::strerror(errno));
    // argv is built BEFORE fork: after fork, the child may only call
    // async-signal-safe functions (no allocation).
    std::vector<char*> argv = {const_cast<char*>(path.c_str()), const_cast<char*>(mode.c_str()),
                               const_cast<char*>(prefix.c_str()), nullptr};
    // The server blocks SIGTERM / SIGINT in all threads (main.cpp waits for
    // them with sigwait), and a signal mask survives fork and exec: the child
    // must start with nothing blocked, like any program.
    sigset_t nothing;
    sigemptyset(&nothing);
    pid_t parent = ::getpid();
    pid_t pid = ::fork();
    if (pid < 0) throw std::runtime_error(std::string("fork: ") + std::strerror(errno));
    if (pid == 0) {
        ::prctl(PR_SET_PDEATHSIG, SIGKILL);   // die with the server
        // If the server died between fork and prctl, the signal will never
        // come: the child now belongs to another process. Give up.
        if (::getppid() != parent) ::_exit(126);
        ::sigprocmask(SIG_SETMASK, &nothing, nullptr);
        ::dup2(p[1], STDOUT_FILENO);
        ::dup2(p[1], STDERR_FILENO);
        ::close(p[0]);
        ::close(p[1]);
        ::execv(path.c_str(), argv.data());
        ::_exit(127);   // exec failed
    }
    ::close(p[1]);
    return Child{pid, p[0], {}};
}

// Reads whatever arrives within `timeout_ms`; returns complete lines.
// `*eof` is set when the child closed its end (exited).
std::vector<std::string> ReadLines(Child* c, int timeout_ms, bool* eof) {
    std::vector<std::string> lines;
    pollfd pfd{c->fd, POLLIN, 0};
    if (::poll(&pfd, 1, timeout_ms) > 0) {
        char buf[4096];
        ssize_t n = ::read(c->fd, buf, sizeof(buf));
        if (n <= 0) {
            *eof = true;
        } else {
            c->pending.append(buf, static_cast<std::size_t>(n));
        }
    }
    std::size_t nl;
    while ((nl = c->pending.find('\n')) != std::string::npos) {
        lines.push_back(c->pending.substr(0, nl));
        c->pending.erase(0, nl + 1);
    }
    return lines;
}

int Reap(Child* c) {
    int status = 0;
    ::waitpid(c->pid, &status, 0);   // no zombies
    if (c->fd >= 0) ::close(c->fd);
    c->fd = -1;
    return status;
}

// "key value" -> value
std::string ValueOf(const std::string& line, const std::string& key) {
    if (line.rfind(key + " ", 0) == 0) return line.substr(key.size() + 1);
    return "";
}

}  // namespace


const char* CrashLab::ToString(Phase p) {
    switch (p) {
        case Phase::kIdle: return "idle";
        case Phase::kStarting: return "starting";
        case Phase::kRunning: return "running";
        case Phase::kRecovering: return "recovering";
        case Phase::kDone: return "done";
        case Phase::kFailed: return "failed";
    }
    return "?";
}


CrashLab::CrashLab(CrashLabOptions options, EventLog* events) : options_(std::move(options)), events_(events) {}


CrashLab::~CrashLab() { Wait(); }


void CrashLab::Wait() {
    if (runner_.joinable()) runner_.join();
}


bool CrashLab::Start(std::string* reason) {
    std::lock_guard<std::mutex> lock(mu_);
    if (status_.phase == Phase::kStarting || status_.phase == Phase::kRunning || status_.phase == Phase::kRecovering) {
        *reason = "a crash test is already running";
        return false;
    }
    if (ever_ran_ && Clock::now() - last_end_ < options_.cooldown) {
        *reason = "the crash lab is cooling down; try again in a few seconds";
        return false;
    }
    struct stat st {};
    if (::stat(options_.worker_path.c_str(), &st) != 0 || !(st.st_mode & S_IXUSR)) {
        *reason = "crash lab worker not found";
        return false;
    }
    if (runner_.joinable()) runner_.join();   // the previous run's thread has finished its work
    int run = ++status_.run;
    int verified = status_.runs_verified, failed = status_.runs_failed;
    status_ = Status{};
    status_.run = run;
    status_.runs_verified = verified;
    status_.runs_failed = failed;
    status_.phase = Phase::kStarting;
    run_start_ = Clock::now();
    ever_ran_ = true;
    runner_ = std::thread([this, run] { RunOnce(run); });
    return true;
}


CrashLab::Status CrashLab::GetStatus() const {
    std::lock_guard<std::mutex> lock(mu_);
    return status_;
}


void CrashLab::Log(const std::string& line) {
    double ms = std::chrono::duration<double, std::milli>(Clock::now() - run_start_).count();
    char stamp[32];
    std::snprintf(stamp, sizeof(stamp), "[%7.1f ms] ", ms);
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (status_.log.size() < 500) status_.log.push_back(stamp + line);
    }
    if (events_ != nullptr) events_->Publish(EventType::kCrashLab, 0, 0, line);
}


void CrashLab::RunOnce(int run) {
    auto set_phase = [&](Phase p) {
        std::lock_guard<std::mutex> lock(mu_);
        status_.phase = p;
    };
    try {
        // 1) Start the worker and wait until it has committed something.
        Log("run " + std::to_string(run) + ": starting a worker process (4 sessions doing bank transfers)");
        // A fresh lab database for every run. Reusing it would let its log
        // grow with every run (it is never truncated), and the data has no
        // value between runs.
        for (const char* ext : {".db", ".wal", ".master", ".master.tmp"}) {
            std::remove((options_.db_prefix + ext).c_str());
        }
        Child work = Spawn(options_.worker_path, "work", options_.db_prefix);
        std::int64_t committed = 0;
        bool ready = false, eof = false;
        auto deadline = Clock::now() + std::chrono::seconds(20);
        while (!eof && committed == 0 && Clock::now() < deadline) {
            for (const std::string& l : ReadLines(&work, 100, &eof)) {
                if (l == "ready") {
                    ready = true;
                    set_phase(Phase::kRunning);
                    Log("worker pid " + std::to_string(work.pid) + " is running transfers");
                } else if (!ValueOf(l, "committed").empty()) {
                    committed = std::stoll(ValueOf(l, "committed"));
                } else {
                    Log("worker: " + l);
                }
            }
        }
        if (!ready || committed == 0) {
            ::kill(work.pid, SIGKILL);
            Reap(&work);
            throw std::runtime_error("the worker did not start working");
        }

        // 2) Let it run a random while, then kill it without warning.
        std::mt19937 r(std::random_device{}());
        auto span = options_.max_delay - options_.min_delay;
        auto delay = options_.min_delay + std::chrono::milliseconds(r() % static_cast<unsigned>(span.count() + 1));
        auto kill_at = Clock::now() + delay;
        auto started = Clock::now();
        while (Clock::now() < kill_at && !eof) {
            int wait = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(kill_at - Clock::now()).count());
            for (const std::string& l : ReadLines(&work, std::max(1, wait), &eof)) {
                if (!ValueOf(l, "committed").empty()) committed = std::stoll(ValueOf(l, "committed"));
            }
        }
        ::kill(work.pid, SIGKILL);
        int status = Reap(&work);
        double ran = std::chrono::duration<double, std::milli>(Clock::now() - started).count();
        {
            std::lock_guard<std::mutex> lock(mu_);
            status_.committed_before_kill = committed;
            status_.ran_ms = ran;
        }
        Log("SIGKILL sent (" + std::string(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL ? "killed" : "exited") +
            "); last report: " + std::to_string(committed) + " transfers committed");

        // 3) Recover and verify, in a fresh process.
        set_phase(Phase::kRecovering);
        Log("starting recovery: opening the database runs analysis, redo and undo");
        Child rec = Spawn(options_.worker_path, "recover", options_.db_prefix);
        bool rec_eof = false;
        std::string verdict;
        auto rec_deadline = Clock::now() + std::chrono::seconds(60);
        while (!rec_eof && Clock::now() < rec_deadline) {
            for (const std::string& l : ReadLines(&rec, 200, &rec_eof)) {
                {
                    std::lock_guard<std::mutex> lock(mu_);
                    auto num = [&](const char* key) { return std::stoll(ValueOf(l, key)); };
                    if (!ValueOf(l, "recovery_ms").empty()) status_.recovery_ms = std::stod(ValueOf(l, "recovery_ms"));
                    if (!ValueOf(l, "losers").empty()) status_.losers = num("losers");
                    if (!ValueOf(l, "undo_logical").empty()) status_.undo_logical = num("undo_logical");
                    if (!ValueOf(l, "undo_physical").empty()) status_.undo_physical = num("undo_physical");
                    if (!ValueOf(l, "torn_tail").empty()) status_.torn_tail = ValueOf(l, "torn_tail") == "yes";
                    if (!ValueOf(l, "total").empty()) status_.total = num("total");
                    if (!ValueOf(l, "verdict").empty()) verdict = ValueOf(l, "verdict");
                }
                // Recovery's own log lines go to the run's log (Log locks mu_ itself).
                if (!ValueOf(l, "log").empty()) Log("recovery: " + ValueOf(l, "log"));
            }
        }
        if (!rec_eof) {
            ::kill(rec.pid, SIGKILL);
        }
        int rec_status = Reap(&rec);
        bool ok = verdict == "ok" && WIFEXITED(rec_status) && WEXITSTATUS(rec_status) == 0;
        Status s = GetStatus();
        char summary[256];
        std::snprintf(summary, sizeof(summary),
                      "recovery took %.1f ms: %lld loser transaction(s) rolled back (%lld logical, %lld physical undo "
                      "steps)%s",
                      s.recovery_ms, static_cast<long long>(s.losers), static_cast<long long>(s.undo_logical),
                      static_cast<long long>(s.undo_physical), s.torn_tail ? ", torn log tail cut off" : "");
        Log(summary);
        Log(ok ? "verified: total = " + std::to_string(s.total) + " (exact), table and index consistent"
               : "VERIFICATION FAILED: " + verdict + " (total " + std::to_string(s.total) + ")");
        std::lock_guard<std::mutex> lock(mu_);
        status_.verified = ok;
        status_.phase = ok ? Phase::kDone : Phase::kFailed;
        if (ok) {
            ++status_.runs_verified;
        } else {
            ++status_.runs_failed;
        }
        last_end_ = Clock::now();
    } catch (const std::exception& e) {
        Log(std::string("crash lab error: ") + e.what());
        std::lock_guard<std::mutex> lock(mu_);
        status_.phase = Phase::kFailed;
        ++status_.runs_failed;
        last_end_ = Clock::now();
    }
}

}  // namespace server
}  // namespace minidb
