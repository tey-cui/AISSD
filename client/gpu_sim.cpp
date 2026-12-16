#include "iodirect/gpu_sim.hpp"

#include "iodirect/error.hpp"
#include "slab_store.hpp"
#include "time.hpp"

#include <chrono>
#include <cstring>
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
  for (size_t i = 0; i < count; ++i) {
    if (!sq_enqueue(qp, sqes[i], nullptr)) {
      throw Error(Status::IoError, "cpu device sq_enqueue failed");
    }
  }
  // One coalesced submit for the batch (BaM doorbell amortization).
  (void)sq_submit(qp);
}

}  // namespace

CqStatus StoreIoBackend::execute(const Sqe& sqe) {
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

struct LocalSlabIoBackend::Impl {
  SlabStore store;
  explicit Impl(uint64_t max_bytes) : store(max_bytes) {}
};

LocalSlabIoBackend::LocalSlabIoBackend(uint64_t max_bytes)
    : impl_(std::make_unique<Impl>(max_bytes)) {}

LocalSlabIoBackend::~LocalSlabIoBackend() = default;

SlabStore& LocalSlabIoBackend::slab_store() { return impl_->store; }

SlabHandle LocalSlabIoBackend::alloc(uint64_t n_elems, uint32_t elem_size) {
  const uint64_t id = impl_->store.alloc(n_elems, elem_size);
  if (id == 0) throw Error(Status::OutOfSpace, "local slab alloc");
  SlabHandle h;
  h.slab_id = id;
  h.n_elems = n_elems;
  h.elem_size = elem_size;
  return h;
}

void LocalSlabIoBackend::free(const SlabHandle& slab) {
  if (!impl_->store.free(slab.slab_id)) {
    throw Error(Status::NotFound, "local slab free");
  }
}

CqStatus LocalSlabIoBackend::execute(const Sqe& sqe) {
  if (sqe.n_elems == 0 || sqe.elem_size == 0 || sqe.buf_iova == 0) {
    return CqStatus::Invalid;
  }
  auto* buf = reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(sqe.buf_iova));
  if (static_cast<SqOpcode>(sqe.opcode) == SqOpcode::Get) {
    return impl_->store.read(sqe.slab_id, sqe.offset_elems, sqe.n_elems,
                             sqe.elem_size, buf)
               ? CqStatus::Ok
               : CqStatus::Invalid;
  }
  if (static_cast<SqOpcode>(sqe.opcode) == SqOpcode::Put) {
    return impl_->store.write(sqe.slab_id, sqe.offset_elems, sqe.n_elems,
                              sqe.elem_size, buf)
               ? CqStatus::Ok
               : CqStatus::Invalid;
  }
  return CqStatus::Invalid;
}

void GpuIoRuntime::init_queues(uint32_t depth) {
  depth_ = depth == 0 ? kDefaultQueueDepth : depth;
  sq_mem_.assign(depth_, Sqe{});
  cq_mem_.assign(depth_, Cqe{});
  ready_mem_.assign(depth_, 0);
  qp_ = {};
  qp_.sq = sq_mem_.data();
  qp_.cq = cq_mem_.data();
  qp_.ready = ready_mem_.data();
  qp_.depth = depth_;
  qp_.cq_phase = 1;
  qp_.expected_phase = 1;
}

GpuIoRuntime::GpuIoRuntime(std::unique_ptr<IoBackend> backend, uint32_t depth)
    : backend_(std::move(backend)) {
  init_queues(depth);
}

GpuIoRuntime::GpuIoRuntime(Store& store, uint32_t queue_depth)
    : GpuIoRuntime(std::unique_ptr<IoBackend>(new StoreIoBackend(store)),
                   queue_depth) {}

GpuIoRuntime::GpuIoRuntime(std::unique_ptr<LocalSlabIoBackend> local,
                           uint32_t queue_depth)
    : local_ptr_(local.get()) {
  backend_ = std::move(local);
  init_queues(queue_depth);
  inline_drain_ = true;  // BaM-like: avoid extra host thread hop for demos
}

