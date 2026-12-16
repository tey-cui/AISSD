#pragma once

#include "iodirect/store.hpp"

#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace iodirect {

// Software near-memory cache in front of Store get/put.
// v0: simple direct-mapped / LRU-ish host cache (CPU portal).
// v1: ADSC-like cacheline policy + batched miss submits.
// When CUDA is present, portal_cuda provides device stubs that still
// round-trip through the host Store (emulated GPU-initiated path).
class Portal {
 public:
  struct Stats {
    uint64_t hits = 0;
    uint64_t misses = 0;
    uint64_t flushes = 0;
    uint64_t bytes_fetched = 0;
    uint64_t bytes_written = 0;
  };

  Portal(Store& store, size_t cache_lines = 64, size_t line_elems = 64);
  ~Portal();

  Portal(const Portal&) = delete;
  Portal& operator=(const Portal&) = delete;

  // Element-granularity access through the cache.
  void load(const SlabHandle& slab, uint64_t elem_index, void* out);
  void store(const SlabHandle& slab, uint64_t elem_index, const void* in);

  // Bulk path that still benefits from line caching when aligned.
  void load_range(const SlabHandle& slab, uint64_t offset_elems,
                  uint64_t n_elems, void* out);
  void store_range(const SlabHandle& slab, uint64_t offset_elems,
                   uint64_t n_elems, const void* in);

  // v1: prefetch a contiguous elem range with one get_batch of cache lines
  // (ADSC-like miss coalescing / Tutti-like batch submit).
  void prefetch(const SlabHandle& slab, uint64_t offset_elems, uint64_t n_elems);

  void sync();  // flush dirty lines
  void invalidate();

  // Flush all dirty lines with one put_batch when possible.
  void sync_batched();

  const Stats& stats() const { return stats_; }
  void reset_stats() { stats_ = {}; }

  // Backend kind string for docs / demos.
  static const char* backend_name();

 private:
  struct LineKey {
    uint64_t slab_id = 0;
    uint64_t line_index = 0;
    bool operator==(const LineKey& o) const {
      return slab_id == o.slab_id && line_index == o.line_index;
    }
  };
  struct LineKeyHash {
    size_t operator()(const LineKey& k) const {
      return static_cast<size_t>(k.slab_id * 1315423911u + k.line_index);
    }
  };
  struct CacheLine {
    LineKey key{};
    std::vector<uint8_t> data;
    uint32_t elem_size = 0;
    bool valid = false;
    bool dirty = false;
    uint64_t last_use = 0;
  };

  CacheLine& get_line(const SlabHandle& slab, uint64_t line_index, bool for_write);
  void evict_if_needed();
  void flush_line(CacheLine& line);

  Store& store_;
  size_t capacity_;
  size_t line_elems_;
  uint64_t clock_ = 0;
  std::unordered_map<LineKey, CacheLine, LineKeyHash> lines_;
  Stats stats_;
};

}  // namespace iodirect
