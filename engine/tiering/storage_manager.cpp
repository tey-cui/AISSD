#include "iodirect/engine/tiering/storage_manager.hpp"

#include "iodirect/engine/tiering/chunking.hpp"
#include "time.hpp"

#include <cstring>
#include <sstream>
#include <stdexcept>

namespace iodirect {
namespace engine {
namespace tiering {

namespace {

uint32_t resolve_chunk_tokens(const ModelConfig& cfg, const TieringConfig& t) {
  if (cfg.block_size == 0) throw std::invalid_argument("block_size == 0");
  const uint32_t ct = t.resolved_chunk_tokens(cfg.block_size);
  if (ct % cfg.block_size != 0) {
    throw std::invalid_argument(
        "StorageManager: tier_chunk_tokens must be a multiple of block_size");
  }
  return ct;
}

std::shared_ptr<L2Adapter> require_l2(std::shared_ptr<L2Adapter> l2) {
  if (!l2) throw std::invalid_argument("StorageManager: null L2 adapter");
  return l2;
}

L1Config make_l1_cfg(uint64_t chunk_bytes, const StorageManagerConfig& s) {
  L1Config c;
  c.chunk_bytes = chunk_bytes;
  c.capacity_chunks = s.l1_capacity_chunks;
  c.write_lock_ttl_ms = s.l1_write_ttl_ms;
  c.read_lock_ttl_ms = s.l1_read_ttl_ms;
  return c;
}

void note(std::vector<TimelineEvent>* tl, Phase p, uint64_t t_ns,
          const std::string& d) {
  if (!tl) return;
  TimelineEvent ev;
  ev.phase = p;
  ev.t_ns = t_ns;
  ev.detail = d;
  tl->push_back(std::move(ev));
}

}  // namespace

StorageManager::StorageManager(const ModelConfig& cfg, const TieringConfig& tcfg,
                               const StorageManagerConfig& scfg,
                               std::shared_ptr<L2Adapter> l2)
    : cfg_(cfg),
      tcfg_(tcfg),
      scfg_(scfg),
      l2_(require_l2(std::move(l2))),
      chunk_tokens_(resolve_chunk_tokens(cfg, tcfg)),
      pages_per_chunk_(chunk_tokens_ / cfg.block_size),
      chunk_bytes_(static_cast<uint64_t>(pages_per_chunk_) * block_bytes(cfg)),
      l1_(make_l1_cfg(chunk_bytes_, scfg)),
      eviction_(l1_, l2_, scfg.eviction),
      store_(l1_, l2_, scfg.store),
      prefetch_(l1_, l2_, scfg.prefetch) {
  store_.start();
  prefetch_.start();
  if (scfg_.eviction_thread) eviction_.start();
}

StorageManager::~StorageManager() { shutdown(); }

void StorageManager::shutdown() {
  {
    std::lock_guard<std::mutex> lk(shut_mu_);
    if (shut_) return;
    shut_ = true;
  }
  eviction_.stop();
  prefetch_.stop(scfg_.shutdown_drain_ms);
  const bool drained = store_.flush(scfg_.shutdown_drain_ms);
  store_.stop(scfg_.shutdown_drain_ms);
  // L1 buffers are referenced by queued adapter tasks; if they did not drain,
  // closing the adapter is the only way to make freeing L1 safe.
  if (!drained) l2_->close();
}

std::vector<ObjectKey> StorageManager::chunk_keys(
    const std::vector<uint32_t>& tokens) const {
  return make_chunk_keys(tokens, chunk_tokens_, tcfg_.model_id, tcfg_.cache_salt);
}

PrefetchId StorageManager::submit_prefetch(const std::vector<uint32_t>& tokens,
                                           PrefetchLockMode mode) {
  return prefetch_.submit(chunk_keys(tokens), mode);
}

PrefetchResult StorageManager::wait_prefetch(PrefetchId id) {
  PrefetchResult r;
  if (!prefetch_.wait(id, scfg_.prefetch.request_timeout_ms + 5000, &r)) {
    throw std::runtime_error("StorageManager: prefetch wait timed out");
  }
  return r;
}

void StorageManager::release(PrefetchResult& res) {
  if (!res.tickets.empty()) {
    l1_.finish_read(res.keys, res.tickets);
  }
  res.tickets.clear();
  res.views.clear();
  res.keys.clear();
}

uint32_t StorageManager::retrieve(PrefetchResult& res, KvPageManager& pages,
                                  uint32_t req_id,
                                  std::vector<TimelineEvent>* timeline) {
  const uint64_t t0 = mono_ns();
  const uint32_t n = static_cast<uint32_t>(res.views.size());
  const uint32_t page_bytes = block_bytes(cfg_);
  for (uint32_t c = 0; c < n; ++c) {
    for (uint32_t j = 0; j < pages_per_chunk_; ++j) {
      std::memcpy(pages.virt_data(req_id, c * pages_per_chunk_ + j),
                  static_cast<const uint8_t*>(res.views[c].data) +
                      static_cast<uint64_t>(j) * page_bytes,
                  page_bytes);
    }
  }
  release(res);
  std::ostringstream oss;
  oss << "tier retrieve L1->pages: " << n << "/" << res.requested_chunks
      << " chunk(s) (l1_hit=" << res.l1_hit_chunks << " l2_loaded="
      << res.l2_hit_chunks << " failed=" << res.failed_chunks
      << " truncated=" << res.truncated_chunks << ")"
      << (res.timed_out ? " [prefetch timed out]" : "")
      << (res.error ? " [adapter error]" : "");
  note(timeline, Phase::TierLoad, mono_ns() - t0, oss.str());
  return n;
}

AdmitResult StorageManager::admit(const std::vector<uint32_t>& tokens,
                                  uint32_t from_chunk, KvPageManager& pages,
                                  uint32_t req_id,
                                  std::vector<TimelineEvent>* timeline) {
  const uint64_t t0 = mono_ns();
  AdmitResult out;
  const std::vector<ObjectKey> all = chunk_keys(tokens);
  if (from_chunk >= all.size()) return out;
  std::vector<ObjectKey> keys(all.begin() + from_chunk, all.end());

  auto grants = l1_.reserve_write(keys);
  size_t oom = 0;
  for (const auto& g : grants) oom += g.status == L1Status::OutOfMemory ? 1 : 0;
  if (oom) {
    eviction_.evict_l1_now(oom);
    std::vector<size_t> idx;
    std::vector<ObjectKey> retry;
    for (size_t i = 0; i < grants.size(); ++i) {
      if (grants[i].status == L1Status::OutOfMemory) {
        idx.push_back(i);
        retry.push_back(keys[i]);
      }
    }
    const auto again = l1_.reserve_write(retry);
    for (size_t j = 0; j < idx.size(); ++j) grants[idx[j]] = again[j];
  }

  const uint32_t page_bytes = block_bytes(cfg_);
  std::vector<ObjectKey> done_keys;
  std::vector<uint64_t> tickets;
  for (size_t i = 0; i < keys.size(); ++i) {
    if (grants[i].status == L1Status::AlreadyExists) {
      out.already_present += 1;
      continue;
    }
    if (!grants[i].ok()) {
      out.skipped_oom += 1;
      continue;
    }
    for (uint32_t j = 0; j < pages_per_chunk_; ++j) {
      const uint32_t virt =
          (from_chunk + static_cast<uint32_t>(i)) * pages_per_chunk_ + j;
      std::memcpy(static_cast<uint8_t*>(grants[i].view.data) +
                      static_cast<uint64_t>(j) * page_bytes,
                  pages.virt_data(req_id, virt), page_bytes);
    }
    done_keys.push_back(keys[i]);
    tickets.push_back(grants[i].ticket);
  }
  if (!done_keys.empty()) {
    const auto st = l1_.finish_write(done_keys, tickets);
    for (L1Status s : st) out.admitted += s == L1Status::Ok ? 1 : 0;
    eviction_.kick();
  }

  std::ostringstream oss;
  oss << "tier admit pages->L1: " << out.admitted << " new chunk(s) (already_in_l1="
      << out.already_present << " skipped_oom=" << out.skipped_oom
      << "); L2 push is async (StoreController)";
  note(timeline, Phase::TierStore, mono_ns() - t0, oss.str());
  return out;
}

bool StorageManager::flush(int64_t timeout_ms) { return store_.flush(timeout_ms); }

}  // namespace tiering
}  // namespace engine
}  // namespace iodirect
