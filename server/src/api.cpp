#include "minidb_server/api.h"

#include <httplib.h>

#include <cctype>
#include <deque>
#include <optional>
#include <thread>

#include "minidb/b_plus_tree.h"
#include "minidb/page_guard.h"
#include "minidb/slotted_page.h"
#include "minidb_server/json.h"

namespace minidb {
namespace server {

namespace {

void SendJson(httplib::Response& res, int status, const std::string& body) {
    res.status = status;
    res.set_content(body, "application/json");
}

void SendError(httplib::Response& res, int status, const std::string& message) {
    JsonWriter w;
    w.BeginObject();
    w.Key("error");
    w.String(message);
    w.EndObject();
    SendJson(res, status, w.Str());
}

// A non-negative integer query parameter. Absent -> `fallback`; anything
// that is not plain digits -> nullopt (the caller answers 400). std::stoul
// would accept "12abc" and throw on "abc", which became a 500.
std::optional<std::uint64_t> UintParam(const httplib::Request& req, const char* name, std::uint64_t fallback) {
    if (!req.has_param(name)) return fallback;
    const std::string v = req.get_param_value(name);
    if (v.empty() || v.size() > 19 || v.find_first_not_of("0123456789") != std::string::npos) return std::nullopt;
    return std::stoull(v);   // at most 19 digits: always fits in 64 bits
}

// Visitor table names are shown without their internal prefix.
std::string Display(const std::string& name, const std::string& prefix) {
    return (!prefix.empty() && name.rfind(prefix, 0) == 0) ? name.substr(prefix.size()) : name;
}

// What kind of page a frame holds, for the buffer pool view.
const char* PageKind(page_id_t page, std::int32_t type) {
    if (page == kInvalidPageId) return "empty";
    if (page == Catalog::kHeaderPage) return "db header";
    switch (type) {
        case BufferPoolManager::kPageTypeBusy: return "busy";   // being written right now
        case 1: return "leaf";
        case 2: return "internal";
        case kHeapPageType: return "heap";
        default: return "other";   // tree header pages, hash pages
    }
}

std::string RenderValues(const std::vector<Value>& values) {
    std::string out;
    for (std::size_t i = 0; i < values.size(); ++i) {
        if (i > 0) out += ", ";
        out += values[i].is_null ? "NULL" : values[i].type == TypeId::kInteger ? std::to_string(values[i].integer)
                                                                               : values[i].text;
    }
    return values.size() == 1 ? out : "(" + out + ")";
}

}  // namespace


ApiServer::ApiServer(Database* db, VisitorManager* visitors, CrashLab* crash_lab, LoadTest* load_test,
                     ApiOptions options)
    : db_(db), visitors_(visitors), crash_lab_(crash_lab), load_test_(load_test), options_(std::move(options)),
      http_(std::make_unique<httplib::Server>()) {
    int threads = options_.threads;
    http_->new_task_queue = [threads] { return new httplib::ThreadPool(static_cast<std::size_t>(threads)); };
    http_->set_payload_max_length(options_.max_body_bytes);   // larger bodies get 413
    http_->set_read_timeout(10, 0);
    http_->set_write_timeout(10, 0);
    Routes();
}


ApiServer::~ApiServer() { Stop(); }


int ApiServer::Bind(const std::string& host, int port) {
    if (port == 0) return http_->bind_to_any_port(host);
    return http_->bind_to_port(host, port) ? port : -1;
}


void ApiServer::Serve() { http_->listen_after_bind(); }


void ApiServer::Stop() {
    stopping_ = true;   // event streams end at their next tick
    http_->stop();
}


std::string ApiServer::ClientIp(const httplib::Request& req) const {
    if (options_.trust_forwarded_for && req.has_header("X-Forwarded-For")) {
        // "<what the client sent>, ..., <what our proxy appended>". Only the
        // LAST entry comes from the proxy we trust; everything before it is
        // whatever the client chose to send. Taking the first entry would let
        // anyone pick a new "address" per request and dodge per-IP limits.
        std::string f = req.get_header_value("X-Forwarded-For");
        std::size_t comma = f.rfind(',');
        std::string last = comma == std::string::npos ? f : f.substr(comma + 1);
        std::size_t b = last.find_first_not_of(' ');
        return b == std::string::npos ? req.remote_addr : last.substr(b);
    }
    return req.remote_addr;
}


std::shared_ptr<Visitor> ApiServer::Authorize(const httplib::Request& req, httplib::Response& res) {
    std::shared_ptr<Visitor> v = visitors_->Find(req.get_header_value("X-Visitor-Token"));
    if (v == nullptr) {
        SendError(res, 401, "unknown or expired session: create a new one with POST /api/session");
        return nullptr;
    }
    const VisitorLimits& l = visitors_->Limits();
    if (!v->TakeToken(l.requests_per_second, l.burst)) {
        SendError(res, 429, "too many requests: slow down");
        return nullptr;
    }
    v->Touch();
    return v;
}


IndexInfo* ApiServer::VisibleIndex(const httplib::Request& req, const std::string& name) const {
    // The visitor's own index of that name first, then a shared one. Other
    // visitors' indexes (and the load test's) are never visible.
    std::string prefix;
    if (std::shared_ptr<Visitor> v = visitors_->Find(req.get_header_value("X-Visitor-Token"))) prefix = v->prefix;
    IndexInfo* index = prefix.empty() ? nullptr : db_->Catalog()->GetIndex(prefix + name);
    if (index == nullptr && !VisitorManager::IsVisitorTable(name)) index = db_->Catalog()->GetIndex(name);
    if (index == nullptr || (VisitorManager::IsVisitorTable(index->name) && index->name.rfind(prefix, 0) != 0)) {
        return nullptr;
    }
    return index;
}


std::string ApiServer::MetricsJson() const {
    BufferPoolManager* bpm = db_->Bpm();
    LogManager* log = db_->Log();
    LockManager* locks = db_->Locks();
    EventLog* ev = db_->Events();
    JsonWriter w;
    w.BeginObject();
    w.Key("uptime_s");
    w.Double(std::chrono::duration<double>(std::chrono::steady_clock::now() - started_).count());
    w.Key("pool");
    w.BeginObject();
    w.Key("frames"); w.Uint(bpm->PoolSize());
    w.Key("hits"); w.Uint(bpm->Hits());
    w.Key("misses"); w.Uint(bpm->Misses());
    w.Key("evictions"); w.Uint(bpm->Evictions());
    w.Key("pages_written"); w.Uint(bpm->PagesWritten());
    w.Key("wal_forced_flushes"); w.Uint(bpm->WalForcedFlushes());
    w.EndObject();
    w.Key("log");
    w.BeginObject();
    w.Key("records"); w.Uint(log->NumRecords());
    w.Key("bytes"); w.Uint(log->BytesAppended());
    w.Key("fsyncs"); w.Uint(log->NumFsyncs());
    w.Key("durable_end"); w.Uint(log->DurableEnd());
    w.EndObject();
    w.Key("locks");
    w.BeginObject();
    w.Key("waits"); w.Uint(locks->NumWaits());
    w.Key("deadlocks"); w.Uint(locks->NumDeadlocks());
    w.Key("waiting_now"); w.Int(locks->NumWaiting());
    w.EndObject();
    w.Key("events");
    w.BeginObject();
    for (int t = 0; t < static_cast<int>(EventType::kCount); ++t) {
        w.Key(ToString(static_cast<EventType>(t)));
        w.Uint(ev->Count(static_cast<EventType>(t)));
    }
    w.EndObject();
    w.Key("visitors"); w.Uint(visitors_->Count());
    w.Key("event_streams"); w.Int(open_streams_.load());
    w.EndObject();
    return w.Str();
}


void ApiServer::Routes() {
    httplib::Server& s = *http_;

    // CORS on every response; preflight requests answered directly.
    std::string origin = options_.allowed_origin;
    s.set_post_routing_handler([origin](const httplib::Request&, httplib::Response& res) {
        res.set_header("Access-Control-Allow-Origin", origin);
        res.set_header("Access-Control-Allow-Headers", "X-Visitor-Token, Content-Type");
        res.set_header("Access-Control-Allow-Methods", "GET, POST, OPTIONS");
    });
    s.Options(".*", [](const httplib::Request&, httplib::Response& res) { res.status = 204; });
    s.set_exception_handler([](const httplib::Request&, httplib::Response& res, std::exception_ptr ep) {
        std::string what = "internal error";
        try {
            std::rethrow_exception(ep);
        } catch (const std::exception& e) {
            what = std::string("internal error: ") + e.what();
        } catch (...) {
        }
        SendError(res, 500, what);
    });
    s.set_error_handler([](const httplib::Request&, httplib::Response& res) {
        if (res.body.empty()) {
            SendError(res, res.status, res.status == 404   ? "no such endpoint"
                                       : res.status == 413 ? "request body too large (16 KB at most)"
                                                           : "request failed");
        }
    });

    s.Get("/api/health", [this](const httplib::Request&, httplib::Response& res) {
        JsonWriter w;
        w.BeginObject();
        w.Key("status"); w.String("ok");
        w.Key("visitors"); w.Uint(visitors_->Count());
        w.EndObject();
        SendJson(res, 200, w.Str());
    });

    // POSTs that take no body are registered with a ContentReader parameter:
    // httplib then calls the handler BEFORE reading a body, and we never read
    // one. Otherwise a POST without a Content-Length header (curl -X POST
    // sends none) makes httplib read "until the connection closes", which
    // only ends at the 10 s read timeout. HTTP/1.1 says such a request has no
    // body; browsers always send Content-Length: 0.
    s.Post("/api/session", [this](const httplib::Request& req, httplib::Response& res, const httplib::ContentReader&) {
        std::string error;
        std::optional<std::string> token = visitors_->Create(ClientIp(req), &error);
        if (!token) {
            SendError(res, 429, error);
            return;
        }
        const VisitorLimits& l = visitors_->Limits();
        JsonWriter w;
        w.BeginObject();
        w.Key("token"); w.String(*token);
        w.Key("limits");
        w.BeginObject();
        w.Key("max_tables"); w.Uint(l.max_tables);
        w.Key("max_rows_per_table"); w.Int(l.max_rows_per_table);
        w.Key("max_result_rows"); w.Uint(l.max_result_rows);
        w.Key("statement_timeout_ms"); w.Int(l.statement_timeout.count());
        w.Key("requests_per_second"); w.Double(l.requests_per_second);
        w.Key("idle_timeout_s"); w.Int(l.idle_timeout.count());
        w.EndObject();
        w.EndObject();
        SendJson(res, 201, w.Str());
    });

    s.Post("/api/query", [this](const httplib::Request& req, httplib::Response& res) {
        std::shared_ptr<Visitor> v = Authorize(req, res);
        if (!v) return;
        if (req.body.find_first_not_of(" \t\r\n") == std::string::npos) {
            SendError(res, 400, "the request body must be one SQL statement");
            return;
        }
        std::unique_lock<std::mutex> one_at_a_time(v->mu, std::try_to_lock);
        if (!one_at_a_time.owns_lock()) {
            SendError(res, 409, "another query of yours is still running");
            return;
        }
        if (!v->session) {
            SendError(res, 401, "session expired: create a new one");
            return;
        }
        sql::QueryResult r = v->session->Execute(req.body);
        // The event names the statement's first word ("SELECT"), at most 16
        // characters: it is the visitor's own text, and the ring buffer and
        // every viewer's stream carry it. An unbounded word would let one
        // visitor put 16 KB into each of the 4,096 events.
        std::string kind = req.body.substr(req.body.find_first_not_of(" \t\r\n"));
        kind = kind.substr(0, std::min<std::size_t>(16, kind.find_first_of(" \t\r\n;(")));
        for (char& c : kind) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        db_->Events()->Publish(EventType::kQuery, static_cast<std::int64_t>(r.elapsed_ms * 1000), r.ok ? 1 : 0, kind);

        JsonWriter w;
        w.BeginObject();
        w.Key("ok"); w.Bool(r.ok);
        if (!r.ok) {
            w.Key("error");
            w.BeginObject();
            w.Key("message"); w.String(r.error);
            if (r.error_line > 0) {
                w.Key("line"); w.Int(r.error_line);
                w.Key("column"); w.Int(r.error_column);
            }
            w.EndObject();
        }
        w.Key("message"); w.String(r.message);
        w.Key("columns");
        w.BeginArray();
        for (const std::string& c : r.columns) w.String(c);
        w.EndArray();
        w.Key("rows");
        w.BeginArray();
        for (const Row& row : r.rows) {
            w.BeginArray();
            for (const Value& val : row) w.Val(val);
            w.EndArray();
        }
        w.EndArray();
        w.Key("truncated"); w.Bool(r.truncated);
        w.Key("plan"); w.String(r.plan);
        w.Key("affected"); w.Int(r.affected);
        w.Key("elapsed_ms"); w.Double(r.elapsed_ms);
        w.Key("in_transaction"); w.Bool(v->session->InTransaction());
        w.EndObject();
        SendJson(res, 200, w.Str());
    });

    s.Get("/api/tables", [this](const httplib::Request& req, httplib::Response& res) {
        std::string prefix;
        if (req.has_header("X-Visitor-Token")) {
            if (std::shared_ptr<Visitor> v = visitors_->Find(req.get_header_value("X-Visitor-Token"))) prefix = v->prefix;
        }
        Catalog* cat = db_->Catalog();
        JsonWriter w;
        w.BeginObject();
        w.Key("tables");
        w.BeginArray();
        for (TableInfo* t : cat->Tables()) {
            bool own = !prefix.empty() && t->name.rfind(prefix, 0) == 0;
            if (VisitorManager::IsVisitorTable(t->name) && !own) continue;   // other visitors' tables
            w.BeginObject();
            w.Key("name"); w.String(Display(t->name, prefix));
            w.Key("shared"); w.Bool(!own);
            w.Key("rows"); w.Int(db_->Stats()->Get(t).rows);
            w.Key("columns");
            w.BeginArray();
            for (const Column& c : t->schema.Columns()) {
                w.BeginObject();
                w.Key("name"); w.String(c.name);
                w.Key("type"); w.String(c.TypeName());
                w.Key("nullable"); w.Bool(c.nullable);
                w.EndObject();
            }
            w.EndArray();
            w.Key("indexes");
            w.BeginArray();
            for (IndexInfo* i : cat->IndexesOf(t)) {
                w.BeginObject();
                w.Key("name"); w.String(Display(i->name, prefix));
                w.Key("columns"); w.String(i->ColumnList());
                w.Key("unique"); w.Bool(i->unique);
                w.EndObject();
            }
            w.EndArray();
            w.EndObject();
        }
        w.EndArray();
        w.EndObject();
        SendJson(res, 200, w.Str());
    });

    s.Get("/api/tree", [this](const httplib::Request& req, httplib::Response& res) {
        std::string name = req.get_param_value("index");
        std::optional<std::uint64_t> max_param = UintParam(req, "max_nodes", 200);
        if (!max_param) {
            SendError(res, 400, "max_nodes must be a non-negative integer");
            return;
        }
        std::size_t max_nodes = static_cast<std::size_t>(std::min<std::uint64_t>(1000, *max_param));
        IndexInfo* index = VisibleIndex(req, name);
        if (index == nullptr) {
            SendError(res, 404, "no index '" + name + "'");
            return;
        }
        BPlusTree* tree = index->tree.get();
        BufferPoolManager* bpm = db_->Bpm();
        // Breadth-first, one page latched at a time. Writers may change the
        // tree between two pages: the picture can be momentarily
        // inconsistent, which is fine for a display.
        JsonWriter w;
        w.BeginObject();
        w.Key("index"); w.String(name);
        w.Key("columns"); w.String(index->ColumnList());
        w.Key("key_size"); w.Int(tree->KeySize());
        w.Key("leaf_max"); w.Int(tree->LeafMaxSize());
        w.Key("internal_max"); w.Int(tree->InternalMaxSize());
        w.Key("nodes");
        w.BeginArray();
        std::deque<std::pair<page_id_t, int>> queue;
        page_id_t root = tree->RootPageId();
        if (root != kInvalidPageId) queue.push_back({root, 0});
        std::size_t emitted = 0;
        int height = 0;
        while (!queue.empty() && emitted < max_nodes) {
            auto [pid, level] = queue.front();
            queue.pop_front();
            height = std::max(height, level + 1);
            PageGuard g = FetchPageRead(bpm, pid);
            w.BeginObject();
            w.Key("page"); w.Int(pid);
            w.Key("level"); w.Int(level);
            if (GetNodeType(g.Data()) == NodeType::kLeaf) {
                const LeafNode* leaf = g.As<LeafNode>();
                w.Key("kind"); w.String("leaf");
                w.Key("keys");
                w.BeginArray();
                for (int i = 0; i < leaf->Size(); ++i) {
                    IndexKeyCodec::Decoded d = index->codec.Decode(leaf->KeyString(i));
                    w.String(RenderValues(d.values));
                }
                w.EndArray();
                w.Key("next"); w.Int(leaf->header.next_leaf);
            } else {
                const InternalNode* node = g.As<InternalNode>();
                w.Key("kind"); w.String("internal");
                w.Key("keys");
                w.BeginArray();
                for (int i = 1; i < node->Size(); ++i) {   // keys[0] is unused
                    w.String(RenderValues(index->codec.Decode(node->KeyString(i)).values));
                }
                w.EndArray();
                w.Key("children");
                w.BeginArray();
                for (int i = 0; i < node->Size(); ++i) {
                    w.Int(node->ChildAt(i));
                    queue.push_back({node->ChildAt(i), level + 1});
                }
                w.EndArray();
            }
            w.EndObject();
            ++emitted;
        }
        w.EndArray();
        w.Key("truncated"); w.Bool(!queue.empty());
        w.Key("height"); w.Int(tree->Height());
        w.EndObject();
        (void)height;
        SendJson(res, 200, w.Str());
    });

    s.Get("/api/bufferpool", [this](const httplib::Request&, httplib::Response& res) {
        BufferPoolManager* bpm = db_->Bpm();
        JsonWriter w;
        w.BeginObject();
        w.Key("frames_total"); w.Uint(bpm->PoolSize());
        w.Key("hits"); w.Uint(bpm->Hits());
        w.Key("misses"); w.Uint(bpm->Misses());
        w.Key("evictions"); w.Uint(bpm->Evictions());
        w.Key("frames");   // [frame, page, pin_count, dirty, kind]: compact, the pool has 1,024 frames
        w.BeginArray();
        for (const auto& f : bpm->Snapshot()) {
            w.BeginArray();
            w.Int(f.frame);
            w.Int(f.page_id);
            w.Int(f.pin_count);
            w.Bool(f.dirty);
            w.String(PageKind(f.page_id, f.page_type));
            w.EndArray();
        }
        w.EndArray();
        w.EndObject();
        SendJson(res, 200, w.Str());
    });

    s.Get("/api/wal", [this](const httplib::Request& req, httplib::Response& res) {
        std::optional<std::uint64_t> limit_param = UintParam(req, "limit", 50);
        if (!limit_param) {
            SendError(res, 400, "limit must be a non-negative integer");
            return;
        }
        std::size_t limit = static_cast<std::size_t>(std::min<std::uint64_t>(64, *limit_param));
        LogManager* log = db_->Log();
        std::vector<lsn_t> lsns = log->RecentLsns();
        if (lsns.size() > limit) lsns.erase(lsns.begin(), lsns.end() - static_cast<long>(limit));
        JsonWriter w;
        w.BeginObject();
        w.Key("durable_end"); w.Uint(log->DurableEnd());
        w.Key("records");
        w.BeginArray();
        for (lsn_t lsn : lsns) {
            if (std::optional<LogRecord> r = log->ReadRecord(lsn)) {
                w.BeginObject();
                w.Key("lsn"); w.Uint(lsn);
                w.Key("type"); w.String(ToString(r->type));
                w.Key("txn"); w.Uint(r->txn_id);
                w.Key("size"); w.Uint(r->size);
                w.Key("durable"); w.Bool(lsn < log->DurableEnd());
                w.Key("text"); w.String(r->Describe());
                w.EndObject();
            }
        }
        w.EndArray();
        w.EndObject();
        SendJson(res, 200, w.Str());
    });

    s.Get("/api/metrics", [this](const httplib::Request&, httplib::Response& res) { SendJson(res, 200, MetricsJson()); });

    s.Get("/api/events", [this](const httplib::Request& req, httplib::Response& res) {
        std::optional<std::uint64_t> since = UintParam(req, "since", db_->Events()->LastSeq());
        if (!since) {
            SendError(res, 400, "since must be a non-negative integer");
            return;
        }
        if (open_streams_.fetch_add(1) >= options_.max_event_streams) {
            open_streams_.fetch_sub(1);
            SendError(res, 503, "too many live viewers right now; try again later");
            return;
        }
        // A `since` beyond the newest event means the client remembers a
        // previous run of the server (numbering restarts at 1): start from now,
        // or it would receive nothing until this run caught up.
        auto cursor = std::make_shared<std::uint64_t>(std::min(*since, db_->Events()->LastSeq()));
        res.set_header("Cache-Control", "no-cache");
        res.set_chunked_content_provider(
            "text/event-stream",
            [this, cursor](std::size_t, httplib::DataSink& sink) {
                // One call = one tick: wait, then send everything new as one
                // batch (ADR 0005: at most 4 messages per second per viewer).
                std::this_thread::sleep_for(options_.event_interval);
                if (stopping_ || !sink.is_writable()) return false;
                std::uint64_t missed = 0;
                std::vector<Event> events = db_->Events()->Since(*cursor, 200, &missed);
                if (!events.empty()) *cursor = events.back().seq;
                JsonWriter w;
                w.BeginObject();
                w.Key("seq"); w.Uint(*cursor);
                w.Key("missed"); w.Uint(missed);
                w.Key("events");
                w.BeginArray();
                for (const Event& e : events) {
                    w.BeginArray();   // [seq, time_ms, type, a, b, detail]
                    w.Uint(e.seq);
                    w.Int(e.time_ms);
                    w.String(ToString(e.type));
                    w.Int(e.a);
                    w.Int(e.b);
                    w.String(e.detail);
                    w.EndArray();
                }
                w.EndArray();
                w.EndObject();
                std::string msg = "event: tick\ndata: {\"batch\":" + w.Str() + ",\"metrics\":" + MetricsJson() + "}\n\n";
                return sink.write(msg.data(), msg.size());
            },
            [this](bool) { open_streams_.fetch_sub(1); });   // the stream ended, however it ended
    });

    // The pages a lookup visits, for the tree view's search animation.
    // key = values of the index's first columns, comma-separated ("42" or
    // "pune,30"); fewer values than columns = the first key with that prefix.
    s.Get("/api/tree/path", [this](const httplib::Request& req, httplib::Response& res) {
        std::string name = req.get_param_value("index");
        IndexInfo* index = VisibleIndex(req, name);
        if (index == nullptr) {
            SendError(res, 404, "no index '" + name + "'");
            return;
        }
        std::vector<std::string> parts;
        std::string key = req.get_param_value("key");
        for (std::size_t from = 0;;) {
            std::size_t comma = key.find(',', from);
            parts.push_back(key.substr(from, comma == std::string::npos ? std::string::npos : comma - from));
            if (comma == std::string::npos) break;
            from = comma + 1;
        }
        if (key.empty() || parts.size() > index->columns.size()) {
            SendError(res, 400, "key must be 1 to " + std::to_string(index->columns.size()) +
                                    " comma-separated values for (" + index->ColumnList() + ")");
            return;
        }
        std::vector<Value> values;
        for (std::size_t i = 0; i < parts.size(); ++i) {
            const Column& col = index->table->schema.At(index->columns[i]);
            std::string v = parts[i];
            v.erase(0, v.find_first_not_of(' '));
            v.erase(v.find_last_not_of(' ') + 1);
            if (col.type == TypeId::kInteger) {
                bool neg = !v.empty() && v[0] == '-';
                std::string digits = neg ? v.substr(1) : v;
                if (digits.empty() || digits.size() > 18 || digits.find_first_not_of("0123456789") != std::string::npos) {
                    SendError(res, 400, "'" + v + "' is not an integer (column " + col.name + ")");
                    return;
                }
                values.push_back(Value::Integer(std::stoll(v)));
            } else {
                if (v.size() > col.length) {
                    SendError(res, 400, "'" + v + "' is longer than " + col.TypeName() + " (column " + col.name + ")");
                    return;
                }
                values.push_back(Value::Varchar(v));
            }
        }
        BPlusTree::SearchPathResult path = index->tree->SearchPath(index->codec.LowerBound(values));
        JsonWriter w;
        w.BeginObject();
        w.Key("index"); w.String(name);
        w.Key("key"); w.String(RenderValues(values));
        w.Key("pages");
        w.BeginArray();
        for (page_id_t p : path.pages) w.Int(p);
        w.EndArray();
        w.Key("leaf_index"); w.Int(path.leaf_index);
        // Found: the key at that position starts with the searched values.
        bool found = false;
        if (!path.pages.empty()) {
            PageGuard leaf = FetchPageRead(db_->Bpm(), path.pages.back());
            const LeafNode* node = leaf.As<LeafNode>();
            if (path.leaf_index < node->Size()) {
                std::vector<Value> at = index->codec.Decode(node->KeyString(path.leaf_index)).values;
                found = std::equal(values.begin(), values.end(), at.begin());
            }
        }
        w.Key("found"); w.Bool(found);
        w.EndObject();
        SendJson(res, 200, w.Str());
    });

    s.Post("/api/loadtest", [this](const httplib::Request& req, httplib::Response& res, const httplib::ContentReader&) {
        std::shared_ptr<Visitor> v = Authorize(req, res);
        if (!v) return;
        if (load_test_ == nullptr) {
            SendError(res, 503, "the load test is not available on this server");
            return;
        }
        std::string workload = req.has_param("workload") ? req.get_param_value("workload") : "read";
        if (!LoadTest::ValidWorkload(workload)) {
            SendError(res, 400, "workload must be 'read' or 'mixed'");
            return;
        }
        std::string reason;
        if (!load_test_->Start(workload, &reason)) {
            SendError(res, 409, reason);
            return;
        }
        JsonWriter w;
        w.BeginObject();
        w.Key("run"); w.Int(load_test_->GetStatus().run);
        w.EndObject();
        SendJson(res, 202, w.Str());
    });

    s.Get("/api/loadtest", [this](const httplib::Request&, httplib::Response& res) {
        if (load_test_ == nullptr) {
            SendError(res, 503, "the load test is not available on this server");
            return;
        }
        LoadTest::Status st = load_test_->GetStatus();
        JsonWriter w;
        w.BeginObject();
        w.Key("run"); w.Int(st.run);
        w.Key("phase"); w.String(LoadTest::ToString(st.phase));
        w.Key("workload"); w.String(st.workload);
        w.Key("threads"); w.Int(st.threads);
        w.Key("duration_ms"); w.Double(st.duration_ms);
        w.Key("series");   // [t_ms, ops_per_s, p50_us, p99_us, reads, writes] per window
        w.BeginArray();
        for (const LoadTest::Window& x : st.series) {
            w.BeginArray();
            w.Double(x.t_ms);
            w.Double(x.ops_per_s);
            w.Double(x.p50_us);
            w.Double(x.p99_us);
            w.Int(x.reads);
            w.Int(x.writes);
            w.EndArray();
        }
        w.EndArray();
        w.Key("ops"); w.Int(st.ops);
        w.Key("writes"); w.Int(st.writes);
        w.Key("errors"); w.Int(st.errors);
        w.Key("ops_per_s"); w.Double(st.ops_per_s);
        w.Key("p50_us"); w.Double(st.p50_us);
        w.Key("p99_us"); w.Double(st.p99_us);
        w.Key("max_us"); w.Double(st.max_us);
        w.Key("pool_hits"); w.Uint(st.pool_hits);
        w.Key("pool_misses"); w.Uint(st.pool_misses);
        w.Key("error"); w.String(st.error);
        w.EndObject();
        SendJson(res, 200, w.Str());
    });

    s.Post("/api/crashlab/run", [this](const httplib::Request& req, httplib::Response& res, const httplib::ContentReader&) {
        std::shared_ptr<Visitor> v = Authorize(req, res);
        if (!v) return;
        if (crash_lab_ == nullptr) {
            SendError(res, 503, "the crash lab is not available on this server");
            return;
        }
        std::string reason;
        if (!crash_lab_->Start(&reason)) {
            SendError(res, 409, reason);
            return;
        }
        JsonWriter w;
        w.BeginObject();
        w.Key("run"); w.Int(crash_lab_->GetStatus().run);
        w.EndObject();
        SendJson(res, 202, w.Str());
    });

    s.Get("/api/crashlab", [this](const httplib::Request&, httplib::Response& res) {
        if (crash_lab_ == nullptr) {
            SendError(res, 503, "the crash lab is not available on this server");
            return;
        }
        CrashLab::Status st = crash_lab_->GetStatus();
        JsonWriter w;
        w.BeginObject();
        w.Key("run"); w.Int(st.run);
        w.Key("phase"); w.String(CrashLab::ToString(st.phase));
        w.Key("committed_before_kill"); w.Int(st.committed_before_kill);
        w.Key("ran_ms"); w.Double(st.ran_ms);
        w.Key("recovery_ms"); w.Double(st.recovery_ms);
        w.Key("losers"); w.Int(st.losers);
        w.Key("undo_logical"); w.Int(st.undo_logical);
        w.Key("undo_physical"); w.Int(st.undo_physical);
        w.Key("torn_tail"); w.Bool(st.torn_tail);
        w.Key("total"); w.Int(st.total);
        w.Key("verified"); w.Bool(st.verified);
        w.Key("runs_verified"); w.Int(st.runs_verified);
        w.Key("runs_failed"); w.Int(st.runs_failed);
        w.Key("log");
        w.BeginArray();
        for (const std::string& l : st.log) w.String(l);
        w.EndArray();
        w.EndObject();
        SendJson(res, 200, w.Str());
    });
}

}  // namespace server
}  // namespace minidb
