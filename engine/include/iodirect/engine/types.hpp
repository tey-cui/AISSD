#pragma once

// Tiny vLLM-inspired types for the IO Direct demo engine.
// Concepts only (pages/blocks) — not a vLLM fork.

#include <cstdint>
#include <string>
#include <vector>

namespace iodirect {
namespace engine {

struct ModelConfig {
  uint32_t num_layers = 2;
  uint32_t num_kv_heads = 4;
  uint32_t head_dim = 8;
  uint32_t block_size = 16;      // tokens per KV page
  uint32_t max_blocks = 64;      // physical block pool
  uint32_t vocab_size = 128;     // fake logits width
  // vAttention-inspired virtual span (host stub; not CUDA VMM)
  uint32_t max_batch = 4;        // concurrent req_id slots
  uint32_t max_seq_tokens = 256; // virtual capacity per req
  bool deferred_reclaim = true;  // keep phys maps on free_reqid
};

inline uint32_t block_bytes(const ModelConfig& c) {
  // K + V, float32 staging (demo; not real dtype layout)
  return c.block_size * c.num_kv_heads * c.head_dim * 2u * 4u;
}

enum class Phase {
  Prefill,
  Decode,
  IoStore,
  IoLoad,
  Compute,
  TierLookup,
  TierLoad,
  TierStore,
};

inline const char* phase_name(Phase p) {
  switch (p) {
    case Phase::Prefill:
      return "prefill";
    case Phase::Decode:
      return "decode";
    case Phase::IoStore:
      return "io_store_kv";
    case Phase::IoLoad:
      return "io_load_kv";
    case Phase::Compute:
      return "compute_stub";
    case Phase::TierLookup:
      return "tier_lookup";
    case Phase::TierLoad:
      return "tier_load_l2";
    case Phase::TierStore:
      return "tier_store_l2";
    default:
      return "unknown";
  }
}

struct TimelineEvent {
  Phase phase;
  uint64_t t_ns = 0;
  std::string detail;
};

struct SequenceState {
  uint32_t seq_id = 0;
  uint32_t req_id = 0;  // vAttention-style slot in KvPageManager
  std::vector<uint32_t> tokens;
  // Contiguous virtual pages [0, n); physical ids via KvPageManager page table.
  // Populated for IO as mapped physical block list (not a vLLM block_table).
  std::vector<uint32_t> block_table;
  uint32_t num_tokens = 0;
  // Pages [0, restored_pages) were restored from L2 instead of recomputed.
  uint32_t restored_pages = 0;
  // Restored pages whose bytes did not match the recomputed pattern.
  uint32_t verify_failures = 0;
};

}  // namespace engine
}  // namespace iodirect
