#pragma once

// PrefetchController: async L2 -> L1 lookup / lock / load (prefix policy).
//
// Per request (state machine run by one controller thread):
//
//   New     : reserve_read every key in L1 (tentative locks) — L1 wins.
//   Lookup  : submit_lookup_and_lock for the cells L1 did not have.
//   Plan    : prefix run over (L1 ∪ L2); every lock beyond the run is released
//             (L1 read lock / L2 unlock); L1 write buffers reserved for the L2
//             cells; OOM / lost races truncate the run (never a gap).
//   Load    : submit_load_task into the L1 write buffers.
//   Finish  : finish_write (atomically read-locked in Lock mode), L2 unlock for
//             every locked cell, truncate at the first failed cell.
//
// Lock modes (LMCache PrefetchLockMode): Lock hands the engine read-locked L1
// views it must release via StorageManager::retrieve()/release(); NoLock warms
// L1 and returns counts only.
//
// The controller owns the adapter's lookup/load notifiers (one-shot queries are
// issued only from its thread). Timed-out requests are answered immediately
// with a failed result but stay tracked until the adapter finishes the task,
// because the adapter may still be writing into L1 buffers.

#include "iodirect/engine/tiering/l1_manager.hpp"
#include "iodirect/engine/tiering/l2_adapter.hpp"

#include <atomic>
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

using PrefetchId = uint64_t;

enum class PrefetchLockMode { Lock, NoLock };

struct PrefetchResult {
  PrefetchId id = 0;
  bool error = false;       // adapter failure while planning/submitting
  bool timed_out = false;
  uint32_t requested_chunks = 0;
  uint32_t ready_chunks = 0;     // usable prefix length
  uint32_t l1_hit_chunks = 0;    // of ready: served from L1
  uint32_t l2_hit_chunks = 0;    // of ready: loaded from L2
  uint32_t failed_chunks = 0;    // L2-found cells that failed to load
  uint32_t truncated_chunks = 0; // cut by L1 OOM / lost write race
  // Lock mode only (parallel arrays, size == ready_chunks):
  std::vector<ObjectKey> keys;
  std::vector<MemoryView> views;
  std::vector<uint64_t> tickets;
  uint64_t lookup_ns = 0;
  uint64_t load_ns = 0;
};

struct PrefetchControllerConfig {
  int64_t request_timeout_ms = 10000;
  int64_t poll_ms = 50;
};

struct PrefetchStats {
  uint64_t requests = 0;
  uint64_t completed = 0;
  uint64_t l1_hit_chunks = 0;
  uint64_t l2_hit_chunks = 0;
  uint64_t lookup_tasks = 0;
  uint64_t load_tasks = 0;
  uint64_t load_failures = 0;
  uint64_t oom_truncations = 0;
  uint64_t race_truncations = 0;
  uint64_t timeouts = 0;
  uint64_t errors = 0;
  uint64_t l2_unlock_ops = 0;  // keys passed to submit_unlock
};

class PrefetchController {
 public:
  PrefetchController(L1Manager& l1, std::shared_ptr<L2Adapter> l2,
                     const PrefetchControllerConfig& cfg);
  ~PrefetchController();

  void start();
  void stop(int64_t drain_ms = 10000);

  PrefetchId submit(const std::vector<ObjectKey>& keys, PrefetchLockMode mode);
  // One-shot. poll() is non-blocking.
  bool poll(PrefetchId id, PrefetchResult* out);
  bool wait(PrefetchId id, int64_t timeout_ms, PrefetchResult* out);

  size_t inflight() const { return inflight_.load(); }
  PrefetchStats stats() const;

 private:
  enum class Stage { New, Lookup, Load, Finished };
  struct Req {
    PrefetchId id = 0;
    std::vector<ObjectKey> keys;
    PrefetchLockMode mode = PrefetchLockMode::Lock;
    Stage stage = Stage::New;
    std::vector<uint8_t> src;     // 0 none, 1 L1, 2 L2
    std::vector<L1Grant> rd;      // read grant per cell (L1-sourced / locked)
    std::vector<L1Grant> wr;      // write grant per cell (L2-sourced)
    std::vector<uint8_t> l2_held; // L2 lock held per cell
    std::vector<size_t> lookup_cells;
    std::vector<size_t> load_cells;
    L2TaskId lookup_id = kInvalidTask;
    L2TaskId load_id = kInvalidTask;
    size_t n = 0;
    bool abandoned = false;  // result already delivered (timeout)
    PrefetchResult res;
    std::chrono::steady_clock::time_point t0, t_lookup, t_load;
  };

  void run();
  void start_req(Req& r);
  void on_lookup(Req& r, const KeyBitmap& bm);
  void plan(Req& r);
  void on_load(Req& r, const KeyBitmap& bm);
  void finalize(Req& r);
  void fail(Req& r, bool timed_out);
  void deliver(Req& r);
  void unlock_cells(Req& r, const std::vector<size_t>& cells);
  void release_read(Req& r, size_t cell);
  void bump(uint64_t PrefetchStats::*field, uint64_t n = 1);

  L1Manager& l1_;
  std::shared_ptr<L2Adapter> l2_;
  PrefetchControllerConfig cfg_;
  CondNotifier ctl_;

  mutable std::mutex mu_;
  std::condition_variable done_cv_;
  std::deque<std::unique_ptr<Req>> incoming_;
  std::unordered_map<PrefetchId, PrefetchResult> done_;
  PrefetchId next_id_ = 1;
  PrefetchStats stats_;
  bool stop_ = false;
  bool started_ = false;
  int64_t drain_ms_ = 0;
  std::atomic<size_t> inflight_{0};

  std::vector<std::unique_ptr<Req>> active_;  // controller thread only
  std::thread thread_;
};

}  // namespace tiering
}  // namespace engine
}  // namespace iodirect
