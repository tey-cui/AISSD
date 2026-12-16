#pragma once

// StorageManager: LMCache StorageManager analogue for AISSD.
//
//   engine pages (KvPageManager, L0)
//        ^ retrieve()                    | admit()
//        |                               v
//   L1Manager (host DRAM chunk store; state machine + TTL tickets)
//        ^ PrefetchController            | StoreController
//        |  (async L2 lookup/lock/load)  v  (async push, read-lock across store)
//   L2Adapter (iodirectd Store | LocalSlab | Mock)     <- EvictionController
//                                                         (L1 + L2 watermark LRU)
//
// The engine thread never blocks on L2 stores; it blocks on L2 only when it
// waits for a prefetch result it actually needs. All methods are thread-safe:
// several engines/threads may share one StorageManager.
//
// The StorageManager takes exclusive ownership of the adapter's completion
// queues (store/lookup/load notifiers). Do not mix with KvTierManager on the
// same adapter.

#include "iodirect/engine/kv_page_manager.hpp"
#include "iodirect/engine/tiering/eviction_controller.hpp"
#include "iodirect/engine/tiering/kv_tier_manager.hpp"
#include "iodirect/engine/tiering/l1_manager.hpp"
#include "iodirect/engine/tiering/prefetch_controller.hpp"
#include "iodirect/engine/tiering/store_controller.hpp"
#include "iodirect/engine/types.hpp"

#include <memory>
#include <vector>

namespace iodirect {
namespace engine {
namespace tiering {

struct StorageManagerConfig {
  uint64_t l1_capacity_chunks = 64;
  int64_t l1_write_ttl_ms = 30000;
  int64_t l1_read_ttl_ms = 30000;
  StoreControllerConfig store;
  PrefetchControllerConfig prefetch;
  EvictionConfig eviction;
  bool eviction_thread = true;
  int64_t shutdown_drain_ms = 10000;
};

struct AdmitResult {
  uint32_t admitted = 0;         // new chunks now in L1 (L2 push is async)
  uint32_t already_present = 0;  // chunk already in L1
  uint32_t skipped_oom = 0;      // L1 full even after eviction
};

class StorageManager {
 public:
  StorageManager(const ModelConfig& cfg, const TieringConfig& tcfg,
                 const StorageManagerConfig& scfg, std::shared_ptr<L2Adapter> l2);
  ~StorageManager();

  // Stop controllers, drain pending L2 stores. Idempotent.
  void shutdown();

  uint32_t chunk_tokens() const { return chunk_tokens_; }
  uint32_t pages_per_chunk() const { return pages_per_chunk_; }
  uint64_t chunk_bytes() const { return chunk_bytes_; }
  std::vector<ObjectKey> chunk_keys(const std::vector<uint32_t>& tokens) const;

  // --- read path (async) ---
  PrefetchId submit_prefetch(const std::vector<uint32_t>& tokens,
                             PrefetchLockMode mode = PrefetchLockMode::Lock);
  // Blocks for the result; a timed-out request comes back with timed_out set
  // and ready_chunks == 0.
  PrefetchResult wait_prefetch(PrefetchId id);
  // Copies ready chunks into mapped pages [0, ready*pages_per_chunk) of
  // req_id, releases the L1 read locks, returns chunks restored.
  uint32_t retrieve(PrefetchResult& res, KvPageManager& pages, uint32_t req_id,
                    std::vector<TimelineEvent>* timeline = nullptr);
  // Release L1 read locks without copying. Idempotent.
  void release(PrefetchResult& res);

  // --- write path ---
  // Copies full chunks [from_chunk, n_full) out of the pages into L1. The L2
  // push is asynchronous (StoreController).
  AdmitResult admit(const std::vector<uint32_t>& tokens, uint32_t from_chunk,
                    KvPageManager& pages, uint32_t req_id,
                    std::vector<TimelineEvent>* timeline = nullptr);

  // Wait until every admitted chunk has reached L2 (or failed).
  bool flush(int64_t timeout_ms = 10000);

  L1Manager& l1() { return l1_; }
  StoreController& store() { return store_; }
  PrefetchController& prefetch() { return prefetch_; }
  EvictionController& eviction() { return eviction_; }
  L2Adapter& l2() { return *l2_; }

 private:
  ModelConfig cfg_;
  TieringConfig tcfg_;
  StorageManagerConfig scfg_;
  std::shared_ptr<L2Adapter> l2_;
  uint32_t chunk_tokens_ = 0;
  uint32_t pages_per_chunk_ = 0;
  uint64_t chunk_bytes_ = 0;

  L1Manager l1_;
  EvictionController eviction_;
  StoreController store_;
  PrefetchController prefetch_;
  bool shut_ = false;
  std::mutex shut_mu_;
};

}  // namespace tiering
}  // namespace engine
}  // namespace iodirect
