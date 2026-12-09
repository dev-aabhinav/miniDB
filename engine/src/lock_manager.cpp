#include "minidb/lock_manager.h"

#include <algorithm>
#include <functional>
#include <map>
#include <set>

namespace minidb {

LockManager::LockManager(std::chrono::milliseconds detection_interval) : interval_(detection_interval) {
    if (interval_.count() > 0) {
        detector_ = std::thread(&LockManager::DetectorLoop, this);
    }
}


LockManager::~LockManager() {
    {
        std::lock_guard<std::mutex> lock(stop_mu_);
        stop_ = true;
    }
    stop_cv_.notify_all();
    if (detector_.joinable()) {
        detector_.join();
    }
}


void LockManager::DetectorLoop() {
    std::unique_lock<std::mutex> lock(stop_mu_);
    while (!stop_) {
        // wait_for wakes up after the interval, or at once when stopping.
        stop_cv_.wait_for(lock, interval_, [this] { return stop_; });
        if (stop_) {
            break;
        }
        lock.unlock();
        RunDeadlockDetection();
        lock.lock();
    }
}


bool LockManager::CanGrant(const Queue& q, RequestIt it) const {
    for (auto other = q.requests.begin(); other != q.requests.end(); ++other) {
        if (other == it) {
            // Everyone BEFORE us was checked. After us, only granted requests
            // matter (requests can be granted out of order by upgrades).
            for (auto later = std::next(other); later != q.requests.end(); ++later) {
                if (later->granted && !LocksCompatible(later->mode, it->mode)) return false;
            }
            return true;
        }
        if (other->txn == it->txn) continue;
        // Granted or waiting earlier: either way we must not overtake an
        // incompatible one (FIFO fairness).
        if (!LocksCompatible(other->mode, it->mode)) return false;
        if (other->upgrading && !LocksCompatible(other->upgrade_to, it->mode)) return false;
    }
    return true;
}


bool LockManager::CanUpgrade(const Queue& q, RequestIt it) const {
    for (auto other = q.requests.begin(); other != q.requests.end(); ++other) {
        if (other == it || !other->granted) continue;
        if (!LocksCompatible(other->mode, it->upgrade_to)) return false;
    }
    return true;
}


void LockManager::Lock(Transaction* txn, const ResourceId& resource, LockMode mode) {
    if (txn->deadlock_victim.load()) {
        throw TransactionAbortedError(txn->id);
    }

    std::unique_lock<std::mutex> lock(latch_);
    Queue& q = table_[resource];   // creates the queue on first use

    auto held = txn->locks.find(resource);
    if (held != txn->locks.end() && LockCovers(held->second, mode)) {
        return;   // already have it (or something stronger)
    }

    RequestIt it;
    bool upgrade = (held != txn->locks.end());
    if (upgrade) {
        it = std::find_if(q.requests.begin(), q.requests.end(),
                          [txn](const Request& r) { return r.txn == txn; });
        it->upgrading = true;
        it->upgrade_to = LockJoin(held->second, mode);
    } else {
        q.requests.push_back(Request{txn, mode});
        it = std::prev(q.requests.end());
    }

    auto ready = [&] { return upgrade ? CanUpgrade(q, it) : CanGrant(q, it); };
    if (!ready()) {
        ++num_waits_;
        if (events_ != nullptr) {
            events_->Publish(EventType::kLockWait, static_cast<std::int64_t>(txn->id), 0, resource.ToString());
        }
        while (!ready()) {
            if (txn->deadlock_victim.load()) {
                // Withdraw the request (or the upgrade) and let others re-check.
                if (upgrade) {
                    it->upgrading = false;
                } else {
                    q.requests.erase(it);
                }
                q.cv.notify_all();
                throw TransactionAbortedError(txn->id);
            }
            q.cv.wait(lock);   // releases latch_ while sleeping, re-takes it on wake-up
        }
    }

    if (upgrade) {
        it->mode = it->upgrade_to;
        it->upgrading = false;
    } else {
        it->granted = true;
    }
    txn->locks[resource] = it->mode;
}


void LockManager::ReleaseLocked(Transaction* txn, const ResourceId& resource) {
    auto qit = table_.find(resource);
    if (qit == table_.end()) {
        return;
    }
    Queue& q = qit->second;
    q.requests.remove_if([txn](const Request& r) { return r.txn == txn; });
    txn->locks.erase(resource);
    if (q.requests.empty()) {
        table_.erase(qit);   // nobody waits on an empty queue's cv
    } else {
        q.cv.notify_all();
    }
}


void LockManager::Unlock(Transaction* txn, const ResourceId& resource) {
    std::lock_guard<std::mutex> lock(latch_);
    ReleaseLocked(txn, resource);
}


void LockManager::ReleaseAll(Transaction* txn) {
    std::lock_guard<std::mutex> lock(latch_);
    // Copy the keys: ReleaseLocked erases from txn->locks while we iterate.
    std::vector<ResourceId> held;
    held.reserve(txn->locks.size());
    for (const auto& [resource, mode] : txn->locks) {
        held.push_back(resource);
    }
    for (const ResourceId& resource : held) {
        ReleaseLocked(txn, resource);
    }
}


int LockManager::NumWaiting() const {
    std::lock_guard<std::mutex> lock(latch_);
    int n = 0;
    for (const auto& [resource, q] : table_) {
        for (const Request& r : q.requests) {
            if (!r.granted || r.upgrading) ++n;
        }
    }
    return n;
}


int LockManager::RunDeadlockDetection() {
    std::lock_guard<std::mutex> lock(latch_);

    // 1. Waits-for graph. std::map/std::set (ordered) so the search order,
    //    and therefore the victim choice, is deterministic.
    std::map<txn_id_t, std::set<txn_id_t>> edges;
    std::map<txn_id_t, Transaction*> txns;
    std::map<txn_id_t, Queue*> waiting_in;

    for (auto& [resource, q] : table_) {
        for (auto it = q.requests.begin(); it != q.requests.end(); ++it) {
            bool waiting = !it->granted || it->upgrading;
            if (!waiting || it->txn->deadlock_victim.load()) continue;
            LockMode wanted = it->upgrading ? it->upgrade_to : it->mode;

            txns[it->txn->id] = it->txn;
            waiting_in[it->txn->id] = &q;
            for (auto other = q.requests.begin(); other != q.requests.end(); ++other) {
                if (other == it || other->txn == it->txn || other->txn->deadlock_victim.load()) continue;
                bool blocks = false;
                if (other->granted && !LocksCompatible(other->mode, wanted)) blocks = true;
                if (other->upgrading && !LocksCompatible(other->upgrade_to, wanted)) blocks = true;
                // FIFO: a plain waiter also waits for incompatible requests ahead of it.
                if (!it->upgrading && !other->granted &&
                    std::distance(q.requests.begin(), other) < std::distance(q.requests.begin(), it) &&
                    !LocksCompatible(other->mode, wanted)) {
                    blocks = true;
                }
                if (blocks) {
                    edges[it->txn->id].insert(other->txn->id);
                    txns[other->txn->id] = other->txn;
                }
            }
        }
    }

    // 2. Find cycles with a depth-first search; break each by aborting its
    //    youngest member, then search again (one victim can break several).
    int victims = 0;
    while (true) {
        std::map<txn_id_t, int> color;   // 0 = unvisited, 1 = on the current path, 2 = done
        std::vector<txn_id_t> path;
        std::vector<txn_id_t> cycle;

        std::function<bool(txn_id_t)> dfs = [&](txn_id_t t) {
            color[t] = 1;
            path.push_back(t);
            for (txn_id_t next : edges[t]) {
                if (txns[next]->deadlock_victim.load()) continue;
                if (color[next] == 1) {
                    // Back edge: the cycle is the path from `next` to here.
                    auto start = std::find(path.begin(), path.end(), next);
                    cycle.assign(start, path.end());
                    return true;
                }
                if (color[next] == 0 && dfs(next)) return true;
            }
            path.pop_back();
            color[t] = 2;
            return false;
        };

        bool found = false;
        for (const auto& [t, out] : edges) {
            if (color[t] == 0 && !txns[t]->deadlock_victim.load() && dfs(t)) {
                found = true;
                break;
            }
        }
        if (!found) {
            break;
        }

        txn_id_t victim = *std::max_element(cycle.begin(), cycle.end());
        txns[victim]->deadlock_victim.store(true);
        ++victims;
        ++num_deadlocks_;
        if (events_ != nullptr) events_->Publish(EventType::kDeadlock, static_cast<std::int64_t>(victim));
        // Wake the victim so it notices. (A cycle member is always waiting,
        // so it is in waiting_in.)
        if (auto w = waiting_in.find(victim); w != waiting_in.end()) {
            w->second->cv.notify_all();
        }
    }
    return victims;
}

}  // namespace minidb