std::unique_ptr<GpuIoRuntime> GpuIoRuntime::create_local(uint64_t max_bytes,
                                                         uint32_t queue_depth) {
  auto local = std::make_unique<LocalSlabIoBackend>(max_bytes);
  return std::make_unique<GpuIoRuntime>(std::move(local), queue_depth);
}

GpuIoRuntime::~GpuIoRuntime() { stop(); }

LocalSlabIoBackend* GpuIoRuntime::local_backend() { return local_ptr_; }

void GpuIoRuntime::start() {
  // Inline-drain mode: submitter is the controller; no background thread.
  if (inline_drain_) return;
  bool expected = false;
  if (!run_.compare_exchange_strong(expected, true)) return;
  sim_thread_ = std::thread([this] { simulator_main(); });
}

void GpuIoRuntime::stop() {
  if (!run_.exchange(false)) return;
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

uint32_t GpuIoRuntime::drain_once() {
  const uint32_t published = atomic_load_u32(&qp_.doorbell);
  uint32_t head = atomic_load_u32(&qp_.sq_head);
  uint32_t n = 0;
  uint64_t bytes = 0;
  const uint32_t old_head = head;

  while (head != published) {
    const uint32_t idx = head % qp_.depth;
    const Sqe sqe = qp_.sq[idx];
    const CqStatus st = backend_->execute(sqe);

    const uint32_t ctail = atomic_load_u32(&qp_.cq_tail);
    const uint32_t cidx = ctail % qp_.depth;
    Cqe cqe{};
    cqe.cid = sqe.cid;
    cqe.status = static_cast<uint32_t>(st);
    cqe.phase = atomic_load_u32(&qp_.cq_phase);
    qp_.cq[cidx] = cqe;
    const uint32_t new_ctail = ctail + 1;
    atomic_store_u32(&qp_.cq_tail, new_ctail);
    // Flip producer phase when CQ wraps (pairs with device expected_phase).
    if (new_ctail % qp_.depth == 0) {
      const uint32_t ph = atomic_load_u32(&qp_.cq_phase);
      atomic_store_u32(&qp_.cq_phase, ph ^ 1u);
    }
    (void)atomic_fetch_add_u32(&qp_.completed, 1);

    bytes += sqe.n_elems * static_cast<uint64_t>(sqe.elem_size);
    ++head;
    ++n;
  }
  if (n > 0) {
    sq_clear_ready(&qp_, old_head, head);
    atomic_store_u32(&qp_.sq_head, head);
    std::lock_guard<std::mutex> lock(stats_mu_);
    stats_.cqes_completed += n;
    stats_.bytes_moved += bytes;
    stats_.drain_batches += 1;
    stats_.coalesce_rings = qp_.coalesce_rings;
  }
  return n;
}

void GpuIoRuntime::simulator_main() {
  while (run_.load(std::memory_order_acquire)) {
    const uint32_t drained = drain_once();
    if (drained == 0) {
      std::unique_lock<std::mutex> lock(wake_mu_);
      wake_cv_.wait_for(lock, std::chrono::microseconds(5), [this] {
        return !run_.load(std::memory_order_acquire) ||
               atomic_load_u32(&qp_.doorbell) != atomic_load_u32(&qp_.sq_head);
      });
    }
  }
  drain_once();
}

void GpuIoRuntime::device_submit(const Sqe* sqes, size_t count,
                                DeviceBackend backend) {
  if (count == 0) return;
  if (!inline_drain_) {
    if (!run_.load(std::memory_order_acquire)) start();
  }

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

  if (inline_drain_) {
    // Submitter acts as the "controller" drain (sim of BaM NVMe processing).
    drain_once();
  } else {
    wake_cv_.notify_all();
  }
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
    // BaM-like busy poll first (amortize simulator wake), then short sleep.
    for (int spin = 0; spin < 256 && got < min_completions; ++spin) {
      wake_cv_.notify_all();
      got += poll_cq_available(&sink);
    }
    if (got >= min_completions) break;
    if (mono_ns() - t0 > timeout_ns) {
      throw Error(Status::IoError, "wait_cq timeout");
    }
    std::this_thread::sleep_for(std::chrono::microseconds(1));
  }
  return got;
}

}  // namespace gpu_sim
}  // namespace iodirect
