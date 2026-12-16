#include "iodirect/engine/tiering/notify.hpp"

#include <algorithm>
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
  std::lock_guard<std::mutex> sl(sink_mu_);
  for (WaitSink* s : sinks_) s->on_notify();
}

uint64_t CondNotifier::consume() {
  std::lock_guard<std::mutex> lk(mu_);
  const uint64_t n = pending_;
  pending_ = 0;
  return n;
}

uint64_t CondNotifier::pending() const {
  std::lock_guard<std::mutex> lk(mu_);
  return pending_;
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

void CondNotifier::attach(WaitSink* sink) {
  std::lock_guard<std::mutex> sl(sink_mu_);
  sinks_.push_back(sink);
}

void CondNotifier::detach(WaitSink* sink) {
  std::lock_guard<std::mutex> sl(sink_mu_);
  sinks_.erase(std::remove(sinks_.begin(), sinks_.end(), sink), sinks_.end());
}

WaitSet::~WaitSet() {
  std::vector<NotifyHandle*> hs;
  {
    std::lock_guard<std::mutex> lk(mu_);
    hs.swap(handles_);
  }
  for (NotifyHandle* h : hs) h->detach(this);
}

void WaitSet::add(NotifyHandle& h) {
  h.attach(this);
  std::lock_guard<std::mutex> lk(mu_);
  handles_.push_back(&h);
  ++gen_;
  ++wake_gen_;
  cv_.notify_all();
}

void WaitSet::remove(NotifyHandle& h) {
  // detach first without holding mu_: notify() holds the handle's sink lock
  // while calling on_notify(), which takes mu_.
  h.detach(this);
  std::lock_guard<std::mutex> lk(mu_);
  handles_.erase(std::remove(handles_.begin(), handles_.end(), &h),
                 handles_.end());
}

void WaitSet::on_notify() {
  std::lock_guard<std::mutex> lk(mu_);
  ++gen_;
  cv_.notify_all();
}

void WaitSet::wake() {
  std::lock_guard<std::mutex> lk(mu_);
  ++gen_;
  ++wake_gen_;
  cv_.notify_all();
}

std::vector<uint64_t> WaitSet::wait(int64_t timeout_ms) {
  std::unique_lock<std::mutex> lk(mu_);
  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(timeout_ms < 0 ? 0 : timeout_ms);
  const uint64_t entry_wake = wake_gen_;
  for (;;) {
    const uint64_t g = gen_;
    std::vector<uint64_t> ready;
    for (NotifyHandle* h : handles_) {
      if (h->pending() > 0) ready.push_back(h->wait_key());
    }
    if (!ready.empty()) return ready;
    if (wake_gen_ != entry_wake) return ready;  // wake() / add(): report empty
    if (timeout_ms < 0) {
      cv_.wait(lk, [&] { return gen_ != g; });
    } else if (!cv_.wait_until(lk, deadline, [&] { return gen_ != g; })) {
      return ready;
    }
  }
}

}  // namespace tiering
}  // namespace engine
}  // namespace iodirect
