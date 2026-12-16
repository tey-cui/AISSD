#pragma once

// L2 adapter contract, kept as close as practical to LMCache's
// L2AdapterInterface (multiprocess mode):
//
//   * Every operation is submit -> notifier -> query. submit_* never blocks on
//     I/O; completion is signalled on one of three *distinct* notifiers.
//   * Buffers are caller-owned (MemoryView). Adapters must not touch them
//     after the task completed.
//   * store  : coarse L2StoreResult (real bytes only; duplicates and
//              capacity-skipped objects are not counted).
//   * lookup : lookup_and_lock — found keys are *locked* against L2 eviction
//              until submit_unlock. Result bitmap is returned exactly once.
//   * load   : per-key bitmap, returned exactly once.
//   * unlock : fire-and-forget, must eventually succeed; unknown keys ignored.
//   * Task ids are unique only within one adapter.
//   * Adapters are thread-safe w.r.t. concurrent store vs lookup/load callers.

#include "iodirect/engine/tiering/notify.hpp"
#include "iodirect/engine/tiering/types.hpp"

#include <utility>
#include <vector>

namespace iodirect {
namespace engine {
namespace tiering {

class L2Adapter {
 public:
  virtual ~L2Adapter() = default;

  // Three independent completion notifiers (wait_key() distinct per handle).
  virtual NotifyHandle& store_notify() = 0;
  virtual NotifyHandle& lookup_notify() = 0;
  virtual NotifyHandle& load_notify() = 0;

  // keys.size() == objs.size(). All objects must share one size (v1 limitation).
  virtual L2TaskId submit_store_task(const std::vector<ObjectKey>& keys,
                                     const std::vector<MemoryView>& objs) = 0;
  // Drains every completed store task since the last call.
  virtual std::vector<std::pair<L2TaskId, L2StoreResult>>
  pop_completed_store_tasks() = 0;

  virtual L2TaskId submit_lookup_and_lock_task(
      const std::vector<ObjectKey>& keys) = 0;
  // One-shot: returns true and fills `out` the first time a finished task is
  // queried; false if unknown, not finished yet, or already consumed.
  virtual bool query_lookup_and_lock_result(L2TaskId id, KeyBitmap* out) = 0;

  // Fire-and-forget; releases one lock reference per key that is locked.
  virtual void submit_unlock(const std::vector<ObjectKey>& keys) = 0;

  virtual L2TaskId submit_load_task(const std::vector<ObjectKey>& keys,
                                    const std::vector<MemoryView>& objs) = 0;
  virtual bool query_load_result(L2TaskId id, KeyBitmap* out) = 0;

  // Eviction entry point for an eviction controller. Locked keys are skipped
  // (that is what the lookup lock is for). Returns the number deleted.
  virtual size_t delete_keys(const std::vector<ObjectKey>& keys) = 0;

  virtual AdapterUsage get_usage() const = 0;
  virtual MemoryTags get_memory_tags() const = 0;
  virtual void register_listener(L2AdapterListener* listener) = 0;
  // Blocks until any in-flight callback to `listener` has returned.
  virtual void unregister_listener(L2AdapterListener* listener) = 0;

  // Stop workers. Pending tasks are dropped; later submit_* throws.
  virtual void close() = 0;
};

}  // namespace tiering
}  // namespace engine
}  // namespace iodirect
