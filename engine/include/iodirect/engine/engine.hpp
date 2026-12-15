#pragma once

// Minimal vLLM-like engine: paged KV + stub compute + KV IO connector.
// Prefill stores KV through gpu_sim; decode loads KV through gpu_sim.

#include "iodirect/engine/block_pool.hpp"
#include "iodirect/engine/fake_model.hpp"
#include "iodirect/engine/kv_connector.hpp"
#include "iodirect/engine/types.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace iodirect {
namespace engine {

struct EngineResult {
  std::vector<uint32_t> output_tokens;
  std::vector<TimelineEvent> timeline;
  uint32_t blocks_used = 0;
  uint64_t io_store_bytes = 0;
  uint64_t io_load_bytes = 0;
  uint32_t io_ops = 0;
};

class Engine {
 public:
  explicit Engine(ModelConfig cfg = {});

  // Run one request: prefill prompt → N decode steps.
  EngineResult run(const std::vector<uint32_t>& prompt_tokens,
                   uint32_t max_new_tokens = 4);

  const ModelConfig& config() const { return cfg_; }
  KvIoConnector& connector() { return connector_; }

 private:
  void ensure_pages(SequenceState& seq, uint32_t needed_tokens,
                    std::vector<TimelineEvent>* tl);

  ModelConfig cfg_;
  BlockPool pool_;
  KvIoConnector connector_;
  FakeModel model_;
  uint32_t next_seq_id_ = 1;
};

}  // namespace engine
}  // namespace iodirect
