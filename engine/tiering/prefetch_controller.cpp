#include "iodirect/engine/tiering/prefetch_controller.hpp"

#include <algorithm>
#include <stdexcept>

namespace iodirect {
namespace engine {
namespace tiering {

namespace {
uint64_t since_ns(std::chrono::steady_clock::time_point t) {
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now() - t)
          .count());
}
}  // namespace

PrefetchController::PrefetchController(L1Manager& l1,
                                       std::shared_ptr<L2Adapter> l2,
                                       const PrefetchControllerConfig& cfg)
    : l1_(l1), l2_(std::move(l2)), cfg_(cfg) {}

PrefetchController::~PrefetchController() { stop(0); }

void PrefetchController::start() {
  std::lock_guard<std::mutex> lk(mu_);
  if (started_) return;
  started_ = true;
  thread_ = std::thread([this] { run(); });
}

void PrefetchController::stop(int64_t drain_ms) {
  {
    std::lock_guard<std::mutex> lk(mu_);
    if (!started_) return;
    stop_ = true;
    drain_ms_ = drain_ms;
  }
  ctl_.notify();
  if (thread_.joinable()) thread_.join();
}

PrefetchStats PrefetchController::stats() const {
  std::lock_guard<std::mutex> lk(mu_);
  return stats_;
}

void PrefetchController::bump(uint64_t PrefetchStats::*field, uint64_t n) {
  std::lock_guard<std::mutex> lk(mu_);
  stats_.*field += n;
}

PrefetchId PrefetchController::submit(const std::vector<ObjectKey>& keys,
                                      PrefetchLockMode mode) {
  std::unique_ptr<Req> r(new Req());
  r->keys = keys;
  r->mode = mode;
  r->t0 = std::chrono::steady_clock::now();
  PrefetchId id;
  {
    std::lock_guard<std::mutex> lk(mu_);
    if (!started_ || stop_) throw std::runtime_error("PrefetchController stopped");
    id = next_id_++;
    r->id = id;
    stats_.requests += 1;
    incoming_.push_back(std::move(r));
    inflight_.fetch_add(1);
  }
  ctl_.notify();
  return id;
}

bool PrefetchController::poll(PrefetchId id, PrefetchResult* out) {
  std::lock_guard<std::mutex> lk(mu_);
  auto it = done_.find(id);
  if (it == done_.end()) return false;
  if (out) *out = std::move(it->second);
  done_.erase(it);
  return true;
}

bool PrefetchController::wait(PrefetchId id, int64_t timeout_ms,
                              PrefetchResult* out) {
  std::unique_lock<std::mutex> lk(mu_);
  if (!done_cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms),
                         [&] { return done_.count(id) != 0; })) {
    return false;
  }
  auto it = done_.find(id);
  if (out) *out = std::move(it->second);
  done_.erase(it);
  return true;
}

void PrefetchController::release_read(Req& r, size_t cell) {
  if (r.rd[cell].ok()) {
    l1_.finish_read({r.keys[cell]}, {r.rd[cell].ticket});
  }
  r.rd[cell] = L1Grant();
}

void PrefetchController::unlock_cells(Req& r, const std::vector<size_t>& cells) {
  std::vector<ObjectKey> ks;
  for (size_t c : cells) {
    if (r.l2_held[c]) {
      ks.push_back(r.keys[c]);
      r.l2_held[c] = 0;
    }
  }
  if (ks.empty()) return;
  try {
    l2_->submit_unlock(ks);
  } catch (...) {
    // adapter closed: its locks die with it
  }
  bump(&PrefetchStats::l2_unlock_ops, ks.size());
}

void PrefetchController::deliver(Req& r) {
  r.stage = Stage::Finished;
  if (r.abandoned) return;
  std::lock_guard<std::mutex> lk(mu_);
  done_[r.id] = std::move(r.res);
  stats_.completed += 1;
  done_cv_.notify_all();
}

void PrefetchController::fail(Req& r, bool timed_out) {
  if (timed_out) {
    if (r.abandoned) return;
    PrefetchResult res;
    res.id = r.id;
    res.timed_out = true;
    res.requested_chunks = static_cast<uint32_t>(r.keys.size());
    r.abandoned = true;
    bump(&PrefetchStats::timeouts);
    std::lock_guard<std::mutex> lk(mu_);
    done_[r.id] = std::move(res);
    stats_.completed += 1;
    done_cv_.notify_all();
    return;
  }
  // Submit-time failure: nothing is outstanding at the adapter.
  std::vector<size_t> held;
  for (size_t i = 0; i < r.keys.size(); ++i) {
    release_read(r, i);
    if (r.wr[i].ok()) l1_.abort_write(r.keys[i], r.wr[i].ticket);
    r.wr[i] = L1Grant();
    held.push_back(i);
  }
  unlock_cells(r, held);
  r.res = PrefetchResult();
  r.res.id = r.id;
  r.res.error = true;
  r.res.requested_chunks = static_cast<uint32_t>(r.keys.size());
  bump(&PrefetchStats::errors);
  deliver(r);
}

