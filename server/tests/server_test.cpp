// The HTTP API end to end (M7): a real server on a free local port, talked
// to with cpp-httplib's client.

#include <gtest/gtest.h>
#include <httplib.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <set>
#include <thread>

#include "crash_workload.h"
#include "minidb/database.h"
#include "minidb/sql/session.h"
#include "minidb_server/api.h"
#include "minidb_server/checkpointer.h"
#include "minidb_server/crash_lab.h"
#include "minidb_server/json.h"
#include "minidb_server/load_test.h"
#include "minidb_server/seed.h"
#include "minidb_server/visitors.h"

namespace minidb {
namespace server {
namespace {

bool Has(const std::string& body, const std::string& part) { return body.find(part) != std::string::npos; }

// The value of a "key":"value" string field in a JSON body (enough for tests).
std::string Field(const std::string& body, const std::string& key) {
    std::string k = "\"" + key + "\":\"";
    std::size_t p = body.find(k);
    if (p == std::string::npos) return "";
    p += k.size();
    return body.substr(p, body.find('"', p) - p);
}


class ServerTest : public ::testing::Test {
protected:
    void SetUp() override {
        prefix_ = "server_test_" + std::to_string(::getpid()) + "_" +
                  ::testing::UnitTest::GetInstance()->current_test_info()->name();
        crashtest::RemoveDatabaseFiles(prefix_);
        crashtest::RemoveDatabaseFiles(prefix_ + "_lab");
        db_ = std::make_unique<Database>(prefix_);
        SeedSharedData(db_.get(), 300, 1000);
        VisitorLimits limits;
        limits.sweep_interval = std::chrono::seconds(0);   // tests call Sweep() themselves
        limits.burst = 30;
        visitors_ = std::make_unique<VisitorManager>(db_.get(), limits);
        CrashLabOptions lab;
        lab.worker_path = MINIDB_CRASHLAB_BIN;
        lab.db_prefix = prefix_ + "_lab";
        lab.cooldown = std::chrono::seconds(2);
        lab_ = std::make_unique<CrashLab>(lab, db_->Events());
        ApiOptions api;
        api.max_event_streams = 2;
        api.event_interval = std::chrono::milliseconds(50);
        LoadTestOptions lt;
        lt.duration = std::chrono::milliseconds(1000);
        lt.cooldown = std::chrono::seconds(1);
        lt.max_inserts = 50;
        load_test_ = std::make_unique<LoadTest>(db_.get(), lt);
        api_ = std::make_unique<ApiServer>(db_.get(), visitors_.get(), lab_.get(), load_test_.get(), api);
        port_ = api_->Bind("127.0.0.1", 0);
        ASSERT_GT(port_, 0);
        serve_ = std::thread([this] { api_->Serve(); });
    }
    void TearDown() override {
        api_->Stop();
        serve_.join();
        lab_.reset();
        api_.reset();
        load_test_.reset();
        visitors_.reset();
        db_.reset();
        crashtest::RemoveDatabaseFiles(prefix_);
        crashtest::RemoveDatabaseFiles(prefix_ + "_lab");
    }

    httplib::Client Client() {
        httplib::Client c("127.0.0.1", port_);
        c.set_read_timeout(30, 0);
        return c;
    }
    std::string NewToken() {
        auto r = Client().Post("/api/session");
        EXPECT_TRUE(r);
        EXPECT_EQ(r->status, 201);
        return Field(r->body, "token");
    }
    httplib::Result Query(const std::string& token, const std::string& sql) {
        return Client().Post("/api/query", {{"X-Visitor-Token", token}}, sql, "text/plain");
    }

