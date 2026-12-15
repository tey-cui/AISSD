#include "iodirect/engine/block_pool.hpp"

#include <cstring>

namespace iodirect {
namespace engine {

BlockPool::BlockPool(const ModelConfig& cfg) : cfg_(cfg) {
  bytes_ = block_bytes(cfg_);
  floats_per_block_ = bytes_ / 4u;
  storage_.assign(static_cast<size_t>(cfg_.max_blocks) * floats_per_block_, 0.f);
  free_.reserve(cfg_.max_blocks);
  for (uint32_t i = 0; i < cfg_.max_blocks; ++i) {
    free_.push_back(cfg_.max_blocks - 1 - i);
  }
}

uint32_t BlockPool::alloc() {
  if (free_.empty()) {
    throw std::runtime_error("BlockPool exhausted");
  }
  const uint32_t id = free_.back();
  free_.pop_back();
  return id;
}

void BlockPool::free(uint32_t block_id) {
  if (block_id >= cfg_.max_blocks) {
    throw std::runtime_error("BlockPool::free bad id");
  }
  free_.push_back(block_id);
}

float* BlockPool::data(uint32_t block_id) {
  return storage_.data() + static_cast<size_t>(block_id) * floats_per_block_;
}

const float* BlockPool::data(uint32_t block_id) const {
  return storage_.data() + static_cast<size_t>(block_id) * floats_per_block_;
}

void BlockPool::fill_fake_kv(uint32_t block_id, uint32_t seq_id,
                             uint32_t page_idx) {
  float* p = data(block_id);
  for (uint32_t i = 0; i < floats_per_block_; ++i) {
    p[i] = static_cast<float>((seq_id * 131u + page_idx * 17u + i) % 1000) /
           1000.f;
  }
}

}  // namespace engine
}  // namespace iodirect