void PrefetchController::start_req(Req& r) {
  const size_t N = r.keys.size();
  r.src.assign(N, 0);
  r.rd.assign(N, L1Grant());
  r.wr.assign(N, L1Grant());
  r.l2_held.assign(N, 0);
  r.res.id = r.id;
  r.res.requested_chunks = static_cast<uint32_t>(N);
  if (N == 0) {
    r.n = 0;
    finalize(r);
    return;
  }
  r.rd = l1_.reserve_read(r.keys);
  std::vector<ObjectKey> miss;
  for (size_t i = 0; i < N; ++i) {
    if (r.rd[i].ok()) {
      r.src[i] = 1;
    } else {
      r.rd[i] = L1Grant();
      r.lookup_cells.push_back(i);
      miss.push_back(r.keys[i]);
    }
  }
  if (miss.empty()) {
    plan(r);
    return;
  }
  try {
    r.lookup_id = l2_->submit_lookup_and_lock_task(miss);
  } catch (...) {
    fail(r, false);
    return;
  }
  r.stage = Stage::Lookup;
  r.t_lookup = std::chrono::steady_clock::now();
  bump(&PrefetchStats::lookup_tasks);
}

void PrefetchController::on_lookup(Req& r, const KeyBitmap& bm) {
  r.res.lookup_ns = since_ns(r.t_lookup);
  for (size_t j = 0; j < r.lookup_cells.size(); ++j) {
    if (bm.test(j)) {
      r.src[r.lookup_cells[j]] = 2;
      r.l2_held[r.lookup_cells[j]] = 1;
    }
  }
  plan(r);
}

void PrefetchController::plan(Req& r) {
  const size_t N = r.keys.size();
  size_t n = 0;
  while (n < N && r.src[n]) ++n;

  // Release everything the prefix plan does not use.
  std::vector<size_t> stray;
  for (size_t i = n; i < N; ++i) {
    if (r.src[i] == 1) release_read(r, i);
    if (r.src[i] == 2) stray.push_back(i);
    r.src[i] = 0;
  }
  unlock_cells(r, stray);

  std::vector<size_t> l2_cells;
  for (size_t i = 0; i < n; ++i) {
    if (r.src[i] == 2) l2_cells.push_back(i);
  }

  size_t limit = n;
  std::vector<size_t> to_unlock;
  if (!l2_cells.empty()) {
    std::vector<ObjectKey> ks;
    for (size_t c : l2_cells) ks.push_back(r.keys[c]);
    const auto grants = l1_.reserve_write(ks);
    for (size_t j = 0; j < l2_cells.size(); ++j) {
      const size_t cell = l2_cells[j];
      const L1Grant& g = grants[j];
      if (g.ok()) {
        r.wr[cell] = g;
      } else if (g.status == L1Status::AlreadyExists) {
        // Someone else (a concurrent prefetch / admit) owns the object.
        auto rg = l1_.reserve_read({r.keys[cell]});
        if (rg[0].ok()) {
          r.src[cell] = 1;
          r.rd[cell] = rg[0];
          to_unlock.push_back(cell);
        } else {
          limit = std::min(limit, cell);
          bump(&PrefetchStats::race_truncations);
        }
      } else {
        limit = std::min(limit, cell);
        bump(&PrefetchStats::oom_truncations);
      }
    }
    for (size_t cell = limit; cell < n; ++cell) {
      if (r.src[cell] == 1) release_read(r, cell);
      if (r.src[cell] == 2) {
        if (r.wr[cell].ok()) l1_.abort_write(r.keys[cell], r.wr[cell].ticket);
        r.wr[cell] = L1Grant();
        to_unlock.push_back(cell);
      }
      r.src[cell] = 0;
    }
    r.res.truncated_chunks = static_cast<uint32_t>(n - limit);
  }
  unlock_cells(r, to_unlock);
  n = limit;
  r.n = n;

  r.load_cells.clear();
  for (size_t i = 0; i < n; ++i) {
    if (r.src[i] == 2) r.load_cells.push_back(i);
  }
  if (r.load_cells.empty()) {
    finalize(r);
    return;
  }
  std::vector<ObjectKey> ks;
  std::vector<MemoryView> views;
  for (size_t c : r.load_cells) {
    ks.push_back(r.keys[c]);
    views.push_back(r.wr[c].view);
  }
  try {
    r.load_id = l2_->submit_load_task(ks, views);
  } catch (...) {
    fail(r, false);
    return;
  }
  r.stage = Stage::Load;
  r.t_load = std::chrono::steady_clock::now();
  bump(&PrefetchStats::load_tasks);
}

