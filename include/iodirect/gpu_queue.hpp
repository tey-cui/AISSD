#pragma once

// Simulated NVMe-like SQ/CQ + fake doorbell (Tutti/BaM control-plane shape).
//
// BaM three primitives (same names/semantics on CPU emulator + CUDA stubs):
//   1) sq_enqueue  — claim slot, write SQE, mark ready
//   2) sq_submit   — coalesced doorbell publish (BaM nvm_sq_submit / move_tail lite)
//   3) cq_poll     — consume CQE when phase bit matches
//
// SIMULATED: host-memory rings + atomic doorbell — NOT PCIe BAR MMIO, snvme, or P2P.
// Inspiration only: BaM nvm_queue.h / nvm_parallel_queue.h; Tutti libnvm.

#include <cstdint>

namespace iodirect {
namespace gpu_sim {

inline constexpr uint32_t kDefaultQueueDepth = 256;
inline constexpr uint32_t kSqeBytes = 64;  // NVMe command size target
inline constexpr uint32_t kCqeBytes = 16;  // NVMe completion size

enum class SqOpcode : uint32_t {
  Get = 0,
  Put = 1,
};

enum class CqStatus : uint32_t {
  Ok = 0,
  Invalid = 1,
  IoError = 2,
};

#pragma pack(push, 1)
// Layout aims at NVMe 64B command size for a future real mapping.
// Fields are IO Direct semantics (slab/elem), not NVMe OPC/PRP today.
struct Sqe {
  uint32_t opcode = 0;       // SqOpcode
  uint32_t cid = 0;          // command id; echoed in CQE (BaM/NVMe CID)
  uint64_t slab_id = 0;
  uint64_t offset_elems = 0;
  uint64_t n_elems = 0;
  uint32_t elem_size = 0;
  uint32_t reserved0 = 0;
  uint64_t buf_iova = 0;     // SIMULATED IOVA: host pointer bits (not bus addr)
  uint8_t pad[16]{};         // pad to 64B
};

struct Cqe {
  uint32_t cid = 0;          // matches SQE.cid
  uint32_t status = 0;       // CqStatus
  uint32_t phase = 0;        // NVMe-like phase bit (flips each CQ wrap)
  uint32_t reserved = 0;
};
#pragma pack(pop)

static_assert(sizeof(Sqe) == kSqeBytes, "Sqe must be 64B like NVMe cmd");
static_assert(sizeof(Cqe) == kCqeBytes, "Cqe must be 16B like NVMe cpl");

// Shared queue pair: device producers + host simulator consumer.
struct QueuePair {
  Sqe* sq = nullptr;
  Cqe* cq = nullptr;
  uint32_t* ready = nullptr;  // per-slot ready marks for coalesce (1=ready)
  uint32_t depth = 0;

