#pragma once

#include "iodirect/engine/kv_page_manager.hpp"
#include "iodirect/engine/types.hpp"

#include <cstdint>
#include <vector>

namespace iodirect {
namespace engine {

// Stub "transformer": no weights; produces fake logits and touches KV via
// contiguous virtual page indices (vAttention-style), not a block_table walk.
class FakeModel {
 public:
  explicit FakeModel(const ModelConfig& cfg) : cfg_(cfg) {}

  uint32_t prefill(SequenceState& seq, KvPageManager& pages,
                   std::vector<TimelineEvent>* timeline);

  uint32_t decode_step(SequenceState& seq, KvPageManager& pages,
                       std::vector<TimelineEvent>* timeline);

  // Per-page KV seeds for a token sequence (prefix-chained hash).
  std::vector<uint64_t> page_seeds(const std::vector<uint32_t>& tokens) const;

 private:
  uint32_t fake_logits_argmax(uint32_t seed) const;

  ModelConfig cfg_;
};

}  // namespace engine
}  // namespace iodirect
