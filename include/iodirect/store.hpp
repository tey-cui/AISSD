#pragma once

#include "iodirect/protocol.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace iodirect {

struct SlabHandle {
  uint64_t slab_id = 0;
  uint64_t n_elems = 0;
  uint32_t elem_size = 0;

  uint64_t capacity_bytes() const {
    return n_elems * static_cast<uint64_t>(elem_size);
  }
  bool valid() const { return slab_id != 0; }
};

// Host-side client to an iodirectd storage server.
// Transport: Unix socket (v0) or TCP (v1).
class Store {
 public:
  Store() = default;
  ~Store();

  Store(const Store&) = delete;
  Store& operator=(const Store&) = delete;
  Store(Store&&) noexcept;
  Store& operator=(Store&&) noexcept;

  static Store connect_unix(const std::string& path);
  static Store connect_tcp(const std::string& host, uint16_t port);

  SlabHandle alloc(uint64_t n_elems, uint32_t elem_size);
  void free(const SlabHandle& slab);

  void get(const SlabHandle& slab, uint64_t offset_elems, uint64_t n_elems,
           void* out);
  void put(const SlabHandle& slab, uint64_t offset_elems, uint64_t n_elems,
           const void* in);

  // v1 batched transfers: one RPC, many contiguous ranges (Tutti-like O(1)
  // host hand-off at the batch boundary). Dest/src layout is concatenation
  // of each transfer's bytes in order.
  struct Transfer {
    SlabHandle slab;
    uint64_t offset_elems = 0;
    uint64_t n_elems = 0;
  };
  void get_batch(const Transfer* transfers, size_t count, void* out_concat);
  void put_batch(const Transfer* transfers, size_t count, const void* in_concat);

  // Round-trip latency probe; returns (rtt_ns, server_processing_hint_ns).
  std::pair<uint64_t, uint64_t> ping();

  bool connected() const;

 private:
  struct Impl;
  explicit Store(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

}  // namespace iodirect
