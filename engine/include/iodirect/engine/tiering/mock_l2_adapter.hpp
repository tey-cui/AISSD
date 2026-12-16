#pragma once

// In-memory L2 adapter (LMCache MockL2Adapter analogue). Real async worker,
// optional simulated latency/bandwidth, and fault injection for tests.

#include "iodirect/engine/tiering/slot_l2_adapter.hpp"

#include <atomic>
#include <memory>
#include <vector>

namespace iodirect {
namespace engine {
namespace tiering {

class MemorySlotBackend final : public SlotBackend {
 public:
  explicit MemorySlotBackend(const SlotL2Config& cfg);

  const char* name() const override { return "memory"; }
  MemoryTags memory_tags() const override {
    return {MemorySegment::Dram, MemoryResidency::Local};
  }
  bool write_slots(const uint64_t* slots, const MemoryView* views,
                   size_t n) override;
  bool read_slots(const uint64_t* slots, const MemoryView* views,
                  size_t n) override;

  void fail_next_writes(uint32_t n) { fail_writes_.store(n); }
  void fail_next_reads(uint32_t n) { fail_reads_.store(n); }

 private:
  uint64_t slot_bytes_;
  std::vector<std::vector<uint8_t>> slots_;  // allocated on first write
  std::atomic<uint32_t> fail_writes_{0};
  std::atomic<uint32_t> fail_reads_{0};
};

class MockL2Adapter final : public SlotL2Adapter {
 public:
  explicit MockL2Adapter(const SlotL2Config& cfg);

  // Fault injection: the next n backend write/read batches fail.
  void fail_next_writes(uint32_t n) { mem_->fail_next_writes(n); }
  void fail_next_reads(uint32_t n) { mem_->fail_next_reads(n); }

 private:
  MemorySlotBackend* mem_ = nullptr;
};

}  // namespace tiering
}  // namespace engine
}  // namespace iodirect