void PrefetchController::on_load(Req& r, const KeyBitmap& bm) {
  r.res.load_ns = since_ns(r.t_load);
  size_t f = r.n;
  uint32_t failed = 0;
  for (size_t j = 0; j < r.load_cells.size(); ++j) {
    if (!bm.test(j)) {
      f = std::min(f, r.load_cells[j]);
      failed += 1;
    }
  }
  // Cells before the first failure become usable (read-locked in Lock mode).
  for (size_t j = 0; j < r.load_cells.size(); ++j) {
    const size_t cell = r.load_cells[j];
    if (cell >= f) break;
    if (r.mode == PrefetchLockMode::Lock && !r.abandoned) {
      const L1Grant g = l1_.finish_write_and_read(r.keys[cell], r.wr[cell].ticket, true);
      if (!g.ok()) {
        f = cell;
        break;
      }
      r.rd[cell] = g;
    } else {
      const auto st = l1_.finish_write({r.keys[cell]}, {r.wr[cell].ticket}, true);
      if (st[0] != L1Status::Ok) {
        f = cell;
        break;
      }
    }
    r.wr[cell] = L1Grant();
  }
  // Remaining write grants: loaded-OK cells warm L1 (Ready, unlocked);
  // failed cells are dropped.
  for (size_t j = 0; j < r.load_cells.size(); ++j) {
    const size_t cell = r.load_cells[j];
    if (!r.wr[cell].ok()) continue;
    if (bm.test(j)) {
      l1_.finish_write({r.keys[cell]}, {r.wr[cell].ticket}, true);
    } else {
      l1_.abort_write(r.keys[cell], r.wr[cell].ticket);
    }
    r.wr[cell] = L1Grant();
  }
  for (size_t cell = f; cell < r.n; ++cell) release_read(r, cell);
  unlock_cells(r, r.load_cells);

  r.res.failed_chunks = failed;
  if (failed) bump(&PrefetchStats::load_failures, failed);
  r.res.truncated_chunks += static_cast<uint32_t>(r.n - f);
  r.n = f;
  finalize(r);
}

void PrefetchController::finalize(Req& r) {
  size_t n = r.n;
  const bool keep = r.mode == PrefetchLockMode::Lock && !r.abandoned;
  if (keep) {
    size_t k = 0;
    while (k < n && r.rd[k].ok()) ++k;
    for (size_t i = k; i < n; ++i) release_read(r, i);
    n = k;
  }
  r.res.ready_chunks = static_cast<uint32_t>(n);
  for (size_t i = 0; i < n; ++i) {
    if (r.src[i] == 1) r.res.l1_hit_chunks += 1;
    if (r.src[i] == 2) r.res.l2_hit_chunks += 1;
    if (keep) {
      r.res.keys.push_back(r.keys[i]);
      r.res.views.push_back(r.rd[i].view);
      r.res.tickets.push_back(r.rd[i].ticket);
    } else {
      release_read(r, i);
    }
  }
  {
    std::lock_guard<std::mutex> lk(mu_);
    stats_.l1_hit_chunks += r.res.l1_hit_chunks;
    stats_.l2_hit_chunks += r.res.l2_hit_chunks;
  }
  deliver(r);
}

void PrefetchController::run() {
  WaitSet ws;
  ws.add(ctl_);
  ws.add(l2_->lookup_notify());
  ws.add(l2_->load_notify());
  bool stopping = false;
  std::chrono::steady_clock::time_point stop_at;
  for (;;) {
    ws.wait(cfg_.poll_ms);
    ctl_.consume();
    l2_->lookup_notify().consume();
    l2_->load_notify().consume();
    {
      std::lock_guard<std::mutex> lk(mu_);
      while (!incoming_.empty()) {
        active_.push_back(std::move(incoming_.front()));
        incoming_.pop_front();
      }
    }
    for (auto& up : active_) {
      Req& r = *up;
      if (r.stage == Stage::New) start_req(r);
      if (r.stage == Stage::Lookup) {
        KeyBitmap bm;
        if (l2_->query_lookup_and_lock_result(r.lookup_id, &bm)) on_lookup(r, bm);
      }
      if (r.stage == Stage::Load) {
        KeyBitmap bm;
        if (l2_->query_load_result(r.load_id, &bm)) on_load(r, bm);
      }
      if ((r.stage == Stage::Lookup || r.stage == Stage::Load) && !r.abandoned &&
          since_ns(r.t0) > static_cast<uint64_t>(cfg_.request_timeout_ms) * 1000000ull) {
        fail(r, true);
      }
    }
    const size_t before = active_.size();
    active_.erase(
        std::remove_if(active_.begin(), active_.end(),
                       [](const std::unique_ptr<Req>& r) {
                         return r->stage == Stage::Finished;
                       }),
        active_.end());
    inflight_.fetch_sub(before - active_.size());

    bool stop_req;
    bool no_incoming;
    int64_t drain;
    {
      std::lock_guard<std::mutex> lk(mu_);
      stop_req = stop_;
      no_incoming = incoming_.empty();
      drain = drain_ms_;
    }
    if (stop_req) {
      if (!stopping) {
        stopping = true;
        stop_at = std::chrono::steady_clock::now() + std::chrono::milliseconds(drain);
      }
      if ((active_.empty() && no_incoming) ||
          std::chrono::steady_clock::now() >= stop_at) {
        break;
      }
    }
  }
  ws.remove(ctl_);
  ws.remove(l2_->lookup_notify());
  ws.remove(l2_->load_notify());
}

}  // namespace tiering
}  // namespace engine
}  // namespace iodirect
