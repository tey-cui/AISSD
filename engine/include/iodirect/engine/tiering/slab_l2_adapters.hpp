#pragma once

// Slab-backed L2 adapters.
//
//  * LocalSlabL2Adapter     — in-process SlabStore, same layout the LocalSlab
//                             gpu_sim backend uses (Windows / unit tests).
//  * IodirectStoreL2Adapter — slots live in one slab on iodirectd, moved with
//                             Store::put_batch / get_batch (<= kMaxBatchOps per
//                             RPC). This is the first remote L2 (locked
//                             decision: iodirectd only; no Redis/S3).
//
// iodirectd has no keyed-exists RPC, so the key -> slot directory, lock
// refcounts and capacity accounting are adapter-local (SlotL2Adapter). The
// adapter takes exclusive use of the Store connection's I/O while it is alive:
// the Store client is not thread-safe, only the adapter worker touches it
// after construction.
//
// Device-side KV (GPU HBM <-> storage) stays in KvIoConnector/gpu_sim; L2
// adapters never call gpu_sim.

#include "iodirect/engine/tiering/slot_l2_adapter.hpp"
#include "iodirect/store.hpp"

#include <memory>

namespace iodirect {
namespace engine {
namespace tiering {

class LocalSlabL2Adapter final : public SlotL2Adapter {
 public:
  explicit LocalSlabL2Adapter(const SlotL2Config& cfg);
};

class IodirectStoreL2Adapter final : public SlotL2Adapter {
 public:
  // `store` must outlive the adapter.
  IodirectStoreL2Adapter(iodirect::Store& store, const SlotL2Config& cfg);
};

}  // namespace tiering
}  // namespace engine
}  // namespace iodirect
