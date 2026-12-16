#include "iodirect/engine/tiering/l1_manager.hpp"

#include <algorithm>
#include <chrono>
#include <stdexcept>

namespace iodirect {
namespace engine {
namespace tiering {

L1Manager::L1Manager(const L1Config& cfg) : cfg_(cfg) {
  if (cfg_.chunk_bytes == 0 || cfg_.capacity_chunks == 0) {
    throw std::invalid_argument("L1Manager: chunk_bytes/capacity_chunks == 0");
  }
  if (!cfg_.now_ms) {
    cfg_.now_ms = [] {
      return static_cast<uint64_t>(
          std::chrono::duration_cast<std::chrono::milliseconds>(
              std::chrono::steady_clock::now().time_since_epoch())
              .count());
    };
  }
  storage_.assign(static_cast<size_t>(cfg_.chunk_bytes * cfg_.capacity_chunks), 0);
  free_slots_.reserve(static_cast<size_t>(cfg_.capacity_chunks));
  for (uint64_t i = 0; i < cfg_.capacity_chunks; ++i) {
    free_slots_.push_back(cfg_.capacity_chunks - 1 - i);
  }
}

uint64_t L1Manager::now() const { return cfg_.now_ms(); }

MemoryView L1Manager::view_of(const Obj& o) {
  return {storage_.data() + o.slot * cfg_.chunk_bytes, cfg_.chunk_bytes};
}

void L1Manager::remove_locked(Map::iterator it) {
  if (it->second.lru_seq) lru_.erase(it->second.lru_seq);
  free_slots_.push_back(it->second.slot);
  objs_.erase(it);
}

void L1Manager::touch_locked(Obj& o, const ObjectKey& k) {
  if (o.lru_seq) lru_.erase(o.lru_seq);
  o.lru_seq = ++seq_;
  lru_[o.lru_seq] = k;
}

bool L1Manager::expire_locked(Map::iterator it, uint64_t t) {
  Obj& o = it->second;
  if (o.state == L1State::WriteLocked) {
    if (t >= o.write_deadline) {
      stats_.write_lock_lapsed += 1;
      remove_locked(it);
      return true;
    }
    return false;
  }
  if (!o.readers.empty()) {
    const size_t before = o.readers.size();
    o.readers.erase(std::remove_if(o.readers.begin(), o.readers.end(),
                                   [&](const Reader& r) { return t >= r.deadline; }),
                    o.readers.end());
    stats_.read_lock_lapsed += before - o.readers.size();
    if (o.readers.empty() && o.state == L1State::ReadLocked) {
      o.state = L1State::Ready;
    }
  }
  return false;
}

bool L1Manager::evictable_locked(const Obj& o) const {
  return o.state == L1State::Ready && o.readers.empty() && !o.store_pending;
}

void L1Manager::set_store_tracking(bool on) {
  std::lock_guard<std::mutex> lk(mu_);
  track_store_ = on;
}

void L1Manager::add_write_listener(L1WriteListener* l) {
  if (!l) return;
  std::lock_guard<std::mutex> lk(lmu_);
  listeners_.push_back(l);
}

void L1Manager::remove_write_listener(L1WriteListener* l) {
  std::lock_guard<std::mutex> lk(lmu_);
  listeners_.erase(std::remove(listeners_.begin(), listeners_.end(), l),
                   listeners_.end());
}

std::vector<L1Grant> L1Manager::reserve_write(
    const std::vector<ObjectKey>& keys) {
  std::vector<L1Grant> out(keys.size());
  std::lock_guard<std::mutex> lk(mu_);
  const uint64_t t = now();
  for (size_t i = 0; i < keys.size(); ++i) {
    auto it = objs_.find(keys[i]);
    if (it != objs_.end() && expire_locked(it, t)) it = objs_.end();
    if (it != objs_.end()) {
      out[i].status = L1Status::AlreadyExists;
      continue;
    }
    if (free_slots_.empty()) {
      out[i].status = L1Status::OutOfMemory;
      stats_.oom += 1;
      continue;
    }
    Obj o;
    o.slot = free_slots_.back();
    free_slots_.pop_back();
    o.state = L1State::WriteLocked;
    o.write_ticket = next_ticket_++;
    o.write_deadline = t + static_cast<uint64_t>(cfg_.write_lock_ttl_ms);
    out[i].status = L1Status::Ok;
    out[i].ticket = o.write_ticket;
    out[i].view = view_of(o);
    objs_.emplace(keys[i], std::move(o));
    stats_.write_reserved += 1;
  }
  return out;
}

std::vector<L1Status> L1Manager::finish_write(
    const std::vector<ObjectKey>& keys, const std::vector<uint64_t>& tickets,
    bool from_l2) {
  if (keys.size() != tickets.size()) {
    throw std::invalid_argument("finish_write: keys/tickets mismatch");
  }
  std::vector<L1Status> out(keys.size(), L1Status::NotFound);
  std::vector<ObjectKey> done;
  {
    std::lock_guard<std::mutex> lk(mu_);
    const uint64_t t = now();
    for (size_t i = 0; i < keys.size(); ++i) {
      auto it = objs_.find(keys[i]);
      if (it != objs_.end() && expire_locked(it, t)) it = objs_.end();
      if (it == objs_.end()) {
        out[i] = L1Status::Stale;
        stats_.stale_ops += 1;
        continue;
      }
      Obj& o = it->second;
      if (o.state != L1State::WriteLocked || o.write_ticket != tickets[i]) {
        out[i] = L1Status::Stale;
        stats_.stale_ops += 1;
        continue;
      }
      o.state = L1State::Ready;
      o.write_ticket = 0;
      o.store_pending = track_store_ && !from_l2;
      touch_locked(o, keys[i]);
      out[i] = L1Status::Ok;
      stats_.write_finished += 1;
      if (!from_l2) done.push_back(keys[i]);
    }
  }
  if (!done.empty()) {
    std::vector<L1WriteListener*> ls;
    {
      std::lock_guard<std::mutex> lk(lmu_);
      ls = listeners_;
    }
    for (auto* l : ls) l->on_write_finished(done);
  }
  return out;
}

L1Grant L1Manager::finish_write_and_read(const ObjectKey& key,
                                         uint64_t write_ticket, bool from_l2) {
  L1Grant g;
  {
    std::lock_guard<std::mutex> lk(mu_);
    const uint64_t t = now();
    auto it = objs_.find(key);
    if (it != objs_.end() && expire_locked(it, t)) it = objs_.end();
    if (it == objs_.end() || it->second.state != L1State::WriteLocked ||
        it->second.write_ticket != write_ticket) {
      g.status = L1Status::Stale;
      stats_.stale_ops += 1;
      return g;
    }
    Obj& o = it->second;
    o.write_ticket = 0;
    o.store_pending = track_store_ && !from_l2;
    const uint64_t rt = next_ticket_++;
    o.readers.push_back({rt, t + static_cast<uint64_t>(cfg_.read_lock_ttl_ms)});
    o.state = L1State::ReadLocked;
    touch_locked(o, key);
    stats_.write_finished += 1;
    stats_.read_reserved += 1;
    g.status = L1Status::Ok;
    g.ticket = rt;
    g.view = view_of(o);
  }
  if (!from_l2) {
    std::vector<L1WriteListener*> ls;
    {
      std::lock_guard<std::mutex> lk(lmu_);
      ls = listeners_;
    }
    for (auto* l : ls) l->on_write_finished({key});
  }
  return g;
}

L1Status L1Manager::abort_write(const ObjectKey& key, uint64_t ticket) {
  std::lock_guard<std::mutex> lk(mu_);
  auto it = objs_.find(key);
  if (it != objs_.end() && expire_locked(it, now())) return L1Status::Stale;
  if (it == objs_.end()) return L1Status::NotFound;
  if (it->second.state != L1State::WriteLocked ||
      it->second.write_ticket != ticket) {
    stats_.stale_ops += 1;
    return L1Status::Stale;
  }
  remove_locked(it);
  stats_.write_aborted += 1;
  return L1Status::Ok;
}

std::vector<L1Grant> L1Manager::reserve_read(
    const std::vector<ObjectKey>& keys) {
  std::vector<L1Grant> out(keys.size());
  std::lock_guard<std::mutex> lk(mu_);
  const uint64_t t = now();
  for (size_t i = 0; i < keys.size(); ++i) {
    auto it = objs_.find(keys[i]);
    if (it != objs_.end() && expire_locked(it, t)) it = objs_.end();
    if (it == objs_.end()) {
      out[i].status = L1Status::NotFound;
      continue;
    }
    Obj& o = it->second;
    if (o.state == L1State::WriteLocked) {
      out[i].status = L1Status::NotReady;
      continue;
    }
    const uint64_t rt = next_ticket_++;
    o.readers.push_back({rt, t + static_cast<uint64_t>(cfg_.read_lock_ttl_ms)});
    o.state = L1State::ReadLocked;
    touch_locked(o, keys[i]);
    out[i].status = L1Status::Ok;
    out[i].ticket = rt;
    out[i].view = view_of(o);
    stats_.read_reserved += 1;
  }
  return out;
}

std::vector<L1Status> L1Manager::finish_read(
    const std::vector<ObjectKey>& keys, const std::vector<uint64_t>& tickets) {
  if (keys.size() != tickets.size()) {
    throw std::invalid_argument("finish_read: keys/tickets mismatch");
  }
  std::vector<L1Status> out(keys.size(), L1Status::Stale);
  std::lock_guard<std::mutex> lk(mu_);
  const uint64_t t = now();
  for (size_t i = 0; i < keys.size(); ++i) {
    auto it = objs_.find(keys[i]);
    if (it == objs_.end()) {
      stats_.stale_ops += 1;
      continue;
    }
    if (expire_locked(it, t)) {
      stats_.stale_ops += 1;
      continue;
    }
    Obj& o = it->second;
    auto r = std::find_if(o.readers.begin(), o.readers.end(),
                          [&](const Reader& x) { return x.ticket == tickets[i]; });
    if (r == o.readers.end()) {
      stats_.stale_ops += 1;
      continue;
    }
    o.readers.erase(r);
    if (o.readers.empty() && o.state == L1State::ReadLocked) {
      o.state = L1State::Ready;
    }
    out[i] = L1Status::Ok;
    stats_.read_finished += 1;
  }
  return out;
}

std::vector<ObjectKey> L1Manager::evict(const std::vector<ObjectKey>& keys) {
  std::vector<ObjectKey> gone;
  std::lock_guard<std::mutex> lk(mu_);
  const uint64_t t = now();
  for (const ObjectKey& k : keys) {
    auto it = objs_.find(k);
    if (it == objs_.end()) continue;
    if (expire_locked(it, t)) continue;
    if (!evictable_locked(it->second)) continue;
    remove_locked(it);
    stats_.evicted += 1;
    gone.push_back(k);
  }
  return gone;
}

std::vector<ObjectKey> L1Manager::evict_lru(size_t n) {
  std::vector<ObjectKey> gone;
  std::lock_guard<std::mutex> lk(mu_);
  const uint64_t t = now();
  for (auto lit = lru_.begin(); lit != lru_.end() && gone.size() < n;) {
    const ObjectKey k = lit->second;
    auto it = objs_.find(k);
    ++lit;  // remove_locked erases the lru entry; advance first
    if (it == objs_.end()) continue;
    if (expire_locked(it, t)) continue;
    if (!evictable_locked(it->second)) continue;
    remove_locked(it);
    stats_.evicted += 1;
    gone.push_back(k);
  }
  return gone;
}

void L1Manager::clear_store_pending(const std::vector<ObjectKey>& keys) {
  std::lock_guard<std::mutex> lk(mu_);
  for (const ObjectKey& k : keys) {
    auto it = objs_.find(k);
    if (it != objs_.end()) it->second.store_pending = false;
  }
}

void L1Manager::sweep() {
  std::lock_guard<std::mutex> lk(mu_);
  const uint64_t t = now();
  for (auto it = objs_.begin(); it != objs_.end();) {
    auto cur = it++;
    expire_locked(cur, t);
  }
}

L1State L1Manager::state_of(const ObjectKey& key) const {
  std::lock_guard<std::mutex> lk(mu_);
  auto it = objs_.find(key);
  return it == objs_.end() ? L1State::None : it->second.state;
}

size_t L1Manager::object_count() const {
  std::lock_guard<std::mutex> lk(mu_);
  return objs_.size();
}

size_t L1Manager::used_chunks() const {
  std::lock_guard<std::mutex> lk(mu_);
  return static_cast<size_t>(cfg_.capacity_chunks) - free_slots_.size();
}

size_t L1Manager::locked_count() const {
  std::lock_guard<std::mutex> lk(mu_);
  size_t n = 0;
  for (const auto& kv : objs_) {
    n += (kv.second.state == L1State::WriteLocked ||
          kv.second.state == L1State::ReadLocked)
             ? 1
             : 0;
  }
  return n;
}

size_t L1Manager::read_lock_count() const {
  std::lock_guard<std::mutex> lk(mu_);
  size_t n = 0;
  for (const auto& kv : objs_) n += kv.second.readers.size();
  return n;
}

size_t L1Manager::store_pending_count() const {
  std::lock_guard<std::mutex> lk(mu_);
  size_t n = 0;
  for (const auto& kv : objs_) n += kv.second.store_pending ? 1 : 0;
  return n;
}

size_t L1Manager::evictable_count() const {
  std::lock_guard<std::mutex> lk(mu_);
  size_t n = 0;
  for (const auto& kv : objs_) n += evictable_locked(kv.second) ? 1 : 0;
  return n;
}

double L1Manager::used_fraction() const {
  return static_cast<double>(used_chunks()) /
         static_cast<double>(cfg_.capacity_chunks);
}

L1Stats L1Manager::stats() const {
  std::lock_guard<std::mutex> lk(mu_);
  return stats_;
}

}  // namespace tiering
}  // namespace engine
}  // namespace iodirect
