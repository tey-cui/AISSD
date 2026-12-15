#pragma once

// KV IO connector: engine ↔ iodirect gpu_sim QueuePair (LocalSlab by default).
// SIMULATED path — Tutti connector inspired; not TuttiConnectorV1 / snvme.

#include "iodirect/engine/block_pool.hpp"
#include "iodirect/engine/types.hpp"
#include "iodirect/gpu_sim.hpp"

#include <cstdint>
#include <memory>
#include <vector>

namespace iodirect {
namespace engine {

class KvIoConnector {
 public:
  // Owns a LocalSlab-backed GpuIoRuntime + one slab of KV pages.
  explicit KvIoConnector(const ModelConfig& cfg);

  // Store physical blocks from host BlockPool → remote/local slab via SQ/CQ.
  void store_kv_blocks(BlockPool& pool, const std::vector<uint32_t>& block_ids,
                       std::vector<TimelineEvent>* timeline);

  // Load physical blocks from slab → host BlockPool via SQ/CQ.
  void load_kv_blocks(BlockPool& pool, const std::vector<uint32_t>& block_ids,
                      std::vector<TimelineEvent>* timeline);

  iodirect::gpu_sim::GpuIoRuntime& runtime() { return *rt_; }
  const iodirect::gpu_sim::GpuIoRuntime& runtime() const { return *rt_; }

  uint64_t bytes_stored() const { return bytes_stored_; }
  uint64_t bytes_loaded() const { return bytes_loaded_; }
  uint32_t io_ops() const { return io_ops_; }

 private:
  ModelConfig cfg_;
  uint32_t block_bytes_ = 0;
  std::unique_ptr<iodirect::gpu_sim::GpuIoRuntime> rt_;
  iodirect::SlabHandle slab_{};
  uint64_t bytes_stored_ = 0;
  uint64_t bytes_loaded_ = 0;
  uint32_t io_ops_ = 0;
};

}  // namespace engine
}  // namespace iodirect
