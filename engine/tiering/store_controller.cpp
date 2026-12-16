#include "iodirect/engine/tiering/store_controller.hpp"

#include <algorithm>
#include <map>
#include <tuple>

namespace iodirect {
namespace engine {
namespace tiering {

StoreController::StoreController(L1Manager& l1, std::shared_ptr<L2Adapter> l2,
                                 const StoreControllerConfig& cfg)
    : l1_(l1), l2_(std::move(l2)), cfg_(cfg) {
  l1_.set_store_tracking(true);
  l1_.add_write_listener(this);
}

StoreController::~StoreController() {
  stop(0);
  l1_.remove_write_listener(this);
}

void StoreController::start() {
  std::lock_guard<std::mutex> lk(mu_);
  if (started_) return;
  started_ = true;
  thread_ = std::thread([this] { run(); });
}

void StoreController::stop(int64_t drain_ms) {
  {
    std::lock_guard<std::mutex> lk(mu_);
    if (!started_) return;
    stop_ = true;
    drain_ms_ = drain_ms;
  }
  ctl_.notify();
  if (thread_.joinable()) thread_.join();
}

void StoreController::on_write_finished(const std::vector<ObjectKey>& keys) {
  {
    std::lock_guard<std::mutex> lk(mu_);
    for (const ObjectKey& k : keys) pending_.push_back(k);
    stats_.enqueued += keys.size();
  }
  ctl_.notify();
}

bool StoreController::flush(int64_t timeout_ms) {
  std::unique_lock<std::mutex> lk(mu_);
  return idle_cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&] {
    return pending_.empty() && inflight_.empty() && staging_ == 0 &&
           releasing_ == 0;
  });
}

size_t StoreController::pending_count() const {
  std::lock_guard<std::mutex> lk(mu_);
  return pending_.size();
}
size_t StoreController::inflight_tasks() const {
  std::lock_guard<std::mutex> lk(mu_);
  return inflight_.size();
}
uint64_t StoreController::inflight_bytes() const {
  std::lock_guard<std::mutex> lk(mu_);
  return inflight_bytes_;
}
StoreControllerStats StoreController::stats() const {
  std::lock_guard<std::mutex> lk(mu_);
  return stats_;
}

void StoreController::release(const Inflight& f) {
  l1_.finish_read(f.keys, f.tickets);
  l1_.clear_store_pending(f.keys);
}

void StoreController::process_completions() {
  for (auto& kv : l2_->pop_completed_store_tasks()) {
    Inflight f;
    {
      std::lock_guard<std::mutex> lk(mu_);
      auto it = inflight_.find(kv.first);
      if (it == inflight_.end()) continue;  // lapsed earlier
      f = std::move(it->second);
      inflight_.erase(it);
      ++releasing_;
      inflight_bytes_ -= std::min(inflight_bytes_, f.bytes);
      stats_.tasks_completed += 1;
      if (kv.second.ok) {
        stats_.bytes_stored += kv.second.bytes_transferred;
      } else {
        stats_.tasks_failed += 1;
      }
    }
    release(f);
    std::lock_guard<std::mutex> lk(mu_);
    --releasing_;
  }
}

void StoreController::expire_inflight() {
  std::vector<Inflight> lapsed;
  const auto now = std::chrono::steady_clock::now();
  {
    std::lock_guard<std::mutex> lk(mu_);
    for (auto it = inflight_.begin(); it != inflight_.end();) {
      const auto age = std::chrono::duration_cast<std::chrono::milliseconds>(
                           now - it->second.t0)
                           .count();
      if (age >= cfg_.inflight_ttl_ms) {
        inflight_bytes_ -= std::min(inflight_bytes_, it->second.bytes);
        stats_.lapsed_tasks += 1;
        lapsed.push_back(std::move(it->second));
        it = inflight_.erase(it);
        ++releasing_;
      } else {
        ++it;
      }
    }
  }
  for (const Inflight& f : lapsed) {
    release(f);
    std::lock_guard<std::mutex> lk(mu_);
    --releasing_;
  }
}

void StoreController::submit_pending() {
  const uint64_t chunk = l1_.chunk_bytes();
  for (;;) {
    std::vector<ObjectKey> batch;
    {
      std::lock_guard<std::mutex> lk(mu_);
      while (!pending_.empty() && batch.size() < cfg_.max_batch_chunks) {
        const uint64_t would = inflight_bytes_ + (batch.size() + 1) * chunk;
        const bool nothing_held = inflight_bytes_ == 0 && batch.empty();
        if (cfg_.budget_bytes && would > cfg_.budget_bytes && !nothing_held) {
          stats_.budget_deferrals += 1;
          break;
        }
        batch.push_back(std::move(pending_.front()));
        pending_.pop_front();
      }
      staging_ += batch.size();
    }
    if (batch.empty()) return;

    const auto grants = l1_.reserve_read(batch);
    std::map<std::pair<uint32_t, uint32_t>, std::vector<size_t>> groups;
    std::vector<ObjectKey> gone;
    for (size_t i = 0; i < batch.size(); ++i) {
      if (!grants[i].ok()) {
        gone.push_back(batch[i]);
        continue;
      }
      groups[{batch[i].model_id, batch[i].chunk_tokens}].push_back(i);
    }
    if (!gone.empty()) {
      l1_.clear_store_pending(gone);
      std::lock_guard<std::mutex> lk(mu_);
      stats_.skipped_gone += gone.size();
    }

    for (auto& g : groups) {
      Inflight f;
      std::vector<MemoryView> views;
      for (size_t i : g.second) {
        f.keys.push_back(batch[i]);
        f.tickets.push_back(grants[i].ticket);
        views.push_back(grants[i].view);
      }
      f.bytes = f.keys.size() * chunk;
      f.t0 = std::chrono::steady_clock::now();
      L2TaskId id = kInvalidTask;
      try {
        // Register before the task can complete: hold mu_ across submit so
        // process_completions() cannot see the id before it is in the map.
        std::lock_guard<std::mutex> lk(mu_);
        id = l2_->submit_store_task(f.keys, views);
        inflight_bytes_ += f.bytes;
        stats_.inflight_bytes_peak =
            std::max(stats_.inflight_bytes_peak, inflight_bytes_);
        stats_.tasks_submitted += 1;
        stats_.chunks_submitted += f.keys.size();
        inflight_.emplace(id, std::move(f));
      } catch (...) {
        {
          std::lock_guard<std::mutex> lk(mu_);
          stats_.submit_errors += 1;
        }
        release(f);
      }
    }
    {
      std::lock_guard<std::mutex> lk(mu_);
      staging_ -= batch.size();
    }
  }
}

void StoreController::run() {
  WaitSet ws;
  ws.add(ctl_);
  ws.add(l2_->store_notify());
  std::chrono::steady_clock::time_point stop_at;
  bool stopping = false;
  for (;;) {
    ws.wait(cfg_.housekeeping_ms);
    ctl_.consume();
    l2_->store_notify().consume();
    process_completions();
    expire_inflight();
    submit_pending();
    bool idle;
    bool stop_req;
    int64_t drain;
    {
      std::lock_guard<std::mutex> lk(mu_);
      idle = pending_.empty() && inflight_.empty() && staging_ == 0 &&
             releasing_ == 0;
      if (idle) idle_cv_.notify_all();
      stop_req = stop_;
      drain = drain_ms_;
    }
    if (stop_req) {
      if (!stopping) {
        stopping = true;
        stop_at = std::chrono::steady_clock::now() +
                  std::chrono::milliseconds(drain);
      }
      if (idle || std::chrono::steady_clock::now() >= stop_at) break;
    }
  }
  std::vector<Inflight> rest;
  {
    std::lock_guard<std::mutex> lk(mu_);
    for (auto& kv : inflight_) rest.push_back(std::move(kv.second));
    inflight_.clear();
    inflight_bytes_ = 0;
  }
  for (const Inflight& f : rest) release(f);
  ws.remove(ctl_);
  ws.remove(l2_->store_notify());
}

}  // namespace tiering
}  // namespace engine
}  // namespace iodirect
