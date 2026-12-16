#pragma once

#include "iodirect/engine/types.hpp"

#include <cstdint>
#include <stdexcept>
#include <vector>

namespace iodirect {
namespace engine {

// Physical KV block pool (vLLM-like free list; host staging buffers).
class BlockPool {
 public:
  explicit BlockPool(const ModelConfig& cfg);

  uint32_t alloc();
  void free(uint32_t block_id);
  uint32_t free_count() const { return static_cast<uint32_t>(free_.size()); }
  uint32_t capacity() const { return cfg_.max_blocks; }
  uint32_t bytes_per_block() const { return bytes_; }

  // Host staging memory for block_id (writable KV page).
  float* data(uint32_t block_id);
  const float* data(uint32_t block_id) const;

  // Deterministic fake KV for a page, a pure function of `seed` (the engine
  // passes a hash of the token prefix, so identical prefixes => identical KV).
  void fill_fake_kv(uint32_t block_id, uint64_t seed);
  bool check_fake_kv(uint32_t block_id, uint64_t seed) const;
  void zero(uint32_t block_id);

 private:
  ModelConfig cfg_;
  uint32_t bytes_ = 0;
  uint32_t floats_per_block_ = 0;
  std::vector<float> storage_;  // [max_blocks * floats_per_block]
  std::vector<uint32_t> free_;
};

}  // namespace engine
}  // namespace iodirect
