#pragma once

// Minimal vLLM-like engine with vAttention-inspired page management:
// virtual-contiguous KV per req_id + lazy physical map via KvPageManager.
// Prefill/decode IO still goes through KvIoConnector → gpu_sim LocalSlab.

#include "iodirect/engine/fake_model.hpp"
#include "iodirect/engine/kv_connector.hpp"
#include "iodirect/engine/kv_page_manager.hpp"
#include "iodirect/engine/types.hpp"

#include <cstdint>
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
};

class Engine {
 public:
  explicit Engine(ModelConfig cfg = {});

  EngineResult run(const std::vector<uint32_t>& prompt_tokens,
                   uint32_t max_new_tokens = 4);

  const ModelConfig& config() const { return cfg_; }
  KvIoConnector& connector() { return connector_; }
  KvPageManager& pages() { return pages_; }

 private:
  ModelConfig cfg_;
  KvPageManager pages_;
  KvIoConnector connector_;
  FakeModel model_;
  uint32_t next_seq_id_ = 1;
};

}  // namespace engine
}  // namespace iodirect
