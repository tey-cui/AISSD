#include "time.hpp"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <time.h>
#endif

namespace iodirect {

uint64_t mono_ns() {
#if defined(_WIN32)
  static LARGE_INTEGER freq = {};
  static bool init = false;
  if (!init) {
    QueryPerformanceFrequency(&freq);
    init = true;
  }
  LARGE_INTEGER now{};
  QueryPerformanceCounter(&now);
  // Convert to ns carefully.
  return static_cast<uint64_t>(
      (now.QuadPart * 1000000000ull) / static_cast<uint64_t>(freq.QuadPart));
#else
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull +
         static_cast<uint64_t>(ts.tv_nsec);
#endif
}

}  // namespace iodirect
