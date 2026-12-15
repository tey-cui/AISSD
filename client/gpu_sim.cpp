#include "iodirect/gpu_sim.hpp"

#include "iodirect/error.hpp"
#include "time.hpp"

#include <chrono>
#include <cstring>
#include <stdexcept>
#include <thread>

#if IODIRECT_HAS_CUDA
namespace iodirect {
namespace gpu_sim {
bool cuda_submit_batch(QueuePair* qp, const Sqe* sqes, size_t count);
bool cuda_device_present();
}  // namespace gpu_sim
}  // namespace iodirect
#endif

namespace iodirect {
namespace gpu_sim {
namespace {

void cpu_device_submit_batch(QueuePair* qp, const Sqe* sqes, size_t count) {
  // Emulated device threads: each SQE is one "thread" of work; one doorbell
  // ring for the whole batch (Tutti-like O(1) host hand-off at batch edge).
  for (size_t i = 0; i < count; ++i) {
    if (!sq_enqueue(qp, sqes[i], nullptr)) {
      throw Error(Status::IoError, "cpu device sq_enqueue failed");
    }
  }
  ring_doorbell(qp);
}

}  // namespace

GpuIoRuntime::GpuIoRuntime(Store& store, uint32_t queue_depth)
    : store_(store), depth_(queue_depth == 0 ? kDefaultQueueDepth : queue_depth) {
  sq_mem_.assign(depth_, Sqe{});
  cq_mem_.assign(depth_, Cqe{});
  qp_.sq = sq_mem_.data();
  qp_.cq = cq_mem_.data();
  qp_.depth = depth_;
  qp_.cq_phase = 1;
}

GpuIoRuntime::~GpuIoRuntime() { stop(); }

void GpuIoRuntime::start() {
  bool expected = false;
  if (!run_.compare_exchange_strong(expected, true)) return;
  sim_thread_ = std::thread([this] { simulator_main(); });
}

void GpuIoRuntime::stop() {
  if (!run_.exchange(false)) {
    if (sim_thread_.joinable()) {
      // already stopped
    }
    return;
  }
  wake_cv_.notify_all();
  if (sim_thread_.joinable()) sim_thread_.join();
}

void GpuIoRuntime::reset_stats() {
  std::lock_guard<std::mutex> lock(stats_mu_);
  stats_ = {};
}

bool GpuIoRuntime::cuda_kernels_available() {
#if IODIRECT_HAS_CUDA
  return cuda_device_present();
#else
  return false;
#endif
}

DeviceBackend GpuIoRuntime::resolve_backend(DeviceBackend requested) {
  if (requested == DeviceBackend::Cuda && !cuda_kernels_available()) {
    return DeviceBackend::CpuEmulator;
  }
  return requested;
}

CqStatus GpuIoRuntime::execute_sqe(const Sqe& sqe) {
  if (sqe.n_elems == 0 || sqe.elem_size == 0 || sqe.buf_iova == 0) {
    return CqStatus::Invalid;
  }
  SlabHandle slab;
  slab.slab_id = sqe.slab_id;
  slab.elem_size = sqe.elem_size;
  slab.n_elems = 0;
  auto* buf = reinterpret_cast<void*>(static_cast<uintptr_t>(sqe.buf_iova));
  try {
    if (static_cast<SqOpcode>(sqe.opcode) == SqOpcode::Get) {
      store_.get(slab, sqe.offset_elems, sqe.n_elems, buf);
    } else if (static_cast<SqOpcode>(sqe.opcode) == SqOpcode::Put) {
      store_.put(slab, sqe.offset_elems, sqe.n_elems, buf);
    } else {
      return CqStatus::Invalid;
    }
  } catch (...) {
    return CqStatus::IoError;
  }
  return CqStatus::Ok;
}

uint32_t GpuIoRuntime::drain_once() {
  const uint32_t published = atomic_load_u32(&qp_.doorbell);
  uint32_t head = atomic_load_u32(&qp_.sq_head);
  uint32_t n = 0;
  uint64_t bytes = 0;

  while (head != published) {
    const uint32_t idx = head % qp_.depth;
    const Sqe sqe = qp_.sq[idx];
    const CqStatus st = execute_sqe(sqe);

    const uint32_t ctail = atomic_load_u32(&qp_.cq_tail);
    const uint32_t cidx = ctail % qp_.depth;
    Cqe cqe{};
    cqe.cid = sqe.cid;
    cqe.status = static_cast<uint32_t>(st);
    cqe.phase = atomic_load_u32(&qp_.cq_phase);
    qp_.cq[cidx] = cqe;
    atomic_store_u32(&qp_.cq_tail, ctail + 1);
    (void)atomic_fetch_add_u32(&qp_.completed, 1);

    bytes += sqe.n_elems * static_cast<uint64_t>(sqe.elem_size);
    ++head;
    ++n;
  }
  if (n > 0) {
    atomic_store_u32(&qp_.sq_head, head);
    std::lock_guard<std::mutex> lock(stats_mu_);
    stats_.cqes_completed += n;
    stats_.bytes_moved += bytes;
    stats_.drain_batches += 1;
  }
  return n;
}

void GpuIoRuntime::simulator_main() {
  while (run_.load(std::memory_order_acquire)) {
    const uint32_t drained = drain_once();
    if (drained == 0) {
      std::unique_lock<std::mutex> lock(wake_mu_);
      wake_cv_.wait_for(lock, std::chrono::microseconds(50), [this] {
        return !run_.load(std::memory_order_acquire) ||
               atomic_load_u32(&qp_.doorbell) != atomic_load_u32(&qp_.sq_head);
      });
    }
  }
  // Final drain on shutdown.
  drain_once();
}

void GpuIoRuntime::device_submit(const Sqe* sqes, size_t count,
                                DeviceBackend backend) {
  if (count == 0) return;
  if (!run_.load(std::memory_order_acquire)) start();

  backend = resolve_backend(backend);
  {
    std::lock_guard<std::mutex> lock(stats_mu_);
    stats_.sqes_submitted += count;
    stats_.doorbell_rings += 1;
  }

  if (backend == DeviceBackend::Cuda) {
#if IODIRECT_HAS_CUDA
    if (!cuda_submit_batch(&qp_, sqes, count)) {
      throw Error(Status::IoError, "cuda device submit failed");
    }
#else
    cpu_device_submit_batch(&qp_, sqes, count);
#endif
  } else {
    cpu_device_submit_batch(&qp_, sqes, count);
  }

  wake_cv_.notify_all();
}

void GpuIoRuntime::device_get(const SlabHandle& slab, uint64_t offset_elems,
                             uint64_t n_elems, void* host_buf,
                             DeviceBackend backend) {
  Sqe sqe{};
  sqe.opcode = static_cast<uint32_t>(SqOpcode::Get);
  sqe.slab_id = slab.slab_id;
  sqe.offset_elems = offset_elems;
  sqe.n_elems = n_elems;
  sqe.elem_size = slab.elem_size;
  sqe.buf_iova = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(host_buf));
  device_submit(&sqe, 1, backend);
}

void GpuIoRuntime::device_put(const SlabHandle& slab, uint64_t offset_elems,
                             uint64_t n_elems, const void* host_buf,
                             DeviceBackend backend) {
  Sqe sqe{};
  sqe.opcode = static_cast<uint32_t>(SqOpcode::Put);
  sqe.slab_id = slab.slab_id;
  sqe.offset_elems = offset_elems;
  sqe.n_elems = n_elems;
  sqe.elem_size = slab.elem_size;
  sqe.buf_iova = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(host_buf));
  device_submit(&sqe, 1, backend);
}

uint32_t GpuIoRuntime::poll_cq_available(std::vector<Cqe>* out) {
  uint32_t n = 0;
  Cqe cqe{};
  while (cq_poll(&qp_, &cqe)) {
    if (out) out->push_back(cqe);
    ++n;
  }
  return n;
}

uint32_t GpuIoRuntime::wait_cq(uint32_t min_completions, uint64_t timeout_ns) {
  const uint64_t t0 = mono_ns();
  uint32_t got = 0;
  std::vector<Cqe> sink;
  while (got < min_completions) {
    got += poll_cq_available(&sink);
    if (got >= min_completions) break;
    // Nudge simulator in case doorbell raced.
    wake_cv_.notify_all();
    if (mono_ns() - t0 > timeout_ns) {
      throw Error(Status::IoError, "wait_cq timeout");
    }
    std::this_thread::sleep_for(std::chrono::microseconds(10));
  }
  return got;
}

}  // namespace gpu_sim
}  // namespace iodirect
