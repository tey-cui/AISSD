#pragma once

// KV tiering vocabulary, modelled on LMCache's multiprocess L2 contract
// (L2AdapterInterface). See docs/lmcache-research.md in the project library.
//
// Deliberate v1 deviations (documented, not accidental):
//  * Objects are uniform: one slot size (= tier chunk bytes) per adapter.
//  * ObjectKey::hash is 64-bit (FNV-1a chain); LMCache uses wider hashes.
//  * No CacheGen / CacheBlend (compression / non-prefix reuse) in v1.

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace iodirect {
namespace engine {
namespace tiering {

// Unique only within one adapter (same as LMCache).
using L2TaskId = uint64_t;
inline constexpr L2TaskId kInvalidTask = 0;

// Identity of a cached chunk. `hash` chains over *all* tokens up to the end of
// the chunk, so equal keys imply an equal token prefix (prefix-cache semantics).
struct ObjectKey {
  uint64_t hash = 0;
  uint32_t chunk_tokens = 0;
  uint32_t model_id = 0;
  std::string cache_salt;

  bool operator==(const ObjectKey& o) const {
    return hash == o.hash && chunk_tokens == o.chunk_tokens &&
           model_id == o.model_id && cache_salt == o.cache_salt;
  }
  bool operator!=(const ObjectKey& o) const { return !(*this == o); }
};

struct ObjectKeyHash {
  size_t operator()(const ObjectKey& k) const noexcept {
    uint64_t h = k.hash;
    h ^= (static_cast<uint64_t>(k.chunk_tokens) << 32) | k.model_id;
    h *= 0x9E3779B97F4A7C15ull;
    h ^= std::hash<std::string>()(k.cache_salt) + 0x9E3779B9u + (h << 6) +
         (h >> 2);
    return static_cast<size_t>(h);
  }
};

// Caller-owned buffer. Adapters never take ownership and never retain the
// pointer after the corresponding task has completed.
struct MemoryView {
  void* data = nullptr;
  uint64_t nbytes = 0;
};

// Coarse result of one store task. `bytes_transferred` counts only bytes that
// were really written: duplicates and capacity-skipped objects are excluded.
struct L2StoreResult {
  bool ok = false;
  uint64_t bytes_transferred = 0;
};

// Fine-grained per-key outcome for lookup / load (bit i <-> keys[i]).
struct KeyBitmap {
  std::vector<uint8_t> bits;

  KeyBitmap() = default;
  explicit KeyBitmap(size_t n) : bits(n, 0) {}

  size_t size() const { return bits.size(); }
  void resize(size_t n) { bits.assign(n, 0); }
  void set(size_t i, bool v = true) { bits.at(i) = v ? 1 : 0; }
  bool test(size_t i) const { return i < bits.size() && bits[i] != 0; }
  size_t count() const {
    size_t c = 0;
    for (uint8_t b : bits) c += b ? 1 : 0;
    return c;
  }
  // Longest run of set bits starting at index 0 (prefix-hit length).
  size_t prefix_run() const {
    size_t n = 0;
    while (n < bits.size() && bits[n]) ++n;
    return n;
  }
};

enum class MemorySegment { Dram, Storage };
enum class MemoryResidency { Local, Remote };

struct MemoryTags {
  MemorySegment segment = MemorySegment::Dram;
  MemoryResidency residency = MemoryResidency::Local;
};

struct AdapterUsage {
  uint64_t total_bytes_used = 0;
  uint64_t total_capacity_bytes = 0;  // 0 = unknown / unbounded
  std::vector<std::pair<std::string, uint64_t>> bytes_by_cache_salt;

  double usage_fraction() const {
    return total_capacity_bytes
               ? static_cast<double>(total_bytes_used) /
                     static_cast<double>(total_capacity_bytes)
               : 0.0;
  }
};

// Eviction-accounting hook (LMCache L2 listener). Callbacks run on the adapter
// worker or the caller of delete_keys(); they must be quick and non-blocking.
class L2AdapterListener {
 public:
  virtual ~L2AdapterListener() = default;
  virtual void on_keys_stored(const std::vector<ObjectKey>&, uint64_t /*bytes*/) {}
  virtual void on_keys_accessed(const std::vector<ObjectKey>&) {}
  virtual void on_keys_deleted(const std::vector<ObjectKey>&, uint64_t /*bytes*/) {}
};

// 64-bit chained prefix hash helpers (FNV-1a over 32-bit tokens).
inline constexpr uint64_t kPrefixHashSeed = 1469598103934665603ull;

inline uint64_t prefix_hash_extend(uint64_t h, uint32_t token) {
  for (int i = 0; i < 4; ++i) {
    h ^= static_cast<uint8_t>(token >> (8 * i));
    h *= 1099511628211ull;
  }
  return h;
}

inline uint64_t prefix_hash_seed(uint32_t model_id) {
  return prefix_hash_extend(kPrefixHashSeed, model_id);
}

}  // namespace tiering
}  // namespace engine
}  // namespace iodirect
