#include "iodirect/engine/tiering/kv_tier_manager.hpp"

#include "time.hpp"

#include <chrono>
#include <cstring>
#include <sstream>
#include <stdexcept>

namespace iodirect {
namespace engine {
namespace tiering {

namespace {

void note(std::vector<TimelineEvent>* tl, Phase phase, uint64_t t_ns,
          const std::string& detail) {
  if (!tl) return;
  TimelineEvent ev;
  ev.phase = phase;
  ev.t_ns = t_ns;
  ev.detail = detail;
  tl->push_back(std::move(ev));
}

}  // namespace

KvTierManager::KvTierManager(const ModelConfig& cfg, const TieringConfig& tcfg,
                             std::shared_ptr<L2Adapter> l2)
    : cfg_(cfg), tcfg_(tcfg), l2_(std::move(l2)) {
  if (!l2_) throw std::invalid_argument("KvTierManager: null L2 adapter");
  if (cfg_.block_size == 0) throw std::invalid_argument("block_size == 0");
  chunk_tokens_ = tcfg_.resolved_chunk_tokens(cfg_.block_size);
  if (chunk_tokens_ % cfg_.block_size != 0) {
    throw std::invalid_argument(
        "KvTierManager: tier_chunk_tokens must be a multiple of block_size");
  }
  pages_per_chunk_ = chunk_tokens_ / cfg_.block_size;
  chunk_bytes_ = static_cast<uint64_t>(pages_per_chunk_) * block_bytes(cfg_);
}

std::vector<ObjectKey> KvTierManager::chunk_keys(
    const std::vector<uint32_t>& tokens) const {
  std::vector<ObjectKey> keys;
  const size_t n_full = tokens.size() / chunk_tokens_;
  uint64_t h = prefix_hash_seed(tcfg_.model_id);
  size_t t = 0;
  for (size_t c = 0; c < n_full; ++c) {
    for (uint32_t i = 0; i < chunk_tokens_; ++i, ++t) {
      h = prefix_hash_extend(h, tokens[t]);
    }
    ObjectKey k;
    k.hash = h;
    k.chunk_tokens = chunk_tokens_;
    k.model_id = tcfg_.model_id;
    k.cache_salt = tcfg_.cache_salt;
    keys.push_back(std::move(k));
  }
  return keys;
}

L2StoreResult KvTierManager::wait_store(L2TaskId id) {
  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(tcfg_.io_timeout_ms);
  for (;;) {
    auto it = store_done_.find(id);
    if (it != store_done_.end()) {
      const L2StoreResult r = it->second;
      store_done_.erase(it);
      return r;
    }
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                          deadline - std::chrono::steady_clock::now())
                          .count();
    if (left <= 0) throw std::runtime_error("tier: store task timed out");
    l2_->store_notify().wait(left);
    l2_->store_notify().consume();
    for (auto& kv : l2_->pop_completed_store_tasks()) {
      store_done_[kv.first] = kv.second;
    }
  }
}

KeyBitmap KvTierManager::wait_lookup(L2TaskId id) {
  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(tcfg_.io_timeout_ms);
  KeyBitmap bm;
  for (;;) {
    if (l2_->query_lookup_and_lock_result(id, &bm)) return bm;
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                          deadline - std::chrono::steady_clock::now())
                          .count();
    if (left <= 0) throw std::runtime_error("tier: lookup task timed out");
    l2_->lookup_notify().wait(left);
    l2_->lookup_notify().consume();
  }
}

KeyBitmap KvTierManager::wait_load(L2TaskId id) {
  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(tcfg_.io_timeout_ms);
  KeyBitmap bm;
  for (;;) {
    if (l2_->query_load_result(id, &bm)) return bm;
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                          deadline - std::chrono::steady_clock::now())
                          .count();
    if (left <= 0) throw std::runtime_error("tier: load task timed out");
    l2_->load_notify().wait(left);
    l2_->load_notify().consume();
  }
}

KvTierManager::Lookup KvTierManager::lookup_prefix(
    const std::vector<uint32_t>& tokens, std::vector<TimelineEvent>* timeline) {
  const uint64_t t0 = mono_ns();
  Lookup out;
  out.keys = chunk_keys(tokens);
  stats_.lookups += 1;
  stats_.lookup_chunks += out.keys.size();
  if (out.keys.empty()) {
    note(timeline, Phase::TierLookup, mono_ns() - t0,
         "tier lookup: prompt shorter than one tier chunk (" +
             std::to_string(chunk_tokens_) + " tokens) — skipped");
    return out;
  }

  KeyBitmap bm;
  try {
    bm = wait_lookup(l2_->submit_lookup_and_lock_task(out.keys));
  } catch (...) {
    // FIFO worker: this unlock lands after the (possibly late) lookup.
    l2_->submit_unlock(out.keys);
    throw;
  }

  const size_t hit = bm.prefix_run();
  // Every locked cell the prefix plan does not use must be released now.
  std::vector<ObjectKey> stray;
  for (size_t i = hit; i < out.keys.size(); ++i) {
    if (bm.test(i)) stray.push_back(out.keys[i]);
  }
  if (!stray.empty()) l2_->submit_unlock(stray);

  out.hit_chunks = static_cast<uint32_t>(hit);
  stats_.hit_chunks += hit;

  std::ostringstream oss;
  oss << "tier lookup_and_lock: " << out.keys.size() << " chunk(s) of "
      << chunk_tokens_ << " tokens, prefix hit=" << hit << " (" << bm.count()
      << " found, " << stray.size() << " beyond-prefix lock(s) released)";
  note(timeline, Phase::TierLookup, mono_ns() - t0, oss.str());
  return out;
}

