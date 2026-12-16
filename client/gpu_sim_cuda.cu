// CUDA device submit path for the simulated Tutti-like queue.
// SIMULATED: kernels write host-mapped SQEs and ring a fake doorbell atom;
// they do NOT touch a real NVMe BAR. I/O completion still runs on the host
// simulator via Store ↔ iodirectd.

#include "iodirect/gpu_queue.hpp"

#include <cuda_runtime.h>

#include <cstddef>
#include <cstdint>

namespace iodirect {
namespace gpu_sim {

namespace {

__global__ void submit_batch_kernel(QueuePair* qp, const Sqe* sqes, int n) {
  const int i = blockIdx.x * blockDim.x + threadIdx.x;
  if (i >= n) return;
  (void)sq_enqueue(qp, sqes[i], nullptr);
  // Last thread performs one coalesced sq_submit for the batch.
  if (i == n - 1) {
    __threadfence_system();
    (void)sq_submit(qp);
  }
}

}  // namespace

bool cuda_device_present() {
  int count = 0;
  if (cudaGetDeviceCount(&count) != cudaSuccess || count <= 0) return false;
  return true;
}

bool cuda_submit_batch(QueuePair* qp, const Sqe* sqes, size_t count) {
  if (qp == nullptr || sqes == nullptr || count == 0) return false;
  if (!cuda_device_present()) return false;

  QueuePair* d_qp = nullptr;
  Sqe* d_sqes = nullptr;
  Sqe* d_sq = nullptr;
  Cqe* d_cq = nullptr;

  // Mirror queue buffers + QP into device-accessible managed/pinned path.
  // For this prototype we use cudaMalloc + H2D of SQE batch, and put the
  // QueuePair itself in managed memory pointing at host sq/cq through
  // host pointers — kernels that only bump atomics on managed QP and write
  // through host sq pointer require mapped host memory.
  //
  // Practical approach: copy QP to managed memory; keep sq/cq as host
  // pointers with cudaHostRegister if needed. Simpler for smoke: run the
  // enqueue logic by having each thread record into a device staging array,
  // then a single host-side apply — but that breaks "device rings doorbell".
  //
  // We allocate managed QueuePair and managed SQ/CQ mirrors, then after the
  // kernel we copy sq_tail/doorbell back and merge SQEs into the host QP.
  // That would desync. Instead: cudaHostAlloc the entire QP including rings.

  // Expect caller already has host QP; register host memory for device access.
  cudaError_t err;
  err = cudaHostRegister(qp, sizeof(QueuePair), cudaHostRegisterDefault);
  // May already be registered; ignore error and try pointer get.
  err = cudaHostRegister(qp->sq, sizeof(Sqe) * qp->depth, cudaHostRegisterDefault);
  (void)err;
  err = cudaHostRegister(qp->cq, sizeof(Cqe) * qp->depth, cudaHostRegisterDefault);
  (void)err;

  QueuePair* qp_dev = nullptr;
  err = cudaHostGetDevicePointer(&qp_dev, qp, 0);
  if (err != cudaSuccess) {
    // Fallback: no mapped host — cannot do true device doorbell; fail so
    // caller uses CPU emulator.
    return false;
  }

  err = cudaMalloc(&d_sqes, sizeof(Sqe) * count);
  if (err != cudaSuccess) return false;
  err = cudaMemcpy(d_sqes, sqes, sizeof(Sqe) * count, cudaMemcpyHostToDevice);
  if (err != cudaSuccess) {
    cudaFree(d_sqes);
    return false;
  }

  const int threads = 64;
  const int blocks = static_cast<int>((count + threads - 1) / threads);
  submit_batch_kernel<<<blocks, threads>>>(qp_dev, d_sqes, static_cast<int>(count));
  err = cudaDeviceSynchronize();
  cudaFree(d_sqes);
  (void)d_qp;
  (void)d_sq;
  (void)d_cq;
  return err == cudaSuccess;
}

}  // namespace gpu_sim
}  // namespace iodirect
