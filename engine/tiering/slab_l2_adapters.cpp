#include "iodirect/engine/tiering/slab_l2_adapters.hpp"

#include "iodirect/protocol.hpp"
#include "slab_store.hpp"

#include <algorithm>
#include <cstring>
#include <limits>
#include <stdexcept>

namespace iodirect {
namespace engine {
namespace tiering {

namespace {

uint32_t checked_elem_size(const SlotL2Config& cfg) {
  if (cfg.slot_bytes > std::numeric_limits<uint32_t>::max()) {
    throw std::invalid_argument("slab L2: slot_bytes exceeds uint32 elem_size");
  }
  return static_cast<uint32_t>(cfg.slot_bytes);
}

class LocalSlabSlotBackend final : public SlotBackend {
 public:
  explicit LocalSlabSlotBackend(const SlotL2Config& cfg)
      : elem_size_(checked_elem_size(cfg)),
        store_(cfg.slot_bytes * cfg.capacity_slots + 4096) {
    slab_ = store_.alloc(cfg.capacity_slots, elem_size_);
    if (slab_ == 0) throw std::runtime_error("LocalSlab L2: slab alloc failed");
  }
  ~LocalSlabSlotBackend() override { store_.free(slab_); }

  const char* name() const override { return "local_slab"; }
  MemoryTags memory_tags() const override {
    return {MemorySegment::Dram, MemoryResidency::Local};
  }
  bool write_slots(const uint64_t* slots, const MemoryView* views,
                   size_t n) override {
    for (size_t i = 0; i < n; ++i) {
      if (!store_.write(slab_, slots[i], 1, elem_size_,
                        static_cast<const uint8_t*>(views[i].data))) {
        return false;
      }
    }
    return true;
  }
  bool read_slots(const uint64_t* slots, const MemoryView* views,
                  size_t n) override {
    for (size_t i = 0; i < n; ++i) {
      if (!store_.read(slab_, slots[i], 1, elem_size_,
                       static_cast<uint8_t*>(views[i].data))) {
        return false;
      }
    }
    return true;
  }

 private:
  uint32_t elem_size_;
  iodirect::SlabStore store_;
  uint64_t slab_ = 0;
};

class StoreSlotBackend final : public SlotBackend {
 public:
  StoreSlotBackend(iodirect::Store& store, const SlotL2Config& cfg)
      : store_(store), slot_bytes_(cfg.slot_bytes) {
    slab_ = store_.alloc(cfg.capacity_slots, checked_elem_size(cfg));
    if (!slab_.valid()) throw std::runtime_error("iodirectd L2: alloc failed");
  }
  ~StoreSlotBackend() override {
    try {
      store_.free(slab_);
    } catch (...) {
    }
  }

  const char* name() const override { return "iodirectd"; }
  MemoryTags memory_tags() const override {
    return {MemorySegment::Storage, MemoryResidency::Remote};
  }

  bool write_slots(const uint64_t* slots, const MemoryView* views,
                   size_t n) override {
    const size_t max_ops = iodirect::kMaxBatchOps;
    std::vector<iodirect::Store::Transfer> xf;
    for (size_t base = 0; base < n; base += max_ops) {
      const size_t cnt = std::min(max_ops, n - base);
      xf.assign(cnt, {});
      stage_.resize(cnt * static_cast<size_t>(slot_bytes_));
      for (size_t j = 0; j < cnt; ++j) {
        xf[j] = {slab_, slots[base + j], 1};
        std::memcpy(stage_.data() + j * slot_bytes_, views[base + j].data,
                    static_cast<size_t>(slot_bytes_));
      }
      store_.put_batch(xf.data(), cnt, stage_.data());
    }
    return true;
  }

  bool read_slots(const uint64_t* slots, const MemoryView* views,
                  size_t n) override {
    const size_t max_ops = iodirect::kMaxBatchOps;
    std::vector<iodirect::Store::Transfer> xf;
    for (size_t base = 0; base < n; base += max_ops) {
      const size_t cnt = std::min(max_ops, n - base);
      xf.assign(cnt, {});
      stage_.resize(cnt * static_cast<size_t>(slot_bytes_));
      for (size_t j = 0; j < cnt; ++j) xf[j] = {slab_, slots[base + j], 1};
      store_.get_batch(xf.data(), cnt, stage_.data());
      for (size_t j = 0; j < cnt; ++j) {
        std::memcpy(views[base + j].data, stage_.data() + j * slot_bytes_,
                    static_cast<size_t>(slot_bytes_));
      }
    }
    return true;
  }

 private:
  iodirect::Store& store_;
  uint64_t slot_bytes_;
  iodirect::SlabHandle slab_;
  std::vector<uint8_t> stage_;
};

}  // namespace

LocalSlabL2Adapter::LocalSlabL2Adapter(const SlotL2Config& cfg)
    : SlotL2Adapter(cfg, std::unique_ptr<SlotBackend>(
                             new LocalSlabSlotBackend(cfg))) {}

IodirectStoreL2Adapter::IodirectStoreL2Adapter(iodirect::Store& store,
                                               const SlotL2Config& cfg)
    : SlotL2Adapter(cfg, std::unique_ptr<SlotBackend>(
                             new StoreSlotBackend(store, cfg))) {}

}  // namespace tiering
}  // namespace engine
}  // namespace iodirect
