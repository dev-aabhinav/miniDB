#include "minidb_server/visitors.h"

#include <cstdio>
#include <random>
#include <vector>

namespace minidb {
namespace server {

using Clock = std::chrono::steady_clock;

bool Visitor::TakeToken(double rate, double burst) {
    std::lock_guard<std::mutex> lock(state_mu_);
    Clock::time_point now = Clock::now();
    if (tokens_ < 0) {
        tokens_ = burst;
        last_refill_ = now;
    }
    // Refill for the time that passed, up to the bucket's capacity.
    double elapsed = std::chrono::duration<double>(now - last_refill_).count();
    tokens_ = std::min(burst, tokens_ + elapsed * rate);
    last_refill_ = now;
    if (tokens_ < 1.0) return false;
    tokens_ -= 1.0;
    return true;
}

void Visitor::Touch() {
    std::lock_guard<std::mutex> lock(state_mu_);
    last_seen_ = Clock::now();
}

Clock::time_point Visitor::LastSeen() const {
    std::lock_guard<std::mutex> lock(state_mu_);
    return last_seen_;
}


std::string VisitorManager::RandomHex(std::size_t bytes) {
    // std::random_device reads the OS's cryptographic source (/dev/urandom on
    // Linux): tokens must not be guessable.
    static thread_local std::random_device rd;
    std::string out;
    for (std::size_t i = 0; i < bytes; ++i) {
        char buf[3];
        std::snprintf(buf, sizeof(buf), "%02x", static_cast<unsigned>(rd() & 0xFF));
        out += buf;
    }
    return out;
}


VisitorManager::VisitorManager(Database* db, VisitorLimits limits) : db_(db), limits_(limits) {
    // Tables of visitors from a previous run cannot be reached any more.
    for (TableInfo* t : db_->Catalog()->Tables()) {
        if (IsVisitorTable(t->name)) db_->Catalog()->DropTable(t->name);
    }
    if (limits_.sweep_interval.count() > 0) {
        sweeper_ = std::thread([this] {
            std::unique_lock<std::mutex> lock(stop_mu_);
            while (!stop_cv_.wait_for(lock, limits_.sweep_interval, [this] { return stop_; })) {
                lock.unlock();
                try {
                    Sweep();
                } catch (const std::exception& e) {
                    std::fprintf(stderr, "visitor sweep failed: %s\n", e.what());
                }
                lock.lock();
            }
        });
    }
}


VisitorManager::~VisitorManager() {
    {
        std::lock_guard<std::mutex> lock(stop_mu_);
        stop_ = true;
    }
    stop_cv_.notify_all();
    if (sweeper_.joinable()) sweeper_.join();
}


std::optional<std::string> VisitorManager::Create(const std::string& client_ip, std::string* error) {
    std::lock_guard<std::mutex> lock(mu_);
    Clock::time_point now = Clock::now();
    auto& recent = created_by_ip_[client_ip];
    while (!recent.empty() && now - recent.front() > limits_.session_rate_window) recent.pop_front();
    if (static_cast<int>(recent.size()) >= limits_.sessions_per_ip_per_minute) {
        *error = "too many new sessions from your address; try again in a minute";
        return std::nullopt;
    }
    if (by_token_.size() >= limits_.max_visitors) {
        *error = "the demo is full right now; try again in a few minutes";
        return std::nullopt;
    }
    recent.push_back(now);

    auto v = std::make_shared<Visitor>();
    // 32 random bits are plenty, but two visitors sharing a prefix would share
    // tables: draw again if a live visitor or any table already uses it (an
    // expired visitor's tables may still exist while they are being dropped).
    do {
        v->prefix = "v_" + RandomHex(4) + "_";
    } while (PrefixInUse(v->prefix));
    sql::SessionPolicy p;
    p.table_prefix = v->prefix;
    p.shared_tables_read_only = true;
    p.max_tables = limits_.max_tables;
    p.max_rows_per_table = limits_.max_rows_per_table;
    p.max_result_rows = limits_.max_result_rows;
    p.statement_timeout = limits_.statement_timeout;
    v->session = std::make_unique<sql::Session>(db_, IsolationLevel::kSerializable, p);
    std::string token = RandomHex(16);   // 128 bits
    by_token_[token] = v;
    return token;
}


bool VisitorManager::PrefixInUse(const std::string& prefix) const {
    for (const auto& [token, other] : by_token_) {
        if (other->prefix == prefix) return true;
    }
    for (TableInfo* t : db_->Catalog()->Tables()) {
        if (t->name.rfind(prefix, 0) == 0) return true;
    }
    return false;
}


std::shared_ptr<Visitor> VisitorManager::Find(const std::string& token) {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = by_token_.find(token);
    return it == by_token_.end() ? nullptr : it->second;
}


std::size_t VisitorManager::Count() const {
    std::lock_guard<std::mutex> lock(mu_);
    return by_token_.size();
}


std::size_t VisitorManager::TrackedAddresses() const {
    std::lock_guard<std::mutex> lock(mu_);
    return created_by_ip_.size();
}


void VisitorManager::DropTablesWithPrefix(const std::string& prefix) {
    for (TableInfo* t : db_->Catalog()->Tables()) {
        if (t->name.rfind(prefix, 0) == 0) db_->Catalog()->DropTable(t->name);
    }
}


void VisitorManager::Sweep() {
    Clock::time_point now = Clock::now();
    std::vector<std::shared_ptr<Visitor>> expired;
    std::vector<std::shared_ptr<Visitor>> idle_txn;
    {
        std::lock_guard<std::mutex> lock(mu_);
        for (auto it = by_token_.begin(); it != by_token_.end();) {
            auto idle = now - it->second->LastSeen();
            if (idle > limits_.idle_timeout) {
                expired.push_back(it->second);
                it = by_token_.erase(it);   // nobody can find it from now on
                continue;
            }
            if (idle > limits_.txn_idle_timeout) idle_txn.push_back(it->second);
            ++it;
        }
        // Forget addresses with no session created in the last minute, or
        // the map would keep one entry per address ever seen.
        for (auto it = created_by_ip_.begin(); it != created_by_ip_.end();) {
            if (it->second.empty() || now - it->second.back() > limits_.session_rate_window) {
                it = created_by_ip_.erase(it);
            } else {
                ++it;
            }
        }
    }
    // Outside the manager's mutex: these take the visitor's own mutex (a
    // request still running finishes first) and touch the catalog.
    for (auto& v : idle_txn) {
        std::unique_lock<std::mutex> busy(v->mu, std::try_to_lock);
        if (busy.owns_lock()) v->session->RollbackOpenTransaction();
    }
    for (auto& v : expired) {
        std::lock_guard<std::mutex> busy(v->mu);   // wait for a running request
        v->session.reset();                         // rolls back an open transaction
        DropTablesWithPrefix(v->prefix);
    }
}

}  // namespace server
}  // namespace minidb
