#pragma once

// Host runtime for the simulated Tutti/BaM-like GPU IO path.
// SIMULATED control plane: sq_enqueue → sq_submit (coalesced doorbell) → cq_poll.
// Data plane options:
//   - StoreBackend: existing Store ↔ Unix/TCP iodirectd  (real IPC, remote-ish)
//   - LocalSlabBackend: in-process SlabStore             (sim hot path, no socket)

#include "iodirect/gpu_queue.hpp"
#include "iodirect/store.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace iodirect {

class SlabStore;  // common/slab_store.hpp

namespace gpu_sim {

enum class DeviceBackend {
  CpuEmulator,
  Cuda,
};

enum class IoBackendKind {
  StoreRpc,   // via Store client (Unix/TCP)
  LocalSlab,  // in-process slabs (bypass socket)
};

inline const char* device_backend_name(DeviceBackend b) {
  switch (b) {
    case DeviceBackend::CpuEmulator:
      return "cpu-emulator (simulated device threads)";
    case DeviceBackend::Cuda:
      return "cuda (kernels when available; else cpu fallback)";
    default:
      return "unknown";
  }
}

inline const char* io_backend_name(IoBackendKind k) {
  switch (k) {
    case IoBackendKind::StoreRpc:
      return "store-rpc (Unix/TCP iodirectd)";
    case IoBackendKind::LocalSlab:
      return "local-slab (in-process; SIMULATED data plane)";
    default:
      return "unknown";
  }
}

inline const char* simulation_disclaimer() {
  return "SIMULATED: fake coalesced doorbell + host SQ/CQ; not snvme/PCIe/P2P NVMe";
}

struct RuntimeStats {
  uint64_t sqes_submitted = 0;
  uint64_t cqes_completed = 0;
  uint64_t bytes_moved = 0;
  uint64_t doorbell_rings = 0;   // sq_submit calls from device_submit
  uint64_t coalesce_rings = 0;   // successful doorbell advances inside sq_submit
  uint64_t drain_batches = 0;
};

class IoBackend {
 public:
  virtual ~IoBackend() = default;
  virtual CqStatus execute(const Sqe& sqe) = 0;
  virtual IoBackendKind kind() const = 0;
};

class StoreIoBackend final : public IoBackend {
 public:
  explicit StoreIoBackend(Store& store) : store_(store) {}
  CqStatus execute(const Sqe& sqe) override;
  IoBackendKind kind() const override { return IoBackendKind::StoreRpc; }

 private:
  Store& store_;
};

class LocalSlabIoBackend final : public IoBackend {
 public:
  explicit LocalSlabIoBackend(uint64_t max_bytes = 256ull << 20);
  ~LocalSlabIoBackend() override;

  SlabHandle alloc(uint64_t n_elems, uint32_t elem_size);
  void free(const SlabHandle& slab);

  CqStatus execute(const Sqe& sqe) override;
  IoBackendKind kind() const override { return IoBackendKind::LocalSlab; }
  SlabStore& slab_store();

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

class GpuIoRuntime {
 public:
  // Store-backed (remote IPC) constructor.
  explicit GpuIoRuntime(Store& store, uint32_t queue_depth = kDefaultQueueDepth);

  // Local in-process slab constructor (no server required).
  // Enables inline drain by default (submitter drains SQ → lower demo latency).
  explicit GpuIoRuntime(std::unique_ptr<LocalSlabIoBackend> local,
                        uint32_t queue_depth = kDefaultQueueDepth);

  // Convenience factory for the Windows / no-server story.
  static std::unique_ptr<GpuIoRuntime> create_local(
      uint64_t max_bytes = 256ull << 20, uint32_t queue_depth = kDefaultQueueDepth);

  ~GpuIoRuntime();

  GpuIoRuntime(const GpuIoRuntime&) = delete;
  GpuIoRuntime& operator=(const GpuIoRuntime&) = delete;

  QueuePair* queue() { return &qp_; }
  const QueuePair* queue() const { return &qp_; }
  IoBackendKind io_backend() const { return backend_->kind(); }

  // When using LocalSlabIoBackend, allocate slabs here.
  LocalSlabIoBackend* local_backend();

  // If true, device_submit drains SQ on the calling thread (good for LocalSlab).
  void set_inline_drain(bool enabled) { inline_drain_ = enabled; }
  bool inline_drain() const { return inline_drain_; }

  void start();
  void stop();

  // Enqueue SQEs then one sq_submit (coalesced doorbell).
  void device_submit(const Sqe* sqes, size_t count,
                     DeviceBackend backend = DeviceBackend::CpuEmulator);

  void device_get(const SlabHandle& slab, uint64_t offset_elems,
                  uint64_t n_elems, void* host_buf,
                  DeviceBackend backend = DeviceBackend::CpuEmulator);
  void device_put(const SlabHandle& slab, uint64_t offset_elems,
                  uint64_t n_elems, const void* host_buf,
                  DeviceBackend backend = DeviceBackend::CpuEmulator);

  uint32_t wait_cq(uint32_t min_completions,
                   uint64_t timeout_ns = 5'000'000'000ull);
  uint32_t poll_cq_available(std::vector<Cqe>* out = nullptr);

  const RuntimeStats& stats() const { return stats_; }
  void reset_stats();

  static DeviceBackend resolve_backend(DeviceBackend requested);
  static bool cuda_kernels_available();

 private:
  explicit GpuIoRuntime(std::unique_ptr<IoBackend> backend, uint32_t depth);
  void init_queues(uint32_t depth);
  void simulator_main();
  uint32_t drain_once();

  std::unique_ptr<IoBackend> backend_;
  LocalSlabIoBackend* local_ptr_ = nullptr;
  uint32_t depth_ = 0;
  std::vector<Sqe> sq_mem_;
  std::vector<Cqe> cq_mem_;
  std::vector<uint32_t> ready_mem_;
  QueuePair qp_{};

  std::atomic<bool> run_{false};
  std::thread sim_thread_;
  std::mutex wake_mu_;
  std::condition_variable wake_cv_;

  RuntimeStats stats_{};
  mutable std::mutex stats_mu_;
  bool inline_drain_ = false;
};

}  // namespace gpu_sim
}  // namespace iodirect
