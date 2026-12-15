#pragma once

// Simulated NVMe-like SQ/CQ + fake doorbell for Tutti-style GPU-initiated IO.
// SIMULATED — not a real PCIe BAR doorbell, snvme queue, or P2P DMA path.
// Inspiration (ideas only): Tutti/BaM GPU SQE write → doorbell → CQ poll.
//
// Queue counters use portable atomic helpers so the SAME enqueue/doorbell/poll
// APIs compile for CPU device-emulator and CUDA __device__ code.

#include <cstdint>

namespace iodirect {
namespace gpu_sim {

inline constexpr uint32_t kDefaultQueueDepth = 256;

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
struct Sqe {
  uint32_t opcode = 0;       // SqOpcode
  uint32_t cid = 0;          // command id (echoed in CQE)
  uint64_t slab_id = 0;
  uint64_t offset_elems = 0;
  uint64_t n_elems = 0;
  uint32_t elem_size = 0;
  uint32_t reserved = 0;
  uint64_t buf_iova = 0;     // simulated IOVA: host pointer bits
};

struct Cqe {
  uint32_t cid = 0;
  uint32_t status = 0;       // CqStatus
  uint32_t phase = 0;        // NVMe-like phase bit
  uint32_t reserved = 0;
};
#pragma pack(pop)

static_assert(sizeof(Sqe) == 48, "Sqe size");
static_assert(sizeof(Cqe) == 16, "Cqe size");

// Shared queue pair visible to "device" threads and the host simulator.
// Counters live in host (or pinned) memory; CUDA path treats them as
// emulated doorbells — NOT GPU MMIO BAR writes.
struct QueuePair {
  Sqe* sq = nullptr;
  Cqe* cq = nullptr;
  uint32_t depth = 0;

  // Monotonic indices (wrap via % depth for slot).
  uint32_t sq_tail = 0;      // next free SQ slot (device fetch-add)
  uint32_t sq_head = 0;      // simulator drain index
  uint32_t cq_tail = 0;      // next CQE slot (simulator)
  uint32_t cq_head = 0;      // device poll index
  uint32_t doorbell = 0;     // last published sq_tail (fake MMIO)
  uint32_t cq_phase = 1;     // phase written into new CQEs
  uint32_t submitted = 0;
  uint32_t completed = 0;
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
#define IODIRECT_GPU_FN inline
#endif

IODIRECT_GPU_FN bool sq_enqueue(QueuePair* qp, const Sqe& sqe,
                                uint32_t* out_cid) {
  if (qp == nullptr || qp->depth == 0 || qp->sq == nullptr) return false;
  const uint32_t slot = atomic_fetch_add_u32(&qp->sq_tail, 1);
  const uint32_t idx = slot % qp->depth;
  Sqe local = sqe;
  if (local.cid == 0) local.cid = slot;
  qp->sq[idx] = local;
  if (out_cid) *out_cid = local.cid;
  (void)atomic_fetch_add_u32(&qp->submitted, 1);
  return true;
}

// Fake doorbell ring: publish current sq_tail so the simulator may drain.
IODIRECT_GPU_FN void ring_doorbell(QueuePair* qp) {
  if (qp == nullptr) return;
  const uint32_t tail = atomic_load_u32(&qp->sq_tail);
  atomic_store_u32(&qp->doorbell, tail);
}

// Poll one CQE if available. Returns true when a completion is consumed.
IODIRECT_GPU_FN bool cq_poll(QueuePair* qp, Cqe* out) {
  if (qp == nullptr || out == nullptr || qp->depth == 0 || qp->cq == nullptr) {
    return false;
  }
  const uint32_t head = atomic_load_u32(&qp->cq_head);
  const uint32_t tail = atomic_load_u32(&qp->cq_tail);
  if (head == tail) return false;
  const uint32_t idx = head % qp->depth;
  *out = qp->cq[idx];
  atomic_store_u32(&qp->cq_head, head + 1);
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
