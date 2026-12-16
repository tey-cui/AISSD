#pragma once

// KvTierManager: synchronous facade that moves *tier chunks* of KV between the
// engine's KvPageManager (L0/L1 host staging) and an L2Adapter.
//
//   tier chunk  = tier_chunk_tokens tokens = pages_per_chunk engine pages
//   (tier_chunk_tokens is independent of block_size; v1 requires it to be a
//    multiple so a chunk is exactly N whole pages — the partial tail chunk of
//    a prompt is never stored, matching prefix-only semantics.)
//
// Flow (prefix policy only, one object group, one rank):
//   lookup_prefix()   -> lookup_and_lock for every full chunk of the prompt;
//                        hit = leading run of found keys; locks beyond the hit
//                        run are released immediately.
//   retrieve_prefix() -> load hit chunks into caller pages, then unlock all.
//   store_chunks()    -> pack pages into chunk buffers and store new chunks.
//
// This is the "minimal sync controller" slice. LMCache's L1 manager (object
// state machine, TTL locks) and async Store/Prefetch/Eviction controllers are
// not part of this cut; the host KvPageManager pages act as the only L1.

#include "iodirect/engine/kv_page_manager.hpp"
#include "iodirect/engine/tiering/l2_adapter.hpp"
#include "iodirect/engine/types.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace iodirect {
namespace engine {
namespace tiering {

struct TieringConfig {
  // 0 => 2 * block_size. Must be a multiple of block_size (v1).
  uint32_t tier_chunk_tokens = 0;
  uint32_t model_id = 1;
  std::string cache_salt = "default";
  int64_t io_timeout_ms = 10000;

  uint32_t resolved_chunk_tokens(uint32_t block_size) const {
    return tier_chunk_tokens ? tier_chunk_tokens : 2u * block_size;
  }
};

struct TierStats {
  uint64_t lookups = 0;
  uint64_t lookup_chunks = 0;
  uint64_t hit_chunks = 0;
  uint64_t retrieved_chunks = 0;
  uint64_t retrieve_failures = 0;  // chunks that were hit but failed to load
  uint64_t store_calls = 0;
  uint64_t stored_chunks = 0;      // really written (dups/capacity excluded)
  uint64_t store_failures = 0;
  uint64_t stored_bytes = 0;
  uint64_t loaded_bytes = 0;
};

class KvTierManager {
 public:
  struct Lookup {
    std::vector<ObjectKey> keys;  // one per full chunk of the prompt
    uint32_t hit_chunks = 0;      // leading chunks found *and still locked*
  };

  KvTierManager(const ModelConfig& cfg, const TieringConfig& tcfg,
                std::shared_ptr<L2Adapter> l2);

  uint32_t chunk_tokens() const { return chunk_tokens_; }
  uint32_t pages_per_chunk() const { return pages_per_chunk_; }
  uint64_t chunk_bytes() const { return chunk_bytes_; }
  L2Adapter& l2() { return *l2_; }
  const TierStats& stats() const { return stats_; }

  // Keys for the full chunks of `tokens` (rolling prefix hash).
  std::vector<ObjectKey> chunk_keys(const std::vector<uint32_t>& tokens) const;

  Lookup lookup_prefix(const std::vector<uint32_t>& tokens,
                       std::vector<TimelineEvent>* timeline = nullptr);

  // Pages [0, hit_chunks * pages_per_chunk) of `req_id` must already be mapped
  // (KvPageManager::step). Returns chunks restored; always releases the locks
  // taken by lookup_prefix().
  uint32_t retrieve_prefix(const Lookup& lookup, KvPageManager& pages,
                           uint32_t req_id,
                           std::vector<TimelineEvent>* timeline = nullptr);

  // Release locks without loading (e.g. request rejected after lookup).
  void abandon(const Lookup& lookup);

  // Stores full chunks [from_chunk, n_full_chunks). Returns chunks written.
  uint32_t store_chunks(const std::vector<uint32_t>& tokens, uint32_t from_chunk,
                        KvPageManager& pages, uint32_t req_id,
                        std::vector<TimelineEvent>* timeline = nullptr);

 private:
  L2StoreResult wait_store(L2TaskId id);
  KeyBitmap wait_lookup(L2TaskId id);
  KeyBitmap wait_load(L2TaskId id);

  ModelConfig cfg_;
  TieringConfig tcfg_;
  std::shared_ptr<L2Adapter> l2_;
  uint32_t chunk_tokens_ = 0;
  uint32_t pages_per_chunk_ = 0;
  uint64_t chunk_bytes_ = 0;
  TierStats stats_;
  std::unordered_map<L2TaskId, L2StoreResult> store_done_;
};

}  // namespace tiering
}  // namespace engine
}  // namespace iodirect
