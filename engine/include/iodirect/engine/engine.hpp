#pragma once

// Minimal vLLM-like engine with vAttention-inspired page management:
// virtual-contiguous KV per req_id + lazy physical map via KvPageManager.
// Prefill/decode IO still goes through KvIoConnector → gpu_sim LocalSlab.

#include "iodirect/engine/fake_model.hpp"
#include "iodirect/engine/kv_connector.hpp"
#include "iodirect/engine/kv_page_manager.hpp"
#include "iodirect/engine/tiering/kv_tier_manager.hpp"
#include "iodirect/engine/tiering/storage_manager.hpp"
#include "iodirect/engine/types.hpp"

#include <cstdint>
#include <memory>
#include <vector>

namespace iodirect {
namespace engine {

struct EngineResult {
  std::vector<uint32_t> output_tokens;
  std::vector<TimelineEvent> timeline;
  uint32_t blocks_used = 0;       // physical pages mapped at end
  uint32_t virt_pages_span = 0;   // virtual contiguous span
  uint32_t req_id = 0;
  uint32_t map_calls = 0;
  uint32_t deferred_reuse_hits = 0;
  uint64_t io_store_bytes = 0;
  uint64_t io_load_bytes = 0;
  uint32_t io_ops = 0;

  // KV tiering (all zero when no L2 adapter is attached).
  bool tier_enabled = false;
  uint32_t tier_chunk_tokens = 0;
  uint32_t tier_hit_chunks = 0;        // prefix chunks found in L2
  uint32_t tier_restored_chunks = 0;   // chunks actually loaded into pages
  uint32_t tier_reused_tokens = 0;     // prompt tokens not recomputed
  uint32_t tier_computed_tokens = 0;   // prompt tokens prefilled this run
  uint32_t tier_stored_chunks = 0;     // new chunks written to L2
  uint32_t tier_verify_failures = 0;   // restored pages that mismatched
  // Async (StorageManager) mode only:
  bool tier_async = false;
  uint32_t tier_l1_hit_chunks = 0;     // restored from L1 (no L2 access)
  uint32_t tier_l2_hit_chunks = 0;     // restored via async L2 -> L1 load
  uint32_t tier_prefetch_truncated = 0;
  // tier_stored_chunks counts chunks admitted to L1 (L2 push is async).
};

class Engine {
 public:
  // With a non-null `l2`, prompts are prefix-cached through a KvTierManager
  // (tier chunks of tcfg.tier_chunk_tokens, independent of block_size).
  explicit Engine(ModelConfig cfg = {},
                  std::shared_ptr<tiering::L2Adapter> l2 = nullptr,
                  tiering::TieringConfig tcfg = {});
  // Async tiering: L1 + Store/Prefetch/Eviction controllers. The manager may
  // be shared by several engines (thread-safe); `sm` must outlive this Engine.
  Engine(ModelConfig cfg, std::shared_ptr<tiering::StorageManager> sm);

  EngineResult run(const std::vector<uint32_t>& prompt_tokens,
                   uint32_t max_new_tokens = 4);

  const ModelConfig& config() const { return cfg_; }
  KvIoConnector& connector() { return connector_; }
  KvPageManager& pages() { return pages_; }
  tiering::KvTierManager* tier() { return tier_.get(); }
  tiering::StorageManager* storage() { return storage_.get(); }

 private:
  ModelConfig cfg_;
  KvPageManager pages_;
  KvIoConnector connector_;
  FakeModel model_;
  std::unique_ptr<tiering::KvTierManager> tier_;
  std::shared_ptr<tiering::StorageManager> storage_;
  uint32_t next_seq_id_ = 1;
};

}  // namespace engine
}  // namespace iodirect
