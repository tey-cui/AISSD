#include "iodirect/engine/tiering/mock_l2_adapter.hpp"

#include <cstring>

namespace iodirect {
namespace engine {
namespace tiering {

namespace {
bool consume_fault(std::atomic<uint32_t>& counter) {
  uint32_t cur = counter.load();
  while (cur > 0) {
    if (counter.compare_exchange_weak(cur, cur - 1)) return true;
  }
  return false;
}
}  // namespace

MemorySlotBackend::MemorySlotBackend(const SlotL2Config& cfg)
    : slot_bytes_(cfg.slot_bytes),
      slots_(static_cast<size_t>(cfg.capacity_slots)) {}

bool MemorySlotBackend::write_slots(const uint64_t* slots,
                                    const MemoryView* views, size_t n) {
  if (consume_fault(fail_writes_)) return false;
  for (size_t i = 0; i < n; ++i) {
    auto& dst = slots_.at(static_cast<size_t>(slots[i]));
    dst.resize(static_cast<size_t>(slot_bytes_));
    std::memcpy(dst.data(), views[i].data, static_cast<size_t>(slot_bytes_));
  }
  return true;
}

bool MemorySlotBackend::read_slots(const uint64_t* slots,
                                   const MemoryView* views, size_t n) {
  if (consume_fault(fail_reads_)) return false;
  for (size_t i = 0; i < n; ++i) {
    const auto& src = slots_.at(static_cast<size_t>(slots[i]));
    if (src.size() != slot_bytes_) return false;
    std::memcpy(views[i].data, src.data(), static_cast<size_t>(slot_bytes_));
  }
  return true;
}

namespace {
std::unique_ptr<SlotBackend> make_mem(const SlotL2Config& cfg) {
  return std::unique_ptr<SlotBackend>(new MemorySlotBackend(cfg));
}
}  // namespace

MockL2Adapter::MockL2Adapter(const SlotL2Config& cfg)
    : SlotL2Adapter(cfg, make_mem(cfg)) {
  mem_ = static_cast<MemorySlotBackend*>(&backend());
}

}  // namespace tiering
}  // namespace engine
}  // namespace iodirect
