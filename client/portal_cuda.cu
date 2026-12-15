// CUDA portal stubs: demonstrate a device-callable entry that still
// completes I/O via the host Store (emulated GPU-initiated path).
// Real hardware doorbell / P2P NVMe is out of scope for this prototype;
// see docs/prototype-status.md for emulated vs hardware-real.

#include "iodirect/portal.hpp"

#if IODIRECT_HAS_CUDA

#include <cuda_runtime.h>

namespace iodirect {
namespace cuda_stub {

__global__ void touch_marker(int* flag) {
  if (threadIdx.x == 0 && blockIdx.x == 0) {
    *flag = 1;
  }
}

// Returns true if a trivial CUDA kernel launched successfully.
bool device_available() {
  int count = 0;
  if (cudaGetDeviceCount(&count) != cudaSuccess || count <= 0) return false;
  int* d_flag = nullptr;
  if (cudaMalloc(&d_flag, sizeof(int)) != cudaSuccess) return false;
  touch_marker<<<1, 1>>>(d_flag);
  const cudaError_t err = cudaDeviceSynchronize();
  cudaFree(d_flag);
  return err == cudaSuccess;
}

}  // namespace cuda_stub
}  // namespace iodirect

#endif  // IODIRECT_HAS_CUDA
