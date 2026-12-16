#pragma once

// Portable stand-in for LMCache's eventfd notifiers (no eventfd on Windows).
//
// Semantics match what controllers need from an eventfd:
//   * notify()  — producer signals "something completed" (counter++)
//   * consume() — consumer clears the counter, returns how many signals it ate
//   * wait()    — block until the counter is non-zero (or timeout)
//   * wait_key()— unique id so a future multi-wait loop can map handle -> owner
// Level-triggered: spurious wakeups with an empty result queue are legal.

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>

namespace iodirect {
namespace engine {
namespace tiering {

class NotifyHandle {
 public:
  virtual ~NotifyHandle() = default;
  virtual void notify() = 0;
  virtual uint64_t consume() = 0;
  // Returns true if at least one signal is pending when it returns.
  virtual bool wait(int64_t timeout_ms) = 0;
  virtual uint64_t wait_key() const = 0;
};

class CondNotifier final : public NotifyHandle {
 public:
  CondNotifier();

  void notify() override;
  uint64_t consume() override;
  bool wait(int64_t timeout_ms) override;
  uint64_t wait_key() const override { return key_; }

 private:
  static std::atomic<uint64_t> next_key_;
  const uint64_t key_;
  std::mutex mu_;
  std::condition_variable cv_;
  uint64_t pending_ = 0;
};

}  // namespace tiering
}  // namespace engine
}  // namespace iodirect
