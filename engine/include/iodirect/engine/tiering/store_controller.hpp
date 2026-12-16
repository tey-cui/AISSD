#pragma once

// StoreController: async L1 -> L2 push (LMCache StoreController invariants).
//
//  1. Event loop: WaitSet over {own control handle, adapter store notifier}
//     with a housekeeping timeout (lock-budget / TTL lapse bookkeeping).
//  2. The L1 write listener is non-blocking: append keys + notify only.
//  3. Read-lock across the L2 store: after finish_write the controller
//     reserve_read()s the objects, submits the store task, and releases the
//     read tickets only after the task completes (or the TTL lapses).
//  4. Group by shape: keys sharing (model_id, chunk_tokens) share one task.
//  5. Budget: bytes held under in-flight stores are capped; lapsed in-flight
//     tasks free budget without a signal (housekeeping).
//  6. Coarse errors: whole-task fail/succeed; bytes are real writes.
//
// The controller owns the adapter's store notifier / completed-store queue:
// nobody else may pop store completions from the same adapter.

#include "iodirect/engine/tiering/l1_manager.hpp"
#include "iodirect/engine/tiering/l2_adapter.hpp"

#include <chrono>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>

namespace iodirect {
namespace engine {
namespace tiering {

struct StoreControllerConfig {
  uint64_t budget_bytes = 0;         // in-flight bytes cap; 0 = unlimited
  size_t max_batch_chunks = 64;      // objects per submit round
  int64_t housekeeping_ms = 100;
  int64_t inflight_ttl_ms = 30000;   // lapse in-flight tasks older than this
};

struct StoreControllerStats {
  uint64_t enqueued = 0;
  uint64_t tasks_submitted = 0;
  uint64_t chunks_submitted = 0;
  uint64_t tasks_completed = 0;
  uint64_t tasks_failed = 0;
  uint64_t bytes_stored = 0;          // adapter-reported real bytes
  uint64_t skipped_gone = 0;          // evicted/aborted before the push
  uint64_t budget_deferrals = 0;
  uint64_t inflight_bytes_peak = 0;
  uint64_t lapsed_tasks = 0;
  uint64_t submit_errors = 0;
};

class StoreController final : public L1WriteListener {
 public:
  StoreController(L1Manager& l1, std::shared_ptr<L2Adapter> l2,
                  const StoreControllerConfig& cfg);
  ~StoreController() override;

  void start();
  // Drain (up to drain_ms) then join. Safe to call twice.
  void stop(int64_t drain_ms = 10000);

  // Listener: non-blocking.
  void on_write_finished(const std::vector<ObjectKey>& keys) override;

  // Wait until nothing is pending or in flight. False on timeout.
  bool flush(int64_t timeout_ms);

  size_t pending_count() const;
  size_t inflight_tasks() const;
  uint64_t inflight_bytes() const;
  StoreControllerStats stats() const;

 private:
  struct Inflight {
    std::vector<ObjectKey> keys;
    std::vector<uint64_t> tickets;
    uint64_t bytes = 0;
    std::chrono::steady_clock::time_point t0;
  };

  void run();
  void process_completions();
  void expire_inflight();
  void submit_pending();
  void release(const Inflight& f);

  L1Manager& l1_;
  std::shared_ptr<L2Adapter> l2_;
  StoreControllerConfig cfg_;
  CondNotifier ctl_;

  mutable std::mutex mu_;
  std::condition_variable idle_cv_;
  std::deque<ObjectKey> pending_;
  std::unordered_map<L2TaskId, Inflight> inflight_;
  uint64_t inflight_bytes_ = 0;
  size_t releasing_ = 0;  // erased from inflight_, locks not yet released
  size_t staging_ = 0;  // popped from pending_, not yet in inflight_
  StoreControllerStats stats_;
  bool stop_ = false;
  bool started_ = false;
  int64_t drain_ms_ = 0;

  std::thread thread_;
};

}  // namespace tiering
}  // namespace engine
}  // namespace iodirect
