#pragma once

#include "iodirect/engine/block_pool.hpp"
#include "iodirect/engine/types.hpp"

#include <cstdint>
#include <vector>

namespace iodirect {
namespace engine {

// Stub "transformer": no weights; produces fake logits and touches KV pages.
class FakeModel {
 public:
  explicit FakeModel(const ModelConfig& cfg) : cfg_(cfg) {}

  // Prefill: materialize KV into allocated pages; return argmax stub token.
  uint32_t prefill(SequenceState& seq, BlockPool& pool,
                   std::vector<TimelineEvent>* timeline);

  // Decode one step: assume KV pages resident in pool; append fake token.
  uint32_t decode_step(SequenceState& seq, BlockPool& pool,
                       std::vector<TimelineEvent>* timeline);

 private:
  uint32_t fake_logits_argmax(uint32_t seed) const;

  ModelConfig cfg_;
};

}  // namespace engine
}  // namespace iodirect
