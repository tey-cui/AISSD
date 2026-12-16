#include "iodirect/engine/kv_page_manager.hpp"

#include <sstream>
#include <stdexcept>

namespace iodirect {
namespace engine {

KvPageManager::KvPageManager(const ModelConfig& cfg)
    : cfg_(cfg), pool_(cfg) {
  if (cfg_.max_batch == 0) {
    throw std::runtime_error("KvPageManager: max_batch must be > 0");
  }
  const uint32_t max_tok =
      cfg_.max_seq_tokens == 0 ? cfg_.block_size * 8u : cfg_.max_seq_tokens;
  max_pages_ = (max_tok + cfg_.block_size - 1) / cfg_.block_size;
  if (max_pages_ == 0) max_pages_ = 1;

  page_table_.assign(static_cast<size_t>(cfg_.max_batch) * max_pages_,
                     kInvalidPhys);
  mapped_count_.assign(cfg_.max_batch, 0);
  live_count_.assign(cfg_.max_batch, 0);
  active_.assign(cfg_.max_batch, 0);
  free_reqids_.reserve(cfg_.max_batch);
  // Prefer higher ids first so deferred slots with maps (often low ids from
  // prior runs) are not special — we pick deferred-mapped slots explicitly.
  for (uint32_t i = 0; i < cfg_.max_batch; ++i) {
    free_reqids_.push_back(cfg_.max_batch - 1 - i);
  }
}

uint32_t KvPageManager::pages_needed(uint32_t num_tokens) const {
  if (num_tokens == 0) return 0;
  return (num_tokens + cfg_.block_size - 1) / cfg_.block_size;
}

uint32_t KvPageManager::alloc_reqid() {
  if (free_reqids_.empty()) {
    throw std::runtime_error("KvPageManager: no free req_id (max_batch)");
  }

  // Deferred reclaim: prefer an inactive slot that still has mapped pages.
  int best = -1;
  for (int i = static_cast<int>(free_reqids_.size()) - 1; i >= 0; --i) {
    const uint32_t id = free_reqids_[static_cast<size_t>(i)];
    if (mapped_count_[id] > 0) {
      best = i;
      break;
    }
  }
  uint32_t req_id;
  if (best >= 0) {
    req_id = free_reqids_[static_cast<size_t>(best)];
    free_reqids_.erase(free_reqids_.begin() + best);
    stats_.deferred_reuse_hits += 1;
  } else {
    req_id = free_reqids_.back();
    free_reqids_.pop_back();
  }
  active_[req_id] = 1;
  live_count_[req_id] = 0;
  return req_id;
}

void KvPageManager::unmap_from(uint32_t req_id, uint32_t first_page) {
  const uint32_t mapped = mapped_count_[req_id];
  for (uint32_t p = first_page; p < mapped; ++p) {
    const size_t idx =
        static_cast<size_t>(req_id) * max_pages_ + static_cast<size_t>(p);
    const uint32_t phys = page_table_[idx];
    if (phys != kInvalidPhys) {
      pool_.free(phys);
      page_table_[idx] = kInvalidPhys;
      stats_.unmap_calls += 1;
    }
  }
  if (first_page < mapped_count_[req_id]) {
    mapped_count_[req_id] = first_page;
  }
}

void KvPageManager::force_reclaim(uint32_t req_id) {
  if (req_id >= cfg_.max_batch) {
    throw std::runtime_error("force_reclaim: bad req_id");
  }
  unmap_from(req_id, 0);
}

void KvPageManager::free_reqid(uint32_t req_id, bool defer_reclaim) {
  if (req_id >= cfg_.max_batch || !active_[req_id]) {
    throw std::runtime_error("free_reqid: inactive or bad id");
  }
  active_[req_id] = 0;
  if (!defer_reclaim || !cfg_.deferred_reclaim) {
    unmap_from(req_id, 0);
  }
  free_reqids_.push_back(req_id);
}

bool KvPageManager::step(uint32_t req_id, uint32_t num_tokens,
                         std::vector<TimelineEvent>* timeline) {
  if (req_id >= cfg_.max_batch || !active_[req_id]) {
    throw std::runtime_error("step: inactive or bad req_id");
  }
  stats_.step_calls += 1;

  uint32_t need = pages_needed(num_tokens);
  if (need > max_pages_) {
    if (timeline) {
      TimelineEvent ev;
      ev.phase = Phase::Compute;
      ev.t_ns = 0;
      ev.detail = "step FAIL: exceeds virtual max_pages";
      timeline->push_back(std::move(ev));
    }
    return false;
  }

  // Grow: map new physical pages for virtual indices [mapped, need).
  while (mapped_count_[req_id] < need) {
    if (pool_.free_count() == 0) {
      if (timeline) {
        TimelineEvent ev;
        ev.phase = Phase::Compute;
        ev.t_ns = 0;
        std::ostringstream oss;
        oss << "step FAIL: physical pool exhausted (req=" << req_id
            << " need_page=" << mapped_count_[req_id] << ")";
        ev.detail = oss.str();
        timeline->push_back(std::move(ev));
      }
      return false;
    }
    const uint32_t virt = mapped_count_[req_id];
    const uint32_t phys = pool_.alloc();
    page_table_[static_cast<size_t>(req_id) * max_pages_ + virt] = phys;
    mapped_count_[req_id] = virt + 1;
    stats_.map_calls += 1;
    if (timeline) {
      TimelineEvent ev;
      ev.phase = Phase::Compute;
      ev.t_ns = 0;
      std::ostringstream oss;
      oss << "vAttention-like map req=" << req_id << " virt_page=" << virt
          << " → phys=" << phys << " (lazy physical)";
      ev.detail = oss.str();
      timeline->push_back(std::move(ev));
    }
  }

  // Pages entering the live span start zeroed (fresh or deferred-retained).
  for (uint32_t p = live_count_[req_id]; p < need; ++p) {
    pool_.zero(phys_of(req_id, p));
  }
  if (need > live_count_[req_id]) live_count_[req_id] = need;

  // Shrink not required for growing decode; if seq shrinks, leave maps
  // (deferred) — matches "do not eagerly unmap" spirit.
  if (timeline) {
    TimelineEvent ev;
    ev.phase = Phase::Compute;
    ev.t_ns = 0;
    std::ostringstream oss;
    oss << "step req=" << req_id << " tokens=" << num_tokens
        << " virt_span=[0," << need << ") mapped_phys=" << mapped_count_[req_id]
        << " (virtual contiguous)";
    ev.detail = oss.str();
    timeline->push_back(std::move(ev));
  }
  return true;
}

float* KvPageManager::virt_data(uint32_t req_id, uint32_t virt_page) {
  const uint32_t phys = phys_of(req_id, virt_page);
  if (phys == kInvalidPhys) {
    throw std::runtime_error("virt_data: page not mapped");
  }
  return pool_.data(phys);
}

const float* KvPageManager::virt_data(uint32_t req_id,
                                      uint32_t virt_page) const {
  const uint32_t phys = phys_of(req_id, virt_page);
  if (phys == kInvalidPhys) {
    throw std::runtime_error("virt_data: page not mapped");
  }
  return pool_.data(phys);
}

uint32_t KvPageManager::phys_of(uint32_t req_id, uint32_t virt_page) const {
  if (req_id >= cfg_.max_batch || virt_page >= max_pages_) return kInvalidPhys;
  return page_table_[static_cast<size_t>(req_id) * max_pages_ + virt_page];
}

uint32_t KvPageManager::mapped_pages(uint32_t req_id) const {
  if (req_id >= cfg_.max_batch) return 0;
  return mapped_count_[req_id];
}

std::vector<uint32_t> KvPageManager::mapped_physical_blocks(
    uint32_t req_id) const {
  std::vector<uint32_t> out;
  if (req_id >= cfg_.max_batch) return out;
  out.reserve(mapped_count_[req_id]);
  for (uint32_t p = 0; p < mapped_count_[req_id]; ++p) {
    out.push_back(phys_of(req_id, p));
  }
  return out;
}

uint32_t KvPageManager::active_pages(uint32_t req_id) const {
  if (req_id >= cfg_.max_batch) return 0;
  return live_count_[req_id];
}

std::vector<uint32_t> KvPageManager::active_physical_blocks(
    uint32_t req_id) const {
  std::vector<uint32_t> out;
  if (req_id >= cfg_.max_batch) return out;
  out.reserve(live_count_[req_id]);
  for (uint32_t p = 0; p < live_count_[req_id]; ++p) {
    out.push_back(phys_of(req_id, p));
  }
  return out;
}

}  // namespace engine
}  // namespace iodirect
