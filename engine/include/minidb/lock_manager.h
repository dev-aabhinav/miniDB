#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <list>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <vector>

#include "minidb/events.h"
#include "minidb/lock_types.h"
#include "minidb/transaction.h"

namespace minidb {

// Thrown by LockManager::Lock when the transaction was chosen as a deadlock
// victim (or had already been chosen before it asked). The caller must call
// Abort on the transaction; its locks are released when the abort finishes.
class TransactionAbortedError : public std::runtime_error {
public:
    explicit TransactionAbortedError(txn_id_t id)
        : std::runtime_error("transaction " + std::to_string(id) + " aborted: chosen as deadlock victim"),
          txn_id(id) {}
    txn_id_t txn_id;
};


// Grants and releases locks for strict two-phase locking.
//
// For every locked resource there is a queue of requests in arrival order.
// A request is granted when its mode is compatible with every GRANTED request
// of other transactions AND with every request waiting before it (FIFO:
// a stream of readers cannot starve a writer that arrived earlier). An
// upgrade (e.g. S -> X by a transaction that read a key and now writes it)
// waits only for the other granted requests: it jumps the queue, which is
// standard because the upgrader already holds part of the lock.
//
// Waiting uses one condition variable per queue; every release wakes that
// queue's waiters, who re-check.
//
// Deadlocks: a background thread runs every `detection_interval`, builds the
// waits-for graph (an edge T1 -> T2 when T1 waits for a lock T2 holds or asked
// for earlier), and for every cycle aborts the YOUNGEST transaction in it
// (largest id: it has done the least work, probably). The victim's waiting
// call throws TransactionAbortedError.
class LockManager {
public:
    // detection_interval == 0: no background thread (tests call
    // RunDeadlockDetection() themselves, deterministically).
    explicit LockManager(std::chrono::milliseconds detection_interval = std::chrono::milliseconds(20));

    // Dashboard (M7): publish lock waits and deadlock victims here.
    void SetEventLog(EventLog* events) { events_ = events; }

    // Stops the detector thread.
    ~LockManager();

    LockManager(const LockManager&) = delete;
    LockManager& operator=(const LockManager&) = delete;

    // Blocks until the lock is granted. Returns immediately if the
    // transaction already holds a mode that covers `mode`; upgrades otherwise.
    // Throws TransactionAbortedError if the transaction is (or becomes) a deadlock victim.
    void Lock(Transaction* txn, const ResourceId& resource, LockMode mode);

    // Releases one lock early. Only for read locks under READ COMMITTED: under
    // strict 2PL everything else is released by ReleaseAll at the very end.
    void Unlock(Transaction* txn, const ResourceId& resource);

    // Releases every lock of the transaction (end of commit / abort).
    void ReleaseAll(Transaction* txn);

    // One round of deadlock detection. Returns how many victims it chose.
    int RunDeadlockDetection();

    // For tests and the dashboard.
    std::uint64_t NumWaits() const { return num_waits_.load(); }
    std::uint64_t NumDeadlocks() const { return num_deadlocks_.load(); }

    // How many transactions are waiting right now (tests use it to know that a
    // thread really is blocked before doing the next step).
    int NumWaiting() const;

private:
    struct Request {
        Transaction* txn;
        LockMode mode;              // the mode granted (or requested, if not granted yet)
        bool granted = false;
        bool upgrading = false;     // granted, but waiting to become `upgrade_to`
        LockMode upgrade_to = LockMode::kIntentionShared;
    };

    struct Queue {
        std::list<Request> requests;   // arrival order; std::list so iterators stay valid
        std::condition_variable cv;
    };

    using RequestIt = std::list<Request>::iterator;

    // All require latch_.
    bool CanGrant(const Queue& q, RequestIt it) const;
    bool CanUpgrade(const Queue& q, RequestIt it) const;
    void ReleaseLocked(Transaction* txn, const ResourceId& resource);

    void DetectorLoop();

    mutable std::mutex latch_;
    std::unordered_map<ResourceId, Queue, ResourceIdHash> table_;

    std::chrono::milliseconds interval_;
    std::thread detector_;
    std::mutex stop_mu_;
    std::condition_variable stop_cv_;
    bool stop_ = false;

    std::atomic<std::uint64_t> num_waits_{0};
    std::atomic<std::uint64_t> num_deadlocks_{0};
    EventLog* events_ = nullptr;
};

}  // namespace minidb
