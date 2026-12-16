#pragma once

// vAttention-inspired KV page manager (host stub — not CUDA VMM).
// Virtual pages are contiguous per req_id; physical BlockPool pages map lazily
// in step(). See Project Library docs/vattention-lessons.md.

#include "iodirect/engine/block_pool.hpp"
#include "iodirect/engine/types.hpp"

#include <cstdint>
#include <limits>
#include <vector>

namespace iodirect {
namespace engine {

inline constexpr uint32_t kInvalidPhys = std::numeric_limits<uint32_t>::max();
inline constexpr uint32_t kInvalidReqId = std::numeric_limits<uint32_t>::max();

struct PageManagerStats {
  uint32_t map_calls = 0;           // physical pages newly mapped
  uint32_t unmap_calls = 0;         // physical pages returned to pool
  uint32_t deferred_reuse_hits = 0; // free→alloc reused mapped pages
  uint32_t step_calls = 0;
};

// Per-request virtual span: pages [0, max_pages). Physical backing is optional.
class KvPageManager {
 public:
  explicit KvPageManager(const ModelConfig& cfg);

  BlockPool& physical_pool() { return pool_; }
  const BlockPool& physical_pool() const { return pool_; }

  uint32_t max_batch() const { return cfg_.max_batch; }
  uint32_t max_pages_per_req() const { return max_pages_; }
  uint32_t page_tokens() const { return cfg_.block_size; }

  // vAttention-like: allocate an inactive slot (prefers deferred-mapped slots).
  uint32_t alloc_reqid();
  // Mark inactive; optionally keep physical maps (deferred reclamation).
  void free_reqid(uint32_t req_id, bool defer_reclaim = true);

  // Ensure virtual pages [0, ceil(num_tokens/block_size)) have physical backing.
  // Returns false if the physical pool is exhausted.
  bool step(uint32_t req_id, uint32_t num_tokens,
            std::vector<TimelineEvent>* timeline = nullptr);

  // Contiguous virtual indexing → host staging (requires mapped page).
  float* virt_data(uint32_t req_id, uint32_t virt_page);
  const float* virt_data(uint32_t req_id, uint32_t virt_page) const;

  uint32_t phys_of(uint32_t req_id, uint32_t virt_page) const;
  uint32_t mapped_pages(uint32_t req_id) const;

  // Physical block ids for pages [0, mapped) — includes deferred-retained
  // pages beyond the live span.
  std::vector<uint32_t> mapped_physical_blocks(uint32_t req_id) const;

  // Live span: pages made live by step() for the current sequence. A page
  // becomes live (zero-filled) the first time step() covers it, even when its
  // physical backing was retained by deferred reclaim, so stale bytes from a
  // previous request can never leak into compute or IO.
  uint32_t active_pages(uint32_t req_id) const;
  std::vector<uint32_t> active_physical_blocks(uint32_t req_id) const;

  const PageManagerStats& stats() const { return stats_; }
  void force_reclaim(uint32_t req_id);  // unmap all physical for slot

 private:
  uint32_t pages_needed(uint32_t num_tokens) const;
  void unmap_from(uint32_t req_id, uint32_t first_page);

  ModelConfig cfg_;
  uint32_t max_pages_ = 0;
  BlockPool pool_;

  // page_table_[req * max_pages + virt] = physical id or kInvalidPhys
  std::vector<uint32_t> page_table_;
  std::vector<uint32_t> mapped_count_;  // high-water mapped pages per req
  std::vector<uint32_t> live_count_;     // live (zeroed/used) pages per req
  std::vector<uint8_t> active_;         // 1 = in use by a live sequence
  std::vector<uint32_t> free_reqids_;

  PageManagerStats stats_{};
};

}  // namespace engine
}  // namespace iodirect