  // Monotonic indices; slot = index % depth.
  uint32_t sq_tail = 0;       // next free SQ slot (device fetch-add)
  uint32_t sq_head = 0;       // simulator drain cursor
  uint32_t cq_tail = 0;       // next CQE write index (simulator)
  uint32_t cq_head = 0;       // device poll cursor
  uint32_t doorbell = 0;      // published SQ tail (fake MMIO)
  uint32_t cq_phase = 1;      // phase written into new CQEs; flips on wrap
  uint32_t expected_phase = 1;  // phase device expects at cq_head
  uint32_t submitted = 0;
  uint32_t completed = 0;
  uint32_t coalesce_rings = 0;  // successful sq_submit advances
};

#if defined(__CUDA_ARCH__)
__device__ __forceinline__ uint32_t atomic_fetch_add_u32(uint32_t* p,
                                                        uint32_t v) {
  return atomicAdd(p, v);
}
__device__ __forceinline__ void atomic_store_u32(uint32_t* p, uint32_t v) {
  (void)atomicExch(p, v);
}
__device__ __forceinline__ uint32_t atomic_load_u32(const uint32_t* p) {
  return *((const volatile uint32_t*)p);
}
__device__ __forceinline__ bool atomic_cas_u32(uint32_t* p, uint32_t expect,
                                              uint32_t desire) {
  return atomicCAS(p, expect, desire) == expect;
}
#define IODIRECT_GPU_FN __device__ __forceinline__
#else
inline uint32_t atomic_fetch_add_u32(uint32_t* p, uint32_t v) {
  return __atomic_fetch_add(p, v, __ATOMIC_ACQ_REL);
}
inline void atomic_store_u32(uint32_t* p, uint32_t v) {
  __atomic_store_n(p, v, __ATOMIC_RELEASE);
}
inline uint32_t atomic_load_u32(const uint32_t* p) {
  return __atomic_load_n(p, __ATOMIC_ACQUIRE);
}
inline bool atomic_cas_u32(uint32_t* p, uint32_t expect, uint32_t desire) {
  return __atomic_compare_exchange_n(p, &expect, desire, false, __ATOMIC_ACQ_REL,
                                     __ATOMIC_ACQUIRE);
}
#define IODIRECT_GPU_FN inline
#endif

// (1) Enqueue: claim slot, write SQE, mark ready. Does NOT ring doorbell.
IODIRECT_GPU_FN bool sq_enqueue(QueuePair* qp, const Sqe& sqe,
                                uint32_t* out_cid) {
  if (qp == nullptr || qp->depth == 0 || qp->sq == nullptr ||
      qp->ready == nullptr) {
    return false;
  }
  const uint32_t slot = atomic_fetch_add_u32(&qp->sq_tail, 1);
  const uint32_t idx = slot % qp->depth;
  Sqe local = sqe;
  if (local.cid == 0) local.cid = slot & 0xffffu;  // NVMe CID is 16-bit-ish
  qp->sq[idx] = local;
  // Publish ready after SQE store (BaM tail_mark analog, lite).
  atomic_store_u32(&qp->ready[idx], 1);
  if (out_cid) *out_cid = local.cid;
  (void)atomic_fetch_add_u32(&qp->submitted, 1);
  return true;
}

// (2) Coalesced doorbell: advance doorbell through contiguous ready slots.
// Returns new doorbell value. BaM-inspired move_tail amortization.
IODIRECT_GPU_FN uint32_t sq_submit(QueuePair* qp) {
  if (qp == nullptr || qp->depth == 0 || qp->ready == nullptr) return 0;
  for (int spin = 0; spin < 64; ++spin) {
    const uint32_t db = atomic_load_u32(&qp->doorbell);
    const uint32_t tail = atomic_load_u32(&qp->sq_tail);
    uint32_t next = db;
    while (next != tail) {
      const uint32_t idx = next % qp->depth;
      if (atomic_load_u32(&qp->ready[idx]) == 0) break;
      ++next;
    }
    if (next == db) return db;
    if (atomic_cas_u32(&qp->doorbell, db, next)) {
      (void)atomic_fetch_add_u32(&qp->coalesce_rings, 1);
      return next;
    }
  }
  return atomic_load_u32(&qp->doorbell);
}

// Alias kept for earlier call sites / docs.
IODIRECT_GPU_FN void ring_doorbell(QueuePair* qp) { (void)sq_submit(qp); }

// Clear ready marks for drained range [old_head, new_head).
IODIRECT_GPU_FN void sq_clear_ready(QueuePair* qp, uint32_t old_head,
                                    uint32_t new_head) {
  if (qp == nullptr || qp->ready == nullptr) return;
  for (uint32_t i = old_head; i != new_head; ++i) {
    atomic_store_u32(&qp->ready[i % qp->depth], 0);
  }
}

// (3) Poll one CQE if phase matches (BaM/NVMe phase-bit ready check).
IODIRECT_GPU_FN bool cq_poll(QueuePair* qp, Cqe* out) {
  if (qp == nullptr || out == nullptr || qp->depth == 0 || qp->cq == nullptr) {
    return false;
  }
  const uint32_t head = atomic_load_u32(&qp->cq_head);
  const uint32_t tail = atomic_load_u32(&qp->cq_tail);
  if (head == tail) return false;
  const uint32_t idx = head % qp->depth;
  const Cqe cqe = qp->cq[idx];
  const uint32_t expect = atomic_load_u32(&qp->expected_phase);
  if (cqe.phase != expect) return false;  // not ready / torn write
  *out = cqe;
  const uint32_t new_head = head + 1;
  atomic_store_u32(&qp->cq_head, new_head);
  // Flip expected phase when wrapping the ring (BaM cq head wrap).
  if (new_head % qp->depth == 0) {
    atomic_store_u32(&qp->expected_phase, expect ^ 1u);
  }
  return true;
}

IODIRECT_GPU_FN uint32_t cq_pending(const QueuePair* qp) {
  if (qp == nullptr) return 0;
  const uint32_t head = atomic_load_u32(&qp->cq_head);
  const uint32_t tail = atomic_load_u32(&qp->cq_tail);
  return tail - head;
}

#undef IODIRECT_GPU_FN

}  // namespace gpu_sim
}  // namespace iodirect
