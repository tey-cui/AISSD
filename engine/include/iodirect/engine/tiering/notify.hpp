#pragma once

// Portable stand-in for LMCache's eventfd notifiers (no eventfd on Windows).
//
// NotifyHandle semantics match what controllers need from an eventfd:
//   * notify()  — producer signals "something completed" (counter++)
//   * consume() — consumer clears the counter, returns how many signals it ate
//   * wait()    — block until the counter is non-zero (or timeout)
//   * pending() — peek at the counter (level-triggered readiness)
//   * wait_key()— unique id so a WaitSet can map handle -> owner
// Level-triggered: spurious wakeups with an empty result queue are legal.
//
// WaitSet is the poll() analogue: one thread waits on many handles (adapter
// store/lookup/load notifiers plus the controller's own control handle).

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <vector>

namespace iodirect {
namespace engine {
namespace tiering {

// Receives a callback whenever an attached handle is notified. Implementations
// must be quick and must not call back into the handle.
class WaitSink {
 public:
  virtual ~WaitSink() = default;
  virtual void on_notify() = 0;
};

class NotifyHandle {
 public:
  virtual ~NotifyHandle() = default;
  virtual void notify() = 0;
  virtual uint64_t consume() = 0;
  virtual uint64_t pending() const = 0;
  // Returns true if at least one signal is pending when it returns.
  virtual bool wait(int64_t timeout_ms) = 0;
  virtual uint64_t wait_key() const = 0;
  // detach() blocks until an in-flight callback to that sink has returned.
  virtual void attach(WaitSink* sink) = 0;
  virtual void detach(WaitSink* sink) = 0;
};

class CondNotifier final : public NotifyHandle {
 public:
  CondNotifier();

  void notify() override;
  uint64_t consume() override;
  uint64_t pending() const override;
  bool wait(int64_t timeout_ms) override;
  uint64_t wait_key() const override { return key_; }
  void attach(WaitSink* sink) override;
  void detach(WaitSink* sink) override;

 private:
  static std::atomic<uint64_t> next_key_;
  const uint64_t key_;
  mutable std::mutex mu_;
  std::condition_variable cv_;
  uint64_t pending_ = 0;

  std::mutex sink_mu_;
  std::vector<WaitSink*> sinks_;
};

class WaitSet final : public WaitSink {
 public:
  WaitSet() = default;
  ~WaitSet() override;
  WaitSet(const WaitSet&) = delete;
  WaitSet& operator=(const WaitSet&) = delete;

  void add(NotifyHandle& h);
  void remove(NotifyHandle& h);

  // Block until some handle has pending() > 0, wake() was called, or timeout.
  // Returns the wait_key() of every ready handle (empty on timeout / wake()).
  // timeout_ms < 0 waits forever.
  std::vector<uint64_t> wait(int64_t timeout_ms);
  void wake();

  void on_notify() override;

 private:
  std::mutex mu_;
  std::condition_variable cv_;
  uint64_t gen_ = 0;       // any event (notify / add / wake)
  uint64_t wake_gen_ = 0;  // explicit wake() / add() only
  std::vector<NotifyHandle*> handles_;
};

}  // namespace tiering
}  // namespace engine
}  // namespace iodirect