void KvTierManager::abandon(const Lookup& lookup) {
  if (lookup.hit_chunks == 0) return;
  std::vector<ObjectKey> keys(lookup.keys.begin(),
                              lookup.keys.begin() + lookup.hit_chunks);
  l2_->submit_unlock(keys);
}

uint32_t KvTierManager::retrieve_prefix(const Lookup& lookup,
                                        KvPageManager& pages, uint32_t req_id,
                                        std::vector<TimelineEvent>* timeline) {
  if (lookup.hit_chunks == 0) return 0;
  const uint64_t t0 = mono_ns();
  const size_t n = lookup.hit_chunks;
  std::vector<ObjectKey> keys(lookup.keys.begin(), lookup.keys.begin() + n);

  std::vector<uint8_t> staging(n * static_cast<size_t>(chunk_bytes_));
  std::vector<MemoryView> views(n);
  for (size_t c = 0; c < n; ++c) {
    views[c] = {staging.data() + c * chunk_bytes_, chunk_bytes_};
  }

  KeyBitmap bm;
  try {
    bm = wait_load(l2_->submit_load_task(keys, views));
  } catch (...) {
    l2_->submit_unlock(keys);
    throw;
  }
  l2_->submit_unlock(keys);

  const size_t ok = bm.prefix_run();
  const uint32_t page_bytes = block_bytes(cfg_);
  for (size_t c = 0; c < ok; ++c) {
    for (uint32_t j = 0; j < pages_per_chunk_; ++j) {
      const uint32_t virt = static_cast<uint32_t>(c) * pages_per_chunk_ + j;
      std::memcpy(pages.virt_data(req_id, virt),
                  staging.data() + c * chunk_bytes_ +
                      static_cast<uint64_t>(j) * page_bytes,
                  page_bytes);
    }
  }
  stats_.retrieved_chunks += ok;
  stats_.retrieve_failures += n - ok;
  stats_.loaded_bytes += ok * chunk_bytes_;

  std::ostringstream oss;
  oss << "tier load L2->host: " << ok << "/" << n << " chunk(s), "
      << ok * chunk_bytes_ << " bytes (" << pages_per_chunk_
      << " page(s)/chunk, adapter-owned buffers released)";
  note(timeline, Phase::TierLoad, mono_ns() - t0, oss.str());
  return static_cast<uint32_t>(ok);
}

uint32_t KvTierManager::store_chunks(const std::vector<uint32_t>& tokens,
                                     uint32_t from_chunk, KvPageManager& pages,
                                     uint32_t req_id,
                                     std::vector<TimelineEvent>* timeline) {
  const uint64_t t0 = mono_ns();
  std::vector<ObjectKey> all = chunk_keys(tokens);
  if (from_chunk >= all.size()) return 0;
  const size_t n = all.size() - from_chunk;
  std::vector<ObjectKey> keys(all.begin() + from_chunk, all.end());

  std::vector<uint8_t> staging(n * static_cast<size_t>(chunk_bytes_));
  std::vector<MemoryView> views(n);
  const uint32_t page_bytes = block_bytes(cfg_);
  for (size_t c = 0; c < n; ++c) {
    views[c] = {staging.data() + c * chunk_bytes_, chunk_bytes_};
    for (uint32_t j = 0; j < pages_per_chunk_; ++j) {
      const uint32_t virt =
          (from_chunk + static_cast<uint32_t>(c)) * pages_per_chunk_ + j;
      std::memcpy(staging.data() + c * chunk_bytes_ +
                      static_cast<uint64_t>(j) * page_bytes,
                  pages.virt_data(req_id, virt), page_bytes);
    }
  }

  stats_.store_calls += 1;
  const L2StoreResult r = wait_store(l2_->submit_store_task(keys, views));
  uint32_t written = 0;
  if (r.ok) {
    written = static_cast<uint32_t>(r.bytes_transferred / chunk_bytes_);
    stats_.stored_chunks += written;
    stats_.stored_bytes += r.bytes_transferred;
  } else {
    stats_.store_failures += 1;
  }

  std::ostringstream oss;
  oss << "tier store host->L2: " << (r.ok ? "ok" : "FAILED") << ", " << written
      << "/" << n << " new chunk(s) written (" << r.bytes_transferred
      << " bytes; duplicates/capacity-skipped not counted)";
  note(timeline, Phase::TierStore, mono_ns() - t0, oss.str());
  return written;
}

}  // namespace tiering
}  // namespace engine
}  // namespace iodirect
