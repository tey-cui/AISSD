#pragma once

#include <cstdint>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace iodirect {

struct Slab {
  uint64_t id = 0;
  uint32_t elem_size = 0;
  uint64_t n_elems = 0;
  std::vector<uint8_t> data;
};

class SlabStore {
 public:
  explicit SlabStore(uint64_t max_bytes = 512ull << 20);

  // Returns slab_id, or 0 on failure (out of space / bad args).
  uint64_t alloc(uint64_t n_elems, uint32_t elem_size);
  bool free(uint64_t slab_id);

  // Byte-range access helpers. Returns false if out of range / missing.
  bool read(uint64_t slab_id, uint64_t offset_elems, uint64_t n_elems,
            uint32_t elem_size, uint8_t* out);
  bool write(uint64_t slab_id, uint64_t offset_elems, uint64_t n_elems,
             uint32_t elem_size, const uint8_t* in);

  uint64_t used_bytes() const;
  uint64_t max_bytes() const { return max_bytes_; }

 private:
  mutable std::mutex mu_;
  uint64_t max_bytes_;
  uint64_t used_bytes_ = 0;
  uint64_t next_id_ = 1;
  std::unordered_map<uint64_t, Slab> slabs_;
};

}  // namespace iodirect
