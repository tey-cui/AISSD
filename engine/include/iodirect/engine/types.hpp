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
  uint32_t block_size = 16;   // tokens per KV page
  uint32_t max_blocks = 64;   // physical block pool
  uint32_t vocab_size = 128;  // fake logits width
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
  std::vector<uint32_t> tokens;
  std::vector<uint32_t> block_table;  // logical page → physical block id
  uint32_t num_tokens = 0;
};

}  // namespace engine
}  // namespace iodirect
