#include "iodirect/engine/tiering/notify.hpp"

#include <chrono>

namespace iodirect {
namespace engine {
namespace tiering {

std::atomic<uint64_t> CondNotifier::next_key_{1};

CondNotifier::CondNotifier() : key_(next_key_.fetch_add(1)) {}

void CondNotifier::notify() {
  {
    std::lock_guard<std::mutex> lk(mu_);
    ++pending_;
  }
  cv_.notify_all();
}

uint64_t CondNotifier::consume() {
  std::lock_guard<std::mutex> lk(mu_);
  const uint64_t n = pending_;
  pending_ = 0;
  return n;
}

bool CondNotifier::wait(int64_t timeout_ms) {
  std::unique_lock<std::mutex> lk(mu_);
  if (timeout_ms < 0) {
    cv_.wait(lk, [&] { return pending_ > 0; });
    return true;
  }
  return cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms),
                      [&] { return pending_ > 0; });
}

}  // namespace tiering
}  // namespace engine
}  // namespace iodirect
