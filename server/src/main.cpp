// minidb_server: the engine + HTTP API in one process (M7, ADR 0004).
//
//   ./build/minidb_server [--data DIR] [--host HOST] [--port N] [--origin URL] [--behind-proxy]
//
// Environment variables override the defaults the same way (for containers):
//   MINIDB_DATA_DIR, MINIDB_HOST, MINIDB_PORT, MINIDB_ALLOWED_ORIGIN, MINIDB_BEHIND_PROXY=1
//
// Startup: open the database (crash recovery runs), create the shared demo
// tables if they are missing, drop tables left by visitors of a previous run,
// then serve. SIGTERM / SIGINT: stop accepting requests, finish the running
// ones, close the database cleanly (checkpoint) and exit.

#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

#include "minidb/database.h"
#include "minidb_server/api.h"
#include "minidb_server/checkpointer.h"
#include "minidb_server/crash_lab.h"
#include "minidb_server/seed.h"
#include "minidb_server/visitors.h"

using namespace minidb;

namespace {

std::string Env(const char* name, const std::string& fallback) {
    const char* v = std::getenv(name);
    return v != nullptr && *v != '\0' ? v : fallback;
}

// Directory of this executable: the crash lab worker is installed next to it.
std::string SelfDir() {
    char buf[4096];
    ssize_t n = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n <= 0) return ".";
    std::string path(buf, static_cast<std::size_t>(n));
    return path.substr(0, path.rfind('/'));
}

}  // namespace


int Run(int argc, char** argv);

int main(int argc, char** argv) {
    // A failure while starting (a database that cannot be opened, a port in
    // use...) must say what happened instead of std::terminate's "terminate
    // called after throwing".
    try {
        return Run(argc, argv);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "miniDB: %s\n", e.what());
        return 1;
    }
}


int Run(int argc, char** argv) {
    std::string data = Env("MINIDB_DATA_DIR", "data");
    std::string host = Env("MINIDB_HOST", "0.0.0.0");
    int port = std::atoi(Env("MINIDB_PORT", "8080").c_str());
    server::ApiOptions api;
    api.allowed_origin = Env("MINIDB_ALLOWED_ORIGIN", "*");
    api.trust_forwarded_for = Env("MINIDB_BEHIND_PROXY", "0") == "1";
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : ""; };
        if (a == "--data") data = next();
        else if (a == "--host") host = next();
        else if (a == "--port") port = std::atoi(next().c_str());
        else if (a == "--origin") api.allowed_origin = next();
        else if (a == "--behind-proxy") api.trust_forwarded_for = true;
        else {
            std::fprintf(stderr, "usage: %s [--data DIR] [--host HOST] [--port N] [--origin URL] [--behind-proxy]\n", argv[0]);
            return 2;
        }
    }
    ::mkdir(data.c_str(), 0755);

    // Block SIGTERM / SIGINT in every thread; one thread waits for them with
    // sigwait, which is an ordinary function call (no async-signal-safety rules).
    sigset_t stop_signals;
    sigemptyset(&stop_signals);
    sigaddset(&stop_signals, SIGTERM);
    sigaddset(&stop_signals, SIGINT);
    pthread_sigmask(SIG_BLOCK, &stop_signals, nullptr);

    std::printf("miniDB: opening %s/minidb (recovery runs if needed)\n", data.c_str());
    Database db(data + "/minidb");
    const RecoveryStats& rs = db.LastRecovery();
    std::printf("miniDB: recovery %.1f ms, %llu loser(s)\n", rs.total_ms, static_cast<unsigned long long>(rs.losers));
    if (server::SeedSharedData(&db)) std::printf("miniDB: created the shared demo tables\n");

    // Periodic checkpoints keep the log short while the server runs (M9).
    server::Checkpointer checkpointer(&db);
    server::VisitorManager visitors(&db, server::VisitorLimits{});
    server::CrashLabOptions lab_options;
    lab_options.worker_path = SelfDir() + "/minidb_crashlab";
    lab_options.db_prefix = data + "/crashlab";
    server::CrashLab lab(lab_options, db.Events());
    server::LoadTest load_test(&db);
    server::ApiServer server(&db, &visitors, &lab, &load_test, api);
    if (server.Bind(host, port) < 0) {
        std::fprintf(stderr, "miniDB: cannot listen on %s:%d\n", host.c_str(), port);
        return 1;
    }
    std::atomic<bool> signalled{false};
    std::thread watcher([&] {
        int sig = 0;
        sigwait(&stop_signals, &sig);
        signalled = true;
        std::printf("miniDB: signal %d, shutting down\n", sig);
        server.Stop();
    });
    std::printf("miniDB: serving on http://%s:%d (dashboard origin %s)\n", host.c_str(), port,
                api.allowed_origin.c_str());
    std::fflush(stdout);
    server.Serve();   // returns after Stop()
    if (!signalled) ::kill(::getpid(), SIGTERM);   // Serve() ended on its own: wake the watcher
    watcher.join();
    lab.Wait();
    load_test.Wait();
    std::printf("miniDB: stopped; closing the database (checkpoint)\n");
    return 0;   // ~Database checkpoints
}
