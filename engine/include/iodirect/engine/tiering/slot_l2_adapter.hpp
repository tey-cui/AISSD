#pragma once

// SlotL2Adapter: shared L2Adapter implementation over a fixed-slot backend.
//
// One worker thread executes all tasks in submit order (so unlock submitted
// after a lookup always lands after the lock). The key directory, lock
// refcounts, slot free-list and usage accounting live here; a SlotBackend only
// moves bytes to/from numbered slots. That keeps Mock, LocalSlab and the
// iodirectd Store adapters behaviourally identical — the contract tests run
// against all three.
//
// Backend I/O runs while the directory mutex is held so delete_keys() from an
// eviction thread can never free a slot under an in-flight load. Simulated
// latency/bandwidth is applied *after* the lock is released.

#include "iodirect/engine/tiering/l2_adapter.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>

namespace iodirect {
namespace engine {
namespace tiering {

struct SlotL2Config {
  uint64_t slot_bytes = 0;       // size of every object (chunk bytes)
  uint64_t capacity_slots = 0;   // max resident objects
  double sim_bandwidth_bytes_per_s = 0.0;  // 0 = no extra delay
  int64_t sim_latency_us = 0;              // fixed per-task delay
};

// Worker-thread-only byte mover. Slots are 0..capacity_slots-1, each
// slot_bytes wide. Implementations may throw; the adapter treats a throw like
// a failed return.
class SlotBackend {
 public:
  virtual ~SlotBackend() = default;
  virtual const char* name() const = 0;
  virtual MemoryTags memory_tags() const = 0;
  virtual bool write_slots(const uint64_t* slots, const MemoryView* views,
                           size_t n) = 0;
  virtual bool read_slots(const uint64_t* slots, const MemoryView* views,
                          size_t n) = 0;
};

struct SlotAdapterStats {
  uint64_t store_tasks = 0;
  uint64_t store_failed = 0;
  uint64_t stored_objects = 0;
  uint64_t duplicate_skips = 0;
  uint64_t capacity_skips = 0;
  uint64_t lookup_tasks = 0;
  uint64_t lookup_hits = 0;
  uint64_t load_tasks = 0;
  uint64_t load_hits = 0;
  uint64_t load_misses = 0;
  uint64_t unlock_ops = 0;
  uint64_t deleted = 0;
  uint64_t delete_skipped_locked = 0;
};

class SlotL2Adapter : public L2Adapter {
 public:
  SlotL2Adapter(const SlotL2Config& cfg, std::unique_ptr<SlotBackend> backend);
  ~SlotL2Adapter() override;

  NotifyHandle& store_notify() override { return store_notify_; }
  NotifyHandle& lookup_notify() override { return lookup_notify_; }
  NotifyHandle& load_notify() override { return load_notify_; }

  L2TaskId submit_store_task(const std::vector<ObjectKey>& keys,
                             const std::vector<MemoryView>& objs) override;
  std::vector<std::pair<L2TaskId, L2StoreResult>> pop_completed_store_tasks()
      override;

  L2TaskId submit_lookup_and_lock_task(
      const std::vector<ObjectKey>& keys) override;
  bool query_lookup_and_lock_result(L2TaskId id, KeyBitmap* out) override;

  void submit_unlock(const std::vector<ObjectKey>& keys) override;

  L2TaskId submit_load_task(const std::vector<ObjectKey>& keys,
                            const std::vector<MemoryView>& objs) override;
  bool query_load_result(L2TaskId id, KeyBitmap* out) override;

  size_t delete_keys(const std::vector<ObjectKey>& keys) override;

  AdapterUsage get_usage() const override;
  MemoryTags get_memory_tags() const override;
  void register_listener(L2AdapterListener* listener) override;
  void unregister_listener(L2AdapterListener* listener) override;
  void close() override;

  // Introspection (tests / demos).
  const SlotL2Config& config() const { return cfg_; }
  const char* backend_name() const { return backend_->name(); }
  SlotAdapterStats stats() const;
  size_t stored_key_count() const;
  size_t locked_key_count() const;  // keys with lock refcount > 0
  bool contains(const ObjectKey& key) const;
  // Block until the worker has drained its queue. False on timeout.
  bool wait_idle(int64_t timeout_ms);

 protected:
  SlotBackend& backend() { return *backend_; }

 private:
  enum class Kind { Store, Lookup, Load, Unlock };
  struct Task {
    Kind kind = Kind::Store;
    L2TaskId id = kInvalidTask;
    std::vector<ObjectKey> keys;
    std::vector<MemoryView> objs;
  };
  struct Entry {
    uint64_t slot = 0;
    uint64_t nbytes = 0;
    uint32_t locks = 0;
  };

  L2TaskId enqueue(Task&& t);
  void worker_main();
  void run_store(Task& t);
  void run_lookup(Task& t);
  void run_load(Task& t);
  void run_unlock(Task& t);
  void sim_delay(uint64_t bytes) const;
  void notify_stored(const std::vector<ObjectKey>& keys, uint64_t bytes);
  void notify_deleted(const std::vector<ObjectKey>& keys, uint64_t bytes);
  void notify_accessed(const std::vector<ObjectKey>& keys);

  const SlotL2Config cfg_;
  std::unique_ptr<SlotBackend> backend_;

  CondNotifier store_notify_;
  CondNotifier lookup_notify_;
  CondNotifier load_notify_;

  // Task queue.
  mutable std::mutex qmu_;
  std::condition_variable qcv_;
  std::condition_variable idle_cv_;
  std::deque<Task> queue_;
  bool busy_ = false;
  bool closed_ = false;
  std::atomic<L2TaskId> next_id_{1};

  // Completed results.
  mutable std::mutex cmu_;
  std::vector<std::pair<L2TaskId, L2StoreResult>> done_store_;
  std::unordered_map<L2TaskId, KeyBitmap> done_lookup_;
  std::unordered_map<L2TaskId, KeyBitmap> done_load_;

  // Directory / accounting.
  mutable std::mutex mu_;
  std::unordered_map<ObjectKey, Entry, ObjectKeyHash> dir_;
  std::vector<uint64_t> free_slots_;
  uint64_t bytes_used_ = 0;
  std::unordered_map<std::string, uint64_t> bytes_by_salt_;
  SlotAdapterStats stats_;

  mutable std::mutex lmu_;
  std::vector<L2AdapterListener*> listeners_;

  std::mutex close_mu_;
  std::thread worker_;
};

}  // namespace tiering
}  // namespace engine
}  // namespace iodirect
