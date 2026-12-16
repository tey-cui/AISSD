#pragma once

// EvictionController: watermark LRU eviction for L1 and L2.
//
//  * L1: when used_fraction >= l1_high, evict LRU *evictable* chunks (Ready,
//    unlocked, not awaiting an L2 push) down to l1_low. evict_l1_now() is the
//    synchronous OOM fallback used by admission.
//  * L2: when adapter usage_fraction >= l2_high, delete LRU keys via
//    delete_keys() (locked keys are skipped by the adapter) down to l2_low.
//    Optional per-cache_salt byte quotas evict that salt's LRU keys first
//    (IsolatedLRU-lite). Recency comes from adapter listener events
//    (stored / accessed / deleted).
//  * Keys that were already in the adapter before the controller attached are
//    unknown to the LRU tracker and therefore never evicted by it.

#include "iodirect/engine/tiering/l1_manager.hpp"
#include "iodirect/engine/tiering/l2_adapter.hpp"

#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace iodirect {
namespace engine {
namespace tiering {

struct EvictionConfig {
  double l1_high = 0.90;
  double l1_low = 0.70;
  double l2_high = 0.90;
  double l2_low = 0.70;
  int64_t interval_ms = 50;
  size_t l2_batch = 16;
  std::unordered_map<std::string, uint64_t> l2_salt_quota_bytes;
};

struct EvictionStats {
  uint64_t ticks = 0;
  uint64_t l1_evicted = 0;
  uint64_t l1_oom_evictions = 0;   // via evict_l1_now()
  uint64_t l2_deleted = 0;
  uint64_t l2_quota_deleted = 0;
  uint64_t l2_locked_skips = 0;    // delete_keys returned fewer than asked
};

class L2LruTracker final : public L2AdapterListener {
 public:
  void on_keys_stored(const std::vector<ObjectKey>& keys, uint64_t) override;
  void on_keys_accessed(const std::vector<ObjectKey>& keys) override;
  void on_keys_deleted(const std::vector<ObjectKey>& keys, uint64_t) override;

  // Oldest-first keys not in `skip`, optionally restricted to one salt.
  std::vector<ObjectKey> oldest(
      size_t n, const std::unordered_set<ObjectKey, ObjectKeyHash>& skip,
      const std::string* salt = nullptr) const;
  size_t size() const;

 private:
  mutable std::mutex mu_;
  std::list<ObjectKey> order_;  // front = oldest
  std::unordered_map<ObjectKey, std::list<ObjectKey>::iterator, ObjectKeyHash>
      pos_;
};

class EvictionController {
 public:
  EvictionController(L1Manager& l1, std::shared_ptr<L2Adapter> l2,
                     const EvictionConfig& cfg);
  ~EvictionController();

  void start();
  void stop();
  void kick() { ctl_.notify(); }

  // One synchronous pass (also what the thread runs each interval).
  void tick();
  // Free at least `min_free_chunks` L1 slots if possible; returns evicted.
  size_t evict_l1_now(size_t min_free_chunks);

  EvictionStats stats() const;
  const L2LruTracker& l2_tracker() const { return tracker_; }

 private:
  void evict_l1_watermark();
  void evict_l2_watermark();
  void evict_l2_quota();
  void run();

  L1Manager& l1_;
  std::shared_ptr<L2Adapter> l2_;
  EvictionConfig cfg_;
  L2LruTracker tracker_;
  CondNotifier ctl_;

  mutable std::mutex mu_;
  EvictionStats stats_;
  std::mutex tick_mu_;  // serialises tick()/evict_l1_now()
  bool stop_ = false;
  bool started_ = false;
  std::thread thread_;
};

}  // namespace tiering
}  // namespace engine
}  // namespace iodirect
