#include "iodirect/engine/tiering/eviction_controller.hpp"

#include <algorithm>
#include <cmath>

namespace iodirect {
namespace engine {
namespace tiering {

void L2LruTracker::on_keys_stored(const std::vector<ObjectKey>& keys, uint64_t) {
  std::lock_guard<std::mutex> lk(mu_);
  for (const ObjectKey& k : keys) {
    auto it = pos_.find(k);
    if (it != pos_.end()) order_.erase(it->second);
    order_.push_back(k);
    pos_[k] = std::prev(order_.end());
  }
}

void L2LruTracker::on_keys_accessed(const std::vector<ObjectKey>& keys) {
  std::lock_guard<std::mutex> lk(mu_);
  for (const ObjectKey& k : keys) {
    auto it = pos_.find(k);
    if (it == pos_.end()) continue;
    order_.splice(order_.end(), order_, it->second);
  }
}

void L2LruTracker::on_keys_deleted(const std::vector<ObjectKey>& keys, uint64_t) {
  std::lock_guard<std::mutex> lk(mu_);
  for (const ObjectKey& k : keys) {
    auto it = pos_.find(k);
    if (it == pos_.end()) continue;
    order_.erase(it->second);
    pos_.erase(it);
  }
}

std::vector<ObjectKey> L2LruTracker::oldest(
    size_t n, const std::unordered_set<ObjectKey, ObjectKeyHash>& skip,
    const std::string* salt) const {
  std::vector<ObjectKey> out;
  std::lock_guard<std::mutex> lk(mu_);
  for (const ObjectKey& k : order_) {
    if (out.size() >= n) break;
    if (skip.count(k)) continue;
    if (salt && k.cache_salt != *salt) continue;
    out.push_back(k);
  }
  return out;
}

size_t L2LruTracker::size() const {
  std::lock_guard<std::mutex> lk(mu_);
  return pos_.size();
}

EvictionController::EvictionController(L1Manager& l1,
                                       std::shared_ptr<L2Adapter> l2,
                                       const EvictionConfig& cfg)
    : l1_(l1), l2_(std::move(l2)), cfg_(cfg) {
  l2_->register_listener(&tracker_);
}

EvictionController::~EvictionController() {
  stop();
  l2_->unregister_listener(&tracker_);
}

void EvictionController::start() {
  std::lock_guard<std::mutex> lk(mu_);
  if (started_) return;
  started_ = true;
  thread_ = std::thread([this] { run(); });
}

void EvictionController::stop() {
  {
    std::lock_guard<std::mutex> lk(mu_);
    if (!started_) return;
    stop_ = true;
  }
  ctl_.notify();
  if (thread_.joinable()) thread_.join();
}

EvictionStats EvictionController::stats() const {
  std::lock_guard<std::mutex> lk(mu_);
  return stats_;
}

void EvictionController::run() {
  WaitSet ws;
  ws.add(ctl_);
  for (;;) {
    ws.wait(cfg_.interval_ms);
    ctl_.consume();
    {
      std::lock_guard<std::mutex> lk(mu_);
      if (stop_) break;
    }
    tick();
  }
  ws.remove(ctl_);
}

void EvictionController::tick() {
  std::lock_guard<std::mutex> tl(tick_mu_);
  {
    std::lock_guard<std::mutex> lk(mu_);
    stats_.ticks += 1;
  }
  l1_.sweep();
  evict_l1_watermark();
  evict_l2_quota();
  evict_l2_watermark();
}

void EvictionController::evict_l1_watermark() {
  if (l1_.used_fraction() < cfg_.l1_high) return;
  const size_t cap = static_cast<size_t>(l1_.capacity_chunks());
  const size_t target = static_cast<size_t>(std::floor(cfg_.l1_low * cap));
  const size_t used = l1_.used_chunks();
  if (used <= target) return;
  const auto gone = l1_.evict_lru(used - target);
  std::lock_guard<std::mutex> lk(mu_);
  stats_.l1_evicted += gone.size();
}

size_t EvictionController::evict_l1_now(size_t min_free_chunks) {
  std::lock_guard<std::mutex> tl(tick_mu_);
  l1_.sweep();
  const size_t cap = static_cast<size_t>(l1_.capacity_chunks());
  const size_t free_now = cap - l1_.used_chunks();
  if (free_now >= min_free_chunks) return 0;
  const auto gone = l1_.evict_lru(min_free_chunks - free_now);
  std::lock_guard<std::mutex> lk(mu_);
  stats_.l1_evicted += gone.size();
  stats_.l1_oom_evictions += gone.size();
  return gone.size();
}

// How many of the oldest keys to delete next: enough to cover `excess` bytes
// by the average tracked object size, at most one l2_batch, at least one.
// The caller re-reads usage after each batch, so a low estimate only costs an
// extra round.
static size_t batch_for(uint64_t excess, uint64_t used, size_t tracked,
                        size_t max_batch) {
  if (tracked == 0 || used == 0) return max_batch;
  const uint64_t avg = std::max<uint64_t>(1, used / tracked);
  const uint64_t need = (excess + avg - 1) / avg;
  return static_cast<size_t>(
      std::max<uint64_t>(1, std::min<uint64_t>(need, max_batch)));
}

void EvictionController::evict_l2_watermark() {
  AdapterUsage u = l2_->get_usage();
  if (u.total_capacity_bytes == 0 || u.usage_fraction() < cfg_.l2_high) return;
  const uint64_t target = static_cast<uint64_t>(
      std::floor(cfg_.l2_low * static_cast<double>(u.total_capacity_bytes)));
  std::unordered_set<ObjectKey, ObjectKeyHash> skip;
  while (u.total_bytes_used > target) {
    const auto cands = tracker_.oldest(
        batch_for(u.total_bytes_used - target, u.total_bytes_used,
                  tracker_.size(), cfg_.l2_batch),
        skip);
    if (cands.empty()) break;
    const size_t deleted = l2_->delete_keys(cands);
    for (const ObjectKey& k : cands) skip.insert(k);
    {
      std::lock_guard<std::mutex> lk(mu_);
      stats_.l2_deleted += deleted;
      stats_.l2_locked_skips += cands.size() - deleted;
    }
    u = l2_->get_usage();
  }
}

void EvictionController::evict_l2_quota() {
  if (cfg_.l2_salt_quota_bytes.empty()) return;
  AdapterUsage u = l2_->get_usage();
  for (const auto& q : cfg_.l2_salt_quota_bytes) {
    std::unordered_set<ObjectKey, ObjectKeyHash> skip;
    auto used_of = [&](const AdapterUsage& uu) -> uint64_t {
      for (const auto& s : uu.bytes_by_cache_salt) {
        if (s.first == q.first) return s.second;
      }
      return 0;
    };
    while (used_of(u) > q.second) {
      // One key at a time: per-salt object sizes are not known here, and a
      // quota overshoot would delete data the tenant is entitled to keep.
      const auto cands = tracker_.oldest(1, skip, &q.first);
      if (cands.empty()) break;
      const size_t deleted = l2_->delete_keys(cands);
      for (const ObjectKey& k : cands) skip.insert(k);
      {
        std::lock_guard<std::mutex> lk(mu_);
        stats_.l2_deleted += deleted;
        stats_.l2_quota_deleted += deleted;
        stats_.l2_locked_skips += cands.size() - deleted;
      }
      u = l2_->get_usage();
    }
  }
}

}  // namespace tiering
}  // namespace engine
}  // namespace iodirect
