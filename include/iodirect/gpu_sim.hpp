#pragma once

// Host runtime for the simulated Tutti-like GPU IO path.
// SIMULATED control plane: device/emulator writes SQEs, rings a fake doorbell;
// a host simulator drains SQ → performs Store get/put → posts CQEs.
// HARDWARE-REAL pieces reused: existing iodirect Store ↔ Unix/TCP server.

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
namespace gpu_sim {

enum class DeviceBackend {
  CpuEmulator,  // CPU "device threads" using the same queue APIs
  Cuda,         // CUDA kernels when IODIRECT_HAS_CUDA; else falls back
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

inline const char* simulation_disclaimer() {
  return "SIMULATED: fake doorbell + host-memory SQ/CQ; not snvme/PCIe/P2P NVMe";
}

struct RuntimeStats {
  uint64_t sqes_submitted = 0;
  uint64_t cqes_completed = 0;
  uint64_t bytes_moved = 0;
  uint64_t doorbell_rings = 0;
  uint64_t drain_batches = 0;
};

// Owns queue memory, runs the SQ→IO→CQ simulator, and launches device-side
// submit (CPU emulator and/or CUDA).
class GpuIoRuntime {
 public:
  // Depth must be power-of-two friendly but any >0 works (uses %).
  explicit GpuIoRuntime(Store& store, uint32_t queue_depth = kDefaultQueueDepth);
  ~GpuIoRuntime();

  GpuIoRuntime(const GpuIoRuntime&) = delete;
  GpuIoRuntime& operator=(const GpuIoRuntime&) = delete;

  QueuePair* queue() { return &qp_; }
  const QueuePair* queue() const { return &qp_; }

  // Kick simulator thread (idempotent).
  void start();
  void stop();

  // Device-side initiate: enqueue SQEs then ring doorbell once (Tutti batch).
  // Uses CPU emulator always; if prefer_cuda and CUDA built/available, also
  // exercises the CUDA submit kernel (same queue).
  void device_submit(const Sqe* sqes, size_t count,
                     DeviceBackend backend = DeviceBackend::CpuEmulator);

  // Convenience: build Get/Put SQEs against a slab + host buffers.
  void device_get(const SlabHandle& slab, uint64_t offset_elems,
                  uint64_t n_elems, void* host_buf,
                  DeviceBackend backend = DeviceBackend::CpuEmulator);
  void device_put(const SlabHandle& slab, uint64_t offset_elems,
                  uint64_t n_elems, const void* host_buf,
                  DeviceBackend backend = DeviceBackend::CpuEmulator);

  // Wait until at least `n` new CQEs have been observed since call, or all
  // currently outstanding complete. Returns completions collected.
  uint32_t wait_cq(uint32_t min_completions, uint64_t timeout_ns = 5'000'000'000ull);

  // Drain remaining CQ without waiting for new work.
  uint32_t poll_cq_available(std::vector<Cqe>* out = nullptr);

  const RuntimeStats& stats() const { return stats_; }
  void reset_stats();

  static DeviceBackend resolve_backend(DeviceBackend requested);
  static bool cuda_kernels_available();

 private:
  void simulator_main();
  uint32_t drain_once();
  CqStatus execute_sqe(const Sqe& sqe);

  Store& store_;
  uint32_t depth_;
  std::vector<Sqe> sq_mem_;
  std::vector<Cqe> cq_mem_;
  QueuePair qp_{};

  std::atomic<bool> run_{false};
  std::thread sim_thread_;
  std::mutex wake_mu_;
  std::condition_variable wake_cv_;

  RuntimeStats stats_{};
  mutable std::mutex stats_mu_;
};

}  // namespace gpu_sim
}  // namespace iodirect
