#pragma once

namespace iodirect {
namespace cuda_stub {

#if IODIRECT_HAS_CUDA
bool device_available();
#else
inline bool device_available() { return false; }
#endif

}  // namespace cuda_stub
}  // namespace iodirect