    std::string prefix_;
    std::unique_ptr<Database> db_;
    std::unique_ptr<VisitorManager> visitors_;
    std::unique_ptr<CrashLab> lab_;
    std::unique_ptr<LoadTest> load_test_;
    std::unique_ptr<ApiServer> api_;
    std::thread serve_;
    int port_ = 0;
};


TEST(JsonWriterTest, ProducesValidEscapedJson) {
    JsonWriter w;
    w.BeginObject();
    w.Key("s"); w.String("a\"b\\c\nd\x01");
    w.Key("bad"); w.String(std::string("x\xff" "y", 3));       // invalid UTF-8 byte
    w.Key("ok"); w.String("\xc3\xa9");                         // valid: é
    w.Key("n"); w.Int(-5);
    w.Key("big"); w.Val(Value::Integer(9007199254740993LL));    // > 2^53: as a string
    w.Key("arr"); w.BeginArray(); w.Null(); w.Bool(true); w.Val(Value::Varchar("v")); w.EndArray();
    w.EndObject();
    EXPECT_EQ(w.Str(), "{\"s\":\"a\\\"b\\\\c\\nd\\u0001\",\"bad\":\"x\xEF\xBF\xBDy\",\"ok\":\"\xc3\xa9\","
                       "\"n\":-5,\"big\":\"9007199254740993\",\"arr\":[null,true,\"v\"]}");
}


// The first start seeds for a while; a crash in the middle must not leave
// half the data for good. A second call redoes an incomplete seed and
// leaves a complete one alone.
TEST(SeedTest, AnInterruptedSeedIsRedone) {
    std::string prefix = "seed_test_" + std::to_string(::getpid());
    crashtest::RemoveDatabaseFiles(prefix);
    {
        Database db(prefix);
        sql::Session s(&db);
        // What a crash after the first CREATE and a few rows leaves behind.
        ASSERT_TRUE(s.Execute("CREATE TABLE users (id INTEGER NOT NULL, name VARCHAR(20) NOT NULL, "
                              "city VARCHAR(12), age INTEGER)").ok);
        ASSERT_TRUE(s.Execute("INSERT INTO users VALUES (1, 'half', NULL, NULL)").ok);
        EXPECT_TRUE(SeedSharedData(&db, 50, 100));
        EXPECT_EQ(s.Execute("SELECT COUNT(*) FROM users").rows[0][0].integer, 50);
        EXPECT_EQ(s.Execute("SELECT COUNT(*) FROM orders").rows[0][0].integer, 100);
        EXPECT_FALSE(SeedSharedData(&db, 50, 100));   // complete: left alone
        EXPECT_EQ(s.Execute("SELECT COUNT(*) FROM users").rows[0][0].integer, 50);
    }
    crashtest::RemoveDatabaseFiles(prefix);
}


TEST_F(ServerTest, HealthSessionsAndQueries) {
    auto h = Client().Get("/api/health");
    ASSERT_TRUE(h);
    EXPECT_EQ(h->status, 200);
    EXPECT_TRUE(Has(h->body, "\"status\":\"ok\""));
    EXPECT_EQ(h->get_header_value("Access-Control-Allow-Origin"), "*");

    std::string token = NewToken();
    EXPECT_EQ(token.size(), 32u);
    auto r = Query(token, "SELECT COUNT(*) FROM users");
    ASSERT_TRUE(r);
    EXPECT_EQ(r->status, 200);
    EXPECT_TRUE(Has(r->body, "\"ok\":true")) << r->body;
    EXPECT_TRUE(Has(r->body, "\"rows\":[[300]]")) << r->body;

    auto bad = Query(token, "SELECT * FROM users WHERE");
    EXPECT_TRUE(Has(bad->body, "\"ok\":false"));
    EXPECT_TRUE(Has(bad->body, "\"line\":1,\"column\":26")) << bad->body;

    EXPECT_EQ(Query("not-a-token", "SELECT 1 FROM users")->status, 401);
    EXPECT_EQ(Query(token, "   ")->status, 400);
    EXPECT_EQ(Client().Get("/api/nope")->status, 404);
}


TEST_F(ServerTest, VisitorsAreIsolatedOverHttp) {
    std::string a = NewToken(), b = NewToken();
    EXPECT_TRUE(Has(Query(a, "CREATE TABLE notes (id INTEGER NOT NULL, body VARCHAR(20))")->body, "\"ok\":true"));
    EXPECT_TRUE(Has(Query(a, "INSERT INTO notes VALUES (1, 'hi')")->body, "\"ok\":true"));
    EXPECT_TRUE(Has(Query(b, "SELECT * FROM notes")->body, "no table 'notes'"));
    EXPECT_TRUE(Has(Query(a, "DELETE FROM users")->body, "shared and read-only"));
    auto ta = Client().Get("/api/tables", {{"X-Visitor-Token", a}});
    auto tb = Client().Get("/api/tables", {{"X-Visitor-Token", b}});
    EXPECT_TRUE(Has(ta->body, "\"name\":\"notes\",\"shared\":false")) << ta->body;
    EXPECT_FALSE(Has(tb->body, "notes"));
    EXPECT_FALSE(Has(ta->body, "v_"));   // no internal names
    // A transaction spans requests.
    Query(a, "BEGIN");
    auto in = Query(a, "INSERT INTO notes VALUES (2, 'x')");
    EXPECT_TRUE(Has(in->body, "\"in_transaction\":true"));
    Query(a, "ROLLBACK");
    EXPECT_TRUE(Has(Query(a, "SELECT COUNT(*) FROM notes")->body, "\"rows\":[[1]]"));
}


TEST_F(ServerTest, LimitsBodySizeAndRate) {
    std::string token = NewToken();
    auto big = Query(token, "SELECT * FROM users WHERE name = '" + std::string(20000, 'x') + "'");
    ASSERT_TRUE(big);
    EXPECT_EQ(big->status, 413);
    int limited = 0;
    for (int i = 0; i < 60; ++i) limited += Query(token, "SELECT COUNT(*) FROM products")->status == 429;
    EXPECT_GT(limited, 0);   // burst 30, 10 per second
}


// Behind a proxy the client's address is the LAST X-Forwarded-For entry
// (the one the proxy appended): a client inventing earlier entries must not
// escape the per-address session limit.
TEST_F(ServerTest, ForwardedForCannotBeSpoofed) {
    ApiOptions o;
    o.trust_forwarded_for = true;
    ApiServer proxied(db_.get(), visitors_.get(), lab_.get(), nullptr, o);
    int port = proxied.Bind("127.0.0.1", 0);
    ASSERT_GT(port, 0);
    std::thread serve([&] { proxied.Serve(); });
    httplib::Client c("127.0.0.1", port);
    int created = 0;
    for (int i = 0; i < 15; ++i) {
        std::string spoof = "10.9." + std::to_string(i) + ".1, 203.0.113.7";   // client part varies
        auto r = c.Post("/api/session", {{"X-Forwarded-For", spoof}}, "", "text/plain");
        ASSERT_TRUE(r);
        created += r->status == 201;
    }
    EXPECT_EQ(created, 10);   // all counted against 203.0.113.7
    // A different real client is not affected.
    EXPECT_EQ(c.Post("/api/session", {{"X-Forwarded-For", "198.51.100.2"}}, "", "text/plain")->status, 201);
    proxied.Stop();
    serve.join();
}


// A query event carries the statement's first word, uppercased and capped:
// a visitor must not be able to put large text into everyone's event stream.
TEST_F(ServerTest, QueryEventsCarryAShortStatementKind) {
    std::string token = NewToken();
    Query(token, "select COUNT(*) FROM users");
    Query(token, std::string(5000, 'x'));   // a syntax error, one huge "word"
    std::vector<Event> events = db_->Events()->Since(0, EventLog::kCapacity);
    std::vector<std::string> kinds;
    for (const Event& e : events) {
        if (e.type == EventType::kQuery) kinds.push_back(e.detail);
    }
    ASSERT_EQ(kinds.size(), 2u);
    EXPECT_EQ(kinds[0], "SELECT");
    EXPECT_EQ(kinds[1], std::string(16, 'X'));
}


TEST_F(ServerTest, IntrospectionEndpoints) {
    std::string token = NewToken();
    // 17-byte keys: 162 per leaf, so 300 keys are a root and 2 leaves.
    auto tree = Client().Get("/api/tree?index=users_id&max_nodes=2");
    ASSERT_EQ(tree->status, 200);
    EXPECT_TRUE(Has(tree->body, "\"kind\":\"internal\"") || Has(tree->body, "\"kind\":\"leaf\""));
    EXPECT_TRUE(Has(tree->body, "\"truncated\":true"));   // 3 nodes, at most 2 shown
    EXPECT_EQ(Client().Get("/api/tree?index=nope")->status, 404);
    // Bad numbers are the client's mistake (400), not a server error.
    EXPECT_EQ(Client().Get("/api/tree?index=users_id&max_nodes=abc")->status, 400);
    EXPECT_EQ(Client().Get("/api/tree?index=users_id&max_nodes=-1")->status, 400);
    EXPECT_EQ(Client().Get("/api/wal?limit=12abc")->status, 400);
    EXPECT_EQ(Client().Get("/api/events?since=x")->status, 400);
    Query(token, "CREATE TABLE mine (k INTEGER)");
    Query(token, "CREATE INDEX mine_k ON mine (k)");
    Query(token, "INSERT INTO mine VALUES (7)");
    EXPECT_EQ(Client().Get("/api/tree?index=mine_k")->status, 404);   // not without the token
    auto own = Client().Get("/api/tree?index=mine_k", {{"X-Visitor-Token", token}});
    EXPECT_EQ(own->status, 200);
    EXPECT_TRUE(Has(own->body, "\"keys\":[\"7\"]")) << own->body;

    auto pool = Client().Get("/api/bufferpool");
    EXPECT_TRUE(Has(pool->body, "\"frames_total\":1024"));
    EXPECT_TRUE(Has(pool->body, "\"leaf\"") || Has(pool->body, "\"heap\""));
    auto wal = Client().Get("/api/wal?limit=5");
    EXPECT_TRUE(Has(wal->body, "\"records\":[{")) << wal->body;
    auto m = Client().Get("/api/metrics");
    EXPECT_TRUE(Has(m->body, "\"pool\":{\"frames\":1024"));
    EXPECT_TRUE(Has(m->body, "\"commit\":"));
}


TEST_F(ServerTest, EventStreamDeliversBatchesAndReleasesItsSlot) {
    std::string token = NewToken();
    // Watches `path` until a commit event arrives (or 20 queries later).
    auto watch = [&](const std::string& path, std::string* received) {
        std::atomic<bool> got_commit{false};
        std::atomic<bool> give_up{false};
        std::thread viewer([&] {
            httplib::Client c("127.0.0.1", port_);
            c.Get(path, [&](const char* data, std::size_t len) {
                if (give_up) return false;   // a tick arrives every 250 ms, so this is checked often
                received->append(data, len);
                // `"commit",` is a commit EVENT ([seq, time, "commit", txn, ...]);
                // the counters in every tick contain `"commit":` even when no
                // event is delivered.
                if (Has(*received, "\"commit\",")) got_commit = true;
                return !got_commit;   // false = disconnect
            });
        });
        // Make something happen while the viewer watches.
        for (int i = 0; i < 20 && !got_commit; ++i) {
            Query(token, "SELECT COUNT(*) FROM orders");
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        give_up = true;   // no commit event after 20 commits: the stream is broken
        viewer.join();
        return got_commit.load();
    };
    std::string received;
    EXPECT_TRUE(watch("/api/events", &received));
    EXPECT_TRUE(Has(received, "event: tick"));
    EXPECT_TRUE(Has(received, "\"metrics\":"));
    // A `since` from a previous run of the server (far beyond the newest
    // event) must not silence the stream.
    std::string resumed;
    EXPECT_TRUE(watch("/api/events?since=999999999999", &resumed));
    // The stream slots are given back after the viewers disconnected.
    for (int i = 0; i < 50 && api_->OpenEventStreams() > 0; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    EXPECT_EQ(api_->OpenEventStreams(), 0);
}


TEST_F(ServerTest, IdleVisitorsAreSweptAndTheirTablesDropped) {
    VisitorLimits limits;
    limits.sweep_interval = std::chrono::seconds(0);
    limits.idle_timeout = std::chrono::seconds(1);
    limits.txn_idle_timeout = std::chrono::seconds(1);
    VisitorManager vm(db_.get(), limits);
    std::string error;
    std::string token = *vm.Create("1.2.3.4", &error);
    std::shared_ptr<Visitor> v = vm.Find(token);
    ASSERT_TRUE(v->session->Execute("CREATE TABLE tmp (x INTEGER)").ok);
    ASSERT_TRUE(v->session->Execute("BEGIN").ok);
    std::string prefix = v->prefix;
    v.reset();
    std::this_thread::sleep_for(std::chrono::milliseconds(1200));
    vm.Sweep();
    EXPECT_EQ(vm.Find(token), nullptr);
    EXPECT_EQ(db_->Catalog()->GetTable(prefix + "tmp"), nullptr);
    // Per-address session limit.
    for (int i = 0; i < 10; ++i) ASSERT_TRUE(vm.Create("5.6.7.8", &error).has_value());   // the limit: 10 a minute
    EXPECT_FALSE(vm.Create("5.6.7.8", &error).has_value());
    EXPECT_EQ(error, "too many new sessions from your address; try again in a minute");
    // Visitors never share a namespace.
    std::set<std::string> prefixes;
    for (int i = 0; i < 50; ++i) {
        std::string t = *vm.Create("10.0.0." + std::to_string(i), &error);
        prefixes.insert(vm.Find(t)->prefix);
    }
    EXPECT_EQ(prefixes.size(), 50u);
}


// The per-address limiter forgets addresses once their window has passed,
// so a long-running server does not keep one entry per address ever seen.
TEST_F(ServerTest, RateLimiterForgetsOldAddresses) {
    VisitorLimits limits;
    limits.sweep_interval = std::chrono::seconds(0);
    limits.session_rate_window = std::chrono::seconds(1);
    VisitorManager vm(db_.get(), limits);
    std::string error;
    for (int i = 0; i < 20; ++i) ASSERT_TRUE(vm.Create("10.1.0." + std::to_string(i), &error).has_value());
    EXPECT_EQ(vm.TrackedAddresses(), 20u);
    vm.Sweep();
    EXPECT_EQ(vm.TrackedAddresses(), 20u);   // still inside the window
    std::this_thread::sleep_for(std::chrono::milliseconds(1100));
    vm.Sweep();
    EXPECT_EQ(vm.TrackedAddresses(), 0u);
}


// A POST without a body and without a Content-Length header (what
// `curl -X POST` sends) must be answered at once, not after the read timeout.
TEST_F(ServerTest, BodylessPostsAnswerAtOnce) {
    for (const char* path : {"/api/session", "/api/loadtest", "/api/crashlab/run"}) {
        int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        ASSERT_GE(fd, 0);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(static_cast<std::uint16_t>(port_));
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        ASSERT_EQ(::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)), 0);
        std::string req = std::string("POST ") + path + " HTTP/1.1\r\nHost: localhost\r\n\r\n";
        ASSERT_EQ(::send(fd, req.data(), req.size(), 0), static_cast<ssize_t>(req.size()));
        timeval tv{3, 0};   // give up after 3 s (the bug made it 10 s)
        ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        auto start = std::chrono::steady_clock::now();
        char buf[512];
        ssize_t n = ::recv(fd, buf, sizeof(buf) - 1, 0);
        double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        ::close(fd);
        ASSERT_GT(n, 0) << path << ": no answer within 3 s";
        buf[n] = '\0';
        EXPECT_LT(secs, 2.0) << path;
        // /api/session creates one (201); the others need a token (401).
        EXPECT_TRUE(Has(buf, "HTTP/1.1 201") || Has(buf, "HTTP/1.1 401")) << path << ": " << buf;
    }
}


// The server's background checkpointer keeps the log short: it checkpoints
// once enough log has been written, and each quiet checkpoint truncates.
TEST(CheckpointerTest, CheckpointsTruncateTheLogWhileTheServerRuns) {
    std::string prefix = "checkpointer_test_" + std::to_string(::getpid());
    crashtest::RemoveDatabaseFiles(prefix);
    {
        Database db(prefix);
        sql::Session s(&db);
        ASSERT_TRUE(s.Execute("CREATE TABLE t (id INTEGER NOT NULL, pad VARCHAR(100))").ok);
        ASSERT_TRUE(s.Execute("CREATE UNIQUE INDEX t_id ON t (id)").ok);
        Checkpointer cp(&db, 64 * 1024, std::chrono::milliseconds(50));
        std::uint64_t peak = 0;
        for (int i = 0; i < 400; ++i) {
            ASSERT_TRUE(s.Execute("INSERT INTO t VALUES (" + std::to_string(i) + ", '" + std::string(90, 'p') + "')").ok);
            struct stat st {};
            ::stat((prefix + ".wal").c_str(), &st);
            peak = std::max<std::uint64_t>(peak, static_cast<std::uint64_t>(st.st_size));
            if (i % 50 == 0) std::this_thread::sleep_for(std::chrono::milliseconds(60));
        }
        EXPECT_GT(cp.Checkpoints(), 0u);
        EXPECT_GT(db.Log()->Truncations(), 1u);
        // 400 logged inserts write well over a megabyte; the file never got near it.
        EXPECT_GT(db.Log()->BytesAppended(), 1'000'000u);
        EXPECT_LT(peak, 1'000'000u) << "peak log file size";
        EXPECT_EQ(s.Execute("SELECT COUNT(*) FROM t").rows[0][0].integer, 400);
    }
    crashtest::RemoveDatabaseFiles(prefix);
}


// The search path of the tree view: root to leaf, found or not, prefixes of
// composite keys, bad keys refused.
TEST_F(ServerTest, TreeSearchPath) {
    auto r = Client().Get("/api/tree/path?index=users_id&key=42");
    ASSERT_EQ(r->status, 200) << r->body;
    EXPECT_TRUE(Has(r->body, "\"found\":true")) << r->body;
    EXPECT_TRUE(Has(r->body, "\"key\":\"42\""));
    auto tree = Client().Get("/api/tree?index=users_id&max_nodes=1")->body;   // the root first
    std::string root = tree.substr(tree.find("\"page\":") + 7);
    root = root.substr(0, root.find(','));
    EXPECT_TRUE(Has(r->body, "\"pages\":[" + root + ",")) << r->body << " root " << root;
    EXPECT_TRUE(Has(Client().Get("/api/tree/path?index=users_id&key=999999")->body, "\"found\":false"));
    EXPECT_TRUE(Has(Client().Get("/api/tree/path?index=users_city_age&key=pune")->body, "\"found\":true"));
    EXPECT_TRUE(Has(Client().Get("/api/tree/path?index=users_city_age&key=pune,%2030")->body, "\"key\":\"(pune, 30)\""));
    EXPECT_EQ(Client().Get("/api/tree/path?index=users_id&key=abc")->status, 400);
    EXPECT_EQ(Client().Get("/api/tree/path?index=users_id&key=1,2")->status, 400);
    EXPECT_EQ(Client().Get("/api/tree/path?index=users_id&key=")->status, 400);
    EXPECT_EQ(Client().Get("/api/tree/path?index=nope&key=1")->status, 404);
}


// A load test runs in the server's engine, records windows of throughput and
// latency, and leaves nothing visible to visitors.
TEST_F(ServerTest, LoadTestRunsMeasuresAndCoolsDown) {
    std::string token = NewToken();
    auto post = [&](const std::string& path) {
        return Client().Post(path, {{"X-Visitor-Token", token}}, "", "text/plain");
    };
    EXPECT_EQ(post("/api/loadtest?workload=nope")->status, 400);
    EXPECT_EQ(Client().Post("/api/loadtest", "", "text/plain")->status, 401);
    ASSERT_EQ(post("/api/loadtest?workload=mixed")->status, 202);
    EXPECT_EQ(post("/api/loadtest?workload=read")->status, 409);   // one at a time
    load_test_->Wait();
    LoadTest::Status st = load_test_->GetStatus();
    EXPECT_EQ(st.phase, LoadTest::Phase::kDone) << st.error;
    EXPECT_GT(st.ops, 0);
    EXPECT_EQ(st.errors, 0);
    EXPECT_GT(st.writes, 0);
    EXPECT_LE(st.writes, 50);   // max_inserts
    EXPECT_EQ(st.series.size(), 4u);   // 1 s in 250 ms windows
    EXPECT_GT(st.p99_us, 0);
    EXPECT_GE(st.p99_us, st.p50_us);
    auto body = Client().Get("/api/loadtest")->body;
    EXPECT_TRUE(Has(body, "\"phase\":\"done\"")) << body;
    EXPECT_TRUE(Has(body, "\"series\":[[250.000,"));
    // Its private table is invisible to visitors.
    EXPECT_FALSE(Has(Client().Get("/api/tables", {{"X-Visitor-Token", token}})->body, "v_lt"));
    EXPECT_TRUE(Has(Query(token, "SELECT COUNT(*) FROM v_lt_items")->body, "no table"));
    EXPECT_EQ(post("/api/loadtest")->status, 409);   // cooling down
    std::this_thread::sleep_for(std::chrono::milliseconds(1100));
    ASSERT_EQ(post("/api/loadtest")->status, 202);
    load_test_->Wait();
    EXPECT_EQ(load_test_->GetStatus().workload, "read");
    EXPECT_EQ(load_test_->GetStatus().writes, 0);
}


// A real crash: the worker process is SIGKILLed, a fresh process recovers
// the lab database and verifies it.
TEST_F(ServerTest, CrashLabKillsRecoversAndVerifies) {
    std::string token = NewToken();
    auto start = Client().Post("/api/crashlab/run", {{"X-Visitor-Token", token}}, "", "text/plain");
    ASSERT_EQ(start->status, 202) << start->body;
    auto again = Client().Post("/api/crashlab/run", {{"X-Visitor-Token", token}}, "", "text/plain");
    EXPECT_EQ(again->status, 409);   // one at a time
    std::string body;
    for (int i = 0; i < 600; ++i) {
        body = Client().Get("/api/crashlab")->body;
        if (Has(body, "\"phase\":\"done\"") || Has(body, "\"phase\":\"failed\"")) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    EXPECT_TRUE(Has(body, "\"phase\":\"done\"")) << body;
    EXPECT_TRUE(Has(body, "\"verified\":true")) << body;
    EXPECT_TRUE(Has(body, "\"total\":20000")) << body;
    EXPECT_TRUE(Has(body, "SIGKILL sent (killed)")) << body;
    EXPECT_TRUE(Has(body, "recovery: ")) << body;   // recovery's own log lines
    EXPECT_FALSE(Has(body, "\"committed_before_kill\":0,")) << body;
    EXPECT_TRUE(Has(body, "worker: created 20 accounts")) << body;
    // Cooldown, then a second run works too, on a fresh database again
    // (reusing it would grow its log with every run).
    EXPECT_EQ(Client().Post("/api/crashlab/run", {{"X-Visitor-Token", token}}, "", "text/plain")->status, 409);
    std::this_thread::sleep_for(std::chrono::milliseconds(2100));
    ASSERT_EQ(Client().Post("/api/crashlab/run", {{"X-Visitor-Token", token}}, "", "text/plain")->status, 202);
    lab_->Wait();
    EXPECT_TRUE(lab_->GetStatus().verified);
    EXPECT_EQ(lab_->GetStatus().runs_verified, 2);
    bool fresh = false;
    for (const std::string& line : lab_->GetStatus().log) fresh = fresh || Has(line, "worker: created 20 accounts");
    EXPECT_TRUE(fresh);
}

}  // namespace
}  // namespace server
}  // namespace minidb
