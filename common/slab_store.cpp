#include "slab_store.hpp"

#include <cstring>

namespace iodirect {

SlabStore::SlabStore(uint64_t max_bytes) : max_bytes_(max_bytes) {}

uint64_t SlabStore::alloc(uint64_t n_elems, uint32_t elem_size) {
  if (n_elems == 0 || elem_size == 0) return 0;
  const uint64_t bytes = n_elems * static_cast<uint64_t>(elem_size);
  if (bytes / n_elems != elem_size) return 0;  // overflow

  std::lock_guard<std::mutex> lock(mu_);
  if (used_bytes_ + bytes > max_bytes_) return 0;

  Slab s;
  s.id = next_id_++;
  s.elem_size = elem_size;
  s.n_elems = n_elems;
  s.data.assign(static_cast<size_t>(bytes), 0);
  used_bytes_ += bytes;
  const uint64_t id = s.id;
  slabs_.emplace(id, std::move(s));
  return id;
}

bool SlabStore::free(uint64_t slab_id) {
  std::lock_guard<std::mutex> lock(mu_);
  auto it = slabs_.find(slab_id);
  if (it == slabs_.end()) return false;
  used_bytes_ -= it->second.data.size();
  slabs_.erase(it);
  return true;
}

bool SlabStore::read(uint64_t slab_id, uint64_t offset_elems, uint64_t n_elems,
                     uint32_t elem_size, uint8_t* out) {
  std::lock_guard<std::mutex> lock(mu_);
  auto it = slabs_.find(slab_id);
  if (it == slabs_.end()) return false;
  const Slab& s = it->second;
  if (elem_size != s.elem_size) return false;
  if (offset_elems > s.n_elems || n_elems > s.n_elems - offset_elems) {
    return false;
  }
  const size_t off = static_cast<size_t>(offset_elems * elem_size);
  const size_t len = static_cast<size_t>(n_elems * elem_size);
  std::memcpy(out, s.data.data() + off, len);
  return true;
}

bool SlabStore::write(uint64_t slab_id, uint64_t offset_elems, uint64_t n_elems,
                      uint32_t elem_size, const uint8_t* in) {
  std::lock_guard<std::mutex> lock(mu_);
  auto it = slabs_.find(slab_id);
  if (it == slabs_.end()) return false;
  Slab& s = it->second;
  if (elem_size != s.elem_size) return false;
  if (offset_elems > s.n_elems || n_elems > s.n_elems - offset_elems) {
    return false;
  }
  const size_t off = static_cast<size_t>(offset_elems * elem_size);
  const size_t len = static_cast<size_t>(n_elems * elem_size);
  std::memcpy(s.data.data() + off, in, len);
  return true;
}

uint64_t SlabStore::used_bytes() const {
  std::lock_guard<std::mutex> lock(mu_);
  return used_bytes_;
}

}  // namespace iodirect
