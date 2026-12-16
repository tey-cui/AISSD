#include "iodirect/engine/tiering/slot_l2_adapter.hpp"

#include <algorithm>
#include <chrono>
#include <stdexcept>
#include <unordered_set>

namespace iodirect {
namespace engine {
namespace tiering {

SlotL2Adapter::SlotL2Adapter(const SlotL2Config& cfg,
                             std::unique_ptr<SlotBackend> backend)
    : cfg_(cfg), backend_(std::move(backend)) {
  if (!backend_) throw std::invalid_argument("SlotL2Adapter: null backend");
  if (cfg_.slot_bytes == 0 || cfg_.capacity_slots == 0) {
    throw std::invalid_argument("SlotL2Adapter: slot_bytes/capacity_slots == 0");
  }
  free_slots_.reserve(static_cast<size_t>(cfg_.capacity_slots));
  for (uint64_t i = 0; i < cfg_.capacity_slots; ++i) {
    free_slots_.push_back(cfg_.capacity_slots - 1 - i);
  }
  worker_ = std::thread([this] { worker_main(); });
}

SlotL2Adapter::~SlotL2Adapter() { close(); }

void SlotL2Adapter::close() {
  std::lock_guard<std::mutex> close_lk(close_mu_);
  {
    std::lock_guard<std::mutex> lk(qmu_);
    closed_ = true;
  }
  qcv_.notify_all();
  idle_cv_.notify_all();
  if (worker_.joinable()) worker_.join();
}

L2TaskId SlotL2Adapter::enqueue(Task&& t) {
  std::lock_guard<std::mutex> lk(qmu_);
  if (closed_) throw std::runtime_error("L2 adapter closed");
  t.id = next_id_.fetch_add(1);
  const L2TaskId id = t.id;
  queue_.push_back(std::move(t));
  qcv_.notify_one();
  return id;
}

L2TaskId SlotL2Adapter::submit_store_task(const std::vector<ObjectKey>& keys,
                                          const std::vector<MemoryView>& objs) {
  if (keys.size() != objs.size()) {
    throw std::invalid_argument("submit_store_task: keys/objs size mismatch");
  }
  Task t;
  t.kind = Kind::Store;
  t.keys = keys;
  t.objs = objs;
  return enqueue(std::move(t));
}

L2TaskId SlotL2Adapter::submit_lookup_and_lock_task(
    const std::vector<ObjectKey>& keys) {
  Task t;
  t.kind = Kind::Lookup;
  t.keys = keys;
  return enqueue(std::move(t));
}

void SlotL2Adapter::submit_unlock(const std::vector<ObjectKey>& keys) {
  Task t;
  t.kind = Kind::Unlock;
  t.keys = keys;
  enqueue(std::move(t));
}

L2TaskId SlotL2Adapter::submit_load_task(const std::vector<ObjectKey>& keys,
                                         const std::vector<MemoryView>& objs) {
  if (keys.size() != objs.size()) {
    throw std::invalid_argument("submit_load_task: keys/objs size mismatch");
  }
  Task t;
  t.kind = Kind::Load;
  t.keys = keys;
  t.objs = objs;
  return enqueue(std::move(t));
}

std::vector<std::pair<L2TaskId, L2StoreResult>>
SlotL2Adapter::pop_completed_store_tasks() {
  std::lock_guard<std::mutex> lk(cmu_);
  std::vector<std::pair<L2TaskId, L2StoreResult>> out;
  out.swap(done_store_);
  return out;
}

bool SlotL2Adapter::query_lookup_and_lock_result(L2TaskId id, KeyBitmap* out) {
  std::lock_guard<std::mutex> lk(cmu_);
  auto it = done_lookup_.find(id);
  if (it == done_lookup_.end()) return false;
  if (out) *out = std::move(it->second);
  done_lookup_.erase(it);
  return true;
}

bool SlotL2Adapter::query_load_result(L2TaskId id, KeyBitmap* out) {
  std::lock_guard<std::mutex> lk(cmu_);
  auto it = done_load_.find(id);
  if (it == done_load_.end()) return false;
  if (out) *out = std::move(it->second);
  done_load_.erase(it);
  return true;
}

void SlotL2Adapter::worker_main() {
  for (;;) {
    Task t;
    {
      std::unique_lock<std::mutex> lk(qmu_);
      qcv_.wait(lk, [&] { return closed_ || !queue_.empty(); });
      if (closed_) return;
      t = std::move(queue_.front());
      queue_.pop_front();
      busy_ = true;
    }
    try {
      switch (t.kind) {
        case Kind::Store:
          run_store(t);
          break;
        case Kind::Lookup:
          run_lookup(t);
          break;
        case Kind::Load:
          run_load(t);
          break;
        case Kind::Unlock:
          run_unlock(t);
          break;
      }
    } catch (...) {
      // run_* publish failures themselves; anything escaping is a bug in a
      // backend. Never let it kill the worker (queued unlocks must still run).
    }
    {
      std::lock_guard<std::mutex> lk(qmu_);
      busy_ = false;
      if (queue_.empty()) idle_cv_.notify_all();
    }
  }
}

void SlotL2Adapter::sim_delay(uint64_t bytes) const {
  double us = static_cast<double>(cfg_.sim_latency_us);
  if (cfg_.sim_bandwidth_bytes_per_s > 0.0 && bytes > 0) {
    us += 1e6 * static_cast<double>(bytes) / cfg_.sim_bandwidth_bytes_per_s;
  }
  if (us > 0.0) {
    std::this_thread::sleep_for(
        std::chrono::microseconds(static_cast<int64_t>(us)));
  }
}

void SlotL2Adapter::run_store(Task& t) {
  L2StoreResult res;
  std::vector<ObjectKey> stored;
  uint64_t bytes = 0;
  {
    std::lock_guard<std::mutex> lk(mu_);
    stats_.store_tasks += 1;
    bool valid = true;
    for (const MemoryView& v : t.objs) {
      if (v.data == nullptr || v.nbytes != cfg_.slot_bytes) valid = false;
    }
    if (!valid) {
      stats_.store_failed += 1;
    } else {
      std::vector<size_t> pending;
      std::vector<uint64_t> slots;
      std::vector<MemoryView> views;
      std::unordered_set<ObjectKey, ObjectKeyHash> seen;
      for (size_t i = 0; i < t.keys.size(); ++i) {
        if (dir_.count(t.keys[i]) || !seen.insert(t.keys[i]).second) {
          stats_.duplicate_skips += 1;
          continue;
        }
        if (free_slots_.empty()) {
          stats_.capacity_skips += 1;
          continue;
        }
        slots.push_back(free_slots_.back());
        free_slots_.pop_back();
        views.push_back(t.objs[i]);
        pending.push_back(i);
      }
      bool wrote = true;
      if (!pending.empty()) {
        try {
          wrote = backend_->write_slots(slots.data(), views.data(), slots.size());
        } catch (...) {
          wrote = false;
        }
      }
      if (!wrote) {
        for (uint64_t s : slots) free_slots_.push_back(s);
        stats_.store_failed += 1;
      } else {
        for (size_t j = 0; j < pending.size(); ++j) {
          const ObjectKey& k = t.keys[pending[j]];
          Entry e;
          e.slot = slots[j];
          e.nbytes = cfg_.slot_bytes;
          dir_.emplace(k, e);
          bytes += e.nbytes;
          bytes_by_salt_[k.cache_salt] += e.nbytes;
          stored.push_back(k);
        }
        bytes_used_ += bytes;
        stats_.stored_objects += stored.size();
        res.ok = true;
        res.bytes_transferred = bytes;
        // Under mu_ so listeners observe stored/deleted in directory order.
        if (!stored.empty()) notify_stored(stored, bytes);
      }
    }
  }
  sim_delay(bytes);
  {
    std::lock_guard<std::mutex> lk(cmu_);
    done_store_.emplace_back(t.id, res);
  }
  store_notify_.notify();
}

void SlotL2Adapter::run_lookup(Task& t) {
  KeyBitmap bm(t.keys.size());
  std::vector<ObjectKey> hit_keys;
  {
    std::lock_guard<std::mutex> lk(mu_);
    stats_.lookup_tasks += 1;
    for (size_t i = 0; i < t.keys.size(); ++i) {
      auto it = dir_.find(t.keys[i]);
      if (it == dir_.end()) continue;
      it->second.locks += 1;
      bm.set(i);
      hit_keys.push_back(t.keys[i]);
    }
    stats_.lookup_hits += hit_keys.size();
  }
  sim_delay(0);
  {
    std::lock_guard<std::mutex> lk(cmu_);
    done_lookup_[t.id] = std::move(bm);
  }
  lookup_notify_.notify();
}

void SlotL2Adapter::run_load(Task& t) {
  KeyBitmap bm(t.keys.size());
  std::vector<ObjectKey> hit_keys;
  uint64_t bytes = 0;
  {
    std::lock_guard<std::mutex> lk(mu_);
    stats_.load_tasks += 1;
    std::vector<size_t> idx;
    std::vector<uint64_t> slots;
    std::vector<MemoryView> views;
    for (size_t i = 0; i < t.keys.size(); ++i) {
      auto it = dir_.find(t.keys[i]);
      if (it == dir_.end() || i >= t.objs.size() || t.objs[i].data == nullptr ||
          t.objs[i].nbytes != it->second.nbytes) {
        stats_.load_misses += 1;
        continue;
      }
      idx.push_back(i);
      slots.push_back(it->second.slot);
      views.push_back(t.objs[i]);
    }
    if (!idx.empty()) {
      bool ok = false;
      try {
        ok = backend_->read_slots(slots.data(), views.data(), idx.size());
      } catch (...) {
        ok = false;
      }
      if (ok) {
        for (size_t i : idx) {
          bm.set(i);
          hit_keys.push_back(t.keys[i]);
          bytes += t.objs[i].nbytes;
        }
        stats_.load_hits += idx.size();
      } else {
        stats_.load_misses += idx.size();
      }
    }
  }
  sim_delay(bytes);
  if (!hit_keys.empty()) notify_accessed(hit_keys);
  {
    std::lock_guard<std::mutex> lk(cmu_);
    done_load_[t.id] = std::move(bm);
  }
  load_notify_.notify();
}

void SlotL2Adapter::run_unlock(Task& t) {
  std::lock_guard<std::mutex> lk(mu_);
  for (const ObjectKey& k : t.keys) {
    auto it = dir_.find(k);
    if (it != dir_.end() && it->second.locks > 0) {
      it->second.locks -= 1;
      stats_.unlock_ops += 1;
    }
  }
}

size_t SlotL2Adapter::delete_keys(const std::vector<ObjectKey>& keys) {
  std::vector<ObjectKey> gone;
  uint64_t bytes = 0;
  {
    std::lock_guard<std::mutex> lk(mu_);
    for (const ObjectKey& k : keys) {
      auto it = dir_.find(k);
      if (it == dir_.end()) continue;
      if (it->second.locks > 0) {
        stats_.delete_skipped_locked += 1;
        continue;
      }
      free_slots_.push_back(it->second.slot);
      bytes += it->second.nbytes;
      auto sit = bytes_by_salt_.find(k.cache_salt);
      if (sit != bytes_by_salt_.end()) {
        sit->second -= std::min(sit->second, it->second.nbytes);
        if (sit->second == 0) bytes_by_salt_.erase(sit);
      }
      gone.push_back(k);
      dir_.erase(it);
    }
    bytes_used_ -= std::min(bytes_used_, bytes);
    stats_.deleted += gone.size();
    if (!gone.empty()) notify_deleted(gone, bytes);
  }
  return gone.size();
}

AdapterUsage SlotL2Adapter::get_usage() const {
  std::lock_guard<std::mutex> lk(mu_);
  AdapterUsage u;
  u.total_bytes_used = bytes_used_;
  u.total_capacity_bytes = cfg_.slot_bytes * cfg_.capacity_slots;
  for (const auto& kv : bytes_by_salt_) u.bytes_by_cache_salt.push_back(kv);
  std::sort(u.bytes_by_cache_salt.begin(), u.bytes_by_cache_salt.end());
  return u;
}

MemoryTags SlotL2Adapter::get_memory_tags() const {
  return backend_->memory_tags();
}

void SlotL2Adapter::register_listener(L2AdapterListener* listener) {
  if (!listener) return;
  std::lock_guard<std::mutex> lk(lmu_);
  listeners_.push_back(listener);
}

void SlotL2Adapter::unregister_listener(L2AdapterListener* listener) {
  std::lock_guard<std::mutex> lk(lmu_);
  listeners_.erase(std::remove(listeners_.begin(), listeners_.end(), listener),
                   listeners_.end());
}

// Callbacks run under lmu_ so unregister_listener() waits for in-flight ones.
// Listeners must be non-blocking and must not (un)register from a callback.
void SlotL2Adapter::notify_stored(const std::vector<ObjectKey>& keys,
                                  uint64_t bytes) {
  std::lock_guard<std::mutex> lk(lmu_);
  for (auto* l : listeners_) l->on_keys_stored(keys, bytes);
}
void SlotL2Adapter::notify_deleted(const std::vector<ObjectKey>& keys,
                                   uint64_t bytes) {
  std::lock_guard<std::mutex> lk(lmu_);
  for (auto* l : listeners_) l->on_keys_deleted(keys, bytes);
}
void SlotL2Adapter::notify_accessed(const std::vector<ObjectKey>& keys) {
  std::lock_guard<std::mutex> lk(lmu_);
  for (auto* l : listeners_) l->on_keys_accessed(keys);
}

SlotAdapterStats SlotL2Adapter::stats() const {
  std::lock_guard<std::mutex> lk(mu_);
  return stats_;
}

size_t SlotL2Adapter::stored_key_count() const {
  std::lock_guard<std::mutex> lk(mu_);
  return dir_.size();
}

size_t SlotL2Adapter::locked_key_count() const {
  std::lock_guard<std::mutex> lk(mu_);
  size_t n = 0;
  for (const auto& kv : dir_) n += kv.second.locks > 0 ? 1 : 0;
  return n;
}

bool SlotL2Adapter::contains(const ObjectKey& key) const {
  std::lock_guard<std::mutex> lk(mu_);
  return dir_.count(key) != 0;
}

bool SlotL2Adapter::wait_idle(int64_t timeout_ms) {
  std::unique_lock<std::mutex> lk(qmu_);
  return idle_cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&] {
    return closed_ || (queue_.empty() && !busy_);
  });
}

}  // namespace tiering
}  // namespace engine
}  // namespace iodirect
