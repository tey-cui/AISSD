#include "iodirect/portal.hpp"

#include "iodirect/error.hpp"

#include <algorithm>
#include <cstring>

namespace iodirect {

Portal::Portal(Store& store, size_t cache_lines, size_t line_elems)
    : store_(store),
      capacity_(std::max<size_t>(1, cache_lines)),
      line_elems_(std::max<size_t>(1, line_elems)) {}

Portal::~Portal() {
  try {
    sync_batched();
  } catch (...) {
    // Best-effort flush on destruction.
  }
}

const char* Portal::backend_name() {
#if IODIRECT_HAS_CUDA
  return "cuda-emulated (host Store round-trip)";
#else
  return "cpu";
#endif
}

void Portal::flush_line(CacheLine& line) {
  if (!line.valid || !line.dirty) return;
  SlabHandle slab;
  slab.slab_id = line.key.slab_id;
  slab.elem_size = line.elem_size;
  slab.n_elems = 0;  // unknown; put uses offset/n_elems only
  const uint64_t offset = line.key.line_index * line_elems_;
  const uint64_t n = line.data.size() / line.elem_size;
  store_.put(slab, offset, n, line.data.data());
  stats_.bytes_written += line.data.size();
  stats_.flushes += 1;
  line.dirty = false;
}

void Portal::evict_if_needed() {
  if (lines_.size() < capacity_) return;
  auto victim = lines_.end();
  for (auto it = lines_.begin(); it != lines_.end(); ++it) {
    if (victim == lines_.end() || it->second.last_use < victim->second.last_use) {
      victim = it;
    }
  }
  if (victim == lines_.end()) return;
  flush_line(victim->second);
  lines_.erase(victim);
}

Portal::CacheLine& Portal::get_line(const SlabHandle& slab, uint64_t line_index,
                                    bool for_write) {
  LineKey key{slab.slab_id, line_index};
  auto it = lines_.find(key);
  if (it != lines_.end() && it->second.valid) {
    it->second.last_use = ++clock_;
    stats_.hits += 1;
    return it->second;
  }

  stats_.misses += 1;
  evict_if_needed();

  CacheLine line;
  line.key = key;
  line.elem_size = slab.elem_size;
  line.data.assign(line_elems_ * slab.elem_size, 0);
  line.valid = true;
  line.dirty = false;
  line.last_use = ++clock_;

  // Clamp fetch to remaining elems in slab when known.
  uint64_t n = line_elems_;
  const uint64_t offset = line_index * line_elems_;
  if (slab.n_elems > 0) {
    if (offset >= slab.n_elems) {
      throw Error(Status::InvalidArg, "portal line past slab end");
    }
    n = std::min(n, slab.n_elems - offset);
    line.data.resize(static_cast<size_t>(n * slab.elem_size));
  }

  if (!for_write || n > 0) {
    // Always fetch on miss so partial-line stores merge correctly.
    store_.get(slab, offset, n, line.data.data());
    stats_.bytes_fetched += line.data.size();
  }

  auto [ins, _] = lines_.emplace(key, std::move(line));
  return ins->second;
}

void Portal::load(const SlabHandle& slab, uint64_t elem_index, void* out) {
  const uint64_t line_index = elem_index / line_elems_;
  const uint64_t within = elem_index % line_elems_;
  CacheLine& line = get_line(slab, line_index, false);
  if (within >= line.data.size() / slab.elem_size) {
    throw Error(Status::InvalidArg, "portal load out of range");
  }
  std::memcpy(out, line.data.data() + within * slab.elem_size, slab.elem_size);
}

void Portal::store(const SlabHandle& slab, uint64_t elem_index, const void* in) {
  const uint64_t line_index = elem_index / line_elems_;
  const uint64_t within = elem_index % line_elems_;
  CacheLine& line = get_line(slab, line_index, true);
  if (within >= line.data.size() / slab.elem_size) {
    throw Error(Status::InvalidArg, "portal store out of range");
  }
  std::memcpy(line.data.data() + within * slab.elem_size, in, slab.elem_size);
  line.dirty = true;
}

void Portal::load_range(const SlabHandle& slab, uint64_t offset_elems,
                        uint64_t n_elems, void* out) {
  auto* dst = static_cast<uint8_t*>(out);
  for (uint64_t i = 0; i < n_elems; ++i) {
    load(slab, offset_elems + i, dst + i * slab.elem_size);
  }
}

void Portal::store_range(const SlabHandle& slab, uint64_t offset_elems,
                         uint64_t n_elems, const void* in) {
  const auto* src = static_cast<const uint8_t*>(in);
  for (uint64_t i = 0; i < n_elems; ++i) {
    store(slab, offset_elems + i, src + i * slab.elem_size);
  }
}

void Portal::prefetch(const SlabHandle& slab, uint64_t offset_elems,
                      uint64_t n_elems) {
  if (n_elems == 0) return;
  const uint64_t first_line = offset_elems / line_elems_;
  const uint64_t last_elem = offset_elems + n_elems - 1;
  const uint64_t last_line = last_elem / line_elems_;

  std::vector<Store::Transfer> xfers;
  std::vector<uint64_t> line_indices;
  xfers.reserve(static_cast<size_t>(last_line - first_line + 1));
  for (uint64_t li = first_line; li <= last_line; ++li) {
    LineKey key{slab.slab_id, li};
    auto it = lines_.find(key);
    if (it != lines_.end() && it->second.valid) continue;
    uint64_t n = line_elems_;
    const uint64_t offset = li * line_elems_;
    if (slab.n_elems > 0) {
      if (offset >= slab.n_elems) break;
      n = std::min(n, slab.n_elems - offset);
    }
    Store::Transfer t;
    t.slab = slab;
    t.offset_elems = offset;
    t.n_elems = n;
    xfers.push_back(t);
    line_indices.push_back(li);
    if (xfers.size() == kMaxBatchOps) break;
  }
  if (xfers.empty()) return;

  size_t total = 0;
  for (const auto& t : xfers) {
    total += static_cast<size_t>(t.n_elems * slab.elem_size);
  }
  std::vector<uint8_t> buf(total);
  store_.get_batch(xfers.data(), xfers.size(), buf.data());
  stats_.bytes_fetched += total;
  stats_.misses += xfers.size();

  size_t off = 0;
  for (size_t i = 0; i < xfers.size(); ++i) {
    evict_if_needed();
    CacheLine line;
    line.key = LineKey{slab.slab_id, line_indices[i]};
    line.elem_size = slab.elem_size;
    const size_t nbytes =
        static_cast<size_t>(xfers[i].n_elems * slab.elem_size);
    line.data.assign(buf.begin() + static_cast<std::ptrdiff_t>(off),
                     buf.begin() + static_cast<std::ptrdiff_t>(off + nbytes));
    line.valid = true;
    line.dirty = false;
    line.last_use = ++clock_;
    lines_[line.key] = std::move(line);
    off += nbytes;
  }
}

void Portal::sync() {
  for (auto& kv : lines_) {
    flush_line(kv.second);
  }
}

void Portal::sync_batched() {
  std::vector<Store::Transfer> xfers;
  std::vector<CacheLine*> dirty;
  size_t total = 0;
  for (auto& kv : lines_) {
    if (!kv.second.valid || !kv.second.dirty) continue;
    Store::Transfer t;
    t.slab.slab_id = kv.second.key.slab_id;
    t.slab.elem_size = kv.second.elem_size;
    t.offset_elems = kv.second.key.line_index * line_elems_;
    t.n_elems = kv.second.data.size() / kv.second.elem_size;
    xfers.push_back(t);
    dirty.push_back(&kv.second);
    total += kv.second.data.size();
    if (xfers.size() == kMaxBatchOps) break;
  }
  if (xfers.empty()) return;

  std::vector<uint8_t> buf(total);
  size_t off = 0;
  for (CacheLine* line : dirty) {
    std::memcpy(buf.data() + off, line->data.data(), line->data.size());
    off += line->data.size();
  }
  store_.put_batch(xfers.data(), xfers.size(), buf.data());
  stats_.bytes_written += total;
  stats_.flushes += xfers.size();
  for (CacheLine* line : dirty) line->dirty = false;

  // If capacity forced a partial flush, finish remaining with another pass.
  bool more = false;
  for (auto& kv : lines_) {
    if (kv.second.valid && kv.second.dirty) {
      more = true;
      break;
    }
  }
  if (more) sync_batched();
}

void Portal::invalidate() {
  sync_batched();
  lines_.clear();
}

}  // namespace iodirect
