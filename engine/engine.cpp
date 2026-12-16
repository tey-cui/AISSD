#include "iodirect/engine/engine.hpp"

#include "time.hpp"

#include <algorithm>
#include <sstream>
#include <stdexcept>

namespace iodirect {
namespace engine {

Engine::Engine(ModelConfig cfg, std::shared_ptr<tiering::StorageManager> sm)
    : cfg_(cfg),
      pages_(cfg_),
      connector_(cfg_),
      model_(cfg_),
      storage_(std::move(sm)) {
  if (storage_ && storage_->pages_per_chunk() * cfg_.block_size !=
                      storage_->chunk_tokens()) {
    throw std::invalid_argument("Engine: StorageManager/ModelConfig mismatch");
  }
}

Engine::Engine(ModelConfig cfg, std::shared_ptr<tiering::L2Adapter> l2,
               tiering::TieringConfig tcfg)
    : cfg_(cfg),
      pages_(cfg_),
      connector_(cfg_),
      model_(cfg_) {
  if (l2) {
    tier_.reset(new tiering::KvTierManager(cfg_, tcfg, std::move(l2)));
  }
}

EngineResult Engine::run(const std::vector<uint32_t>& prompt_tokens,
                         uint32_t max_new_tokens) {
  EngineResult result;
  SequenceState seq;
  seq.seq_id = next_seq_id_++;
  seq.req_id = pages_.alloc_reqid();
  seq.tokens = prompt_tokens;
  seq.num_tokens = static_cast<uint32_t>(prompt_tokens.size());
  result.req_id = seq.req_id;

  {
    TimelineEvent ev;
    ev.phase = Phase::Compute;
    ev.t_ns = 0;
    std::ostringstream oss;
    oss << "alloc_reqid → " << seq.req_id
        << " (vAttention-like slot; virtual span reserved up to "
        << pages_.max_pages_per_req() << " pages)";
    ev.detail = oss.str();
    result.timeline.push_back(std::move(ev));
  }

  // --- Async tier: submit the prefetch now; it overlaps with page mapping. ---
  tiering::PrefetchId pf_id = 0;
  bool pf_pending = false;
  if (storage_) {
    result.tier_enabled = true;
    result.tier_async = true;
    result.tier_chunk_tokens = storage_->chunk_tokens();
    try {
      pf_id = storage_->submit_prefetch(seq.tokens, tiering::PrefetchLockMode::Lock);
      pf_pending = true;
    } catch (...) {
      pages_.free_reqid(seq.req_id, /*defer_reclaim=*/false);
      throw;
    }
  }
  auto drop_prefetch = [&]() {
    if (!pf_pending) return;
    pf_pending = false;
    try {
      tiering::PrefetchResult dropped = storage_->wait_prefetch(pf_id);
      storage_->release(dropped);
    } catch (...) {
    }
  };

  // --- Tier lookup: which leading chunks of the prompt are already in L2? ---
  tiering::KvTierManager::Lookup lookup;
  if (tier_) {
    result.tier_enabled = true;
    result.tier_chunk_tokens = tier_->chunk_tokens();
    try {
      lookup = tier_->lookup_prefix(seq.tokens, &result.timeline);
    } catch (...) {
      pages_.free_reqid(seq.req_id, /*defer_reclaim=*/false);
      throw;
    }
    result.tier_hit_chunks = lookup.hit_chunks;
  }

  // --- Prefill: step maps physical lazily, then fake compute + IO store ---
  if (!pages_.step(seq.req_id, seq.num_tokens, &result.timeline)) {
    if (tier_) tier_->abandon(lookup);
    drop_prefetch();
    pages_.free_reqid(seq.req_id, /*defer_reclaim=*/false);
    throw std::runtime_error("Engine: step failed during prefill");
  }
  seq.block_table = pages_.active_physical_blocks(seq.req_id);

  uint32_t restored_chunks = 0;
  if (tier_) {
    try {
      restored_chunks =
          tier_->retrieve_prefix(lookup, pages_, seq.req_id, &result.timeline);
    } catch (...) {
      pages_.free_reqid(seq.req_id, /*defer_reclaim=*/false);
      throw;
    }
    seq.restored_pages = restored_chunks * tier_->pages_per_chunk();
    result.tier_restored_chunks = restored_chunks;
    result.tier_reused_tokens = restored_chunks * tier_->chunk_tokens();
  }
  if (storage_) {
    const uint64_t t0 = mono_ns();
    tiering::PrefetchResult pf;
    try {
      pf = storage_->wait_prefetch(pf_id);
      pf_pending = false;
    } catch (...) {
      pf_pending = false;
      pages_.free_reqid(seq.req_id, /*defer_reclaim=*/false);
      throw;
    }
    result.tier_hit_chunks = pf.ready_chunks;
    result.tier_l1_hit_chunks = pf.l1_hit_chunks;
    result.tier_l2_hit_chunks = pf.l2_hit_chunks;
    result.tier_prefetch_truncated = pf.truncated_chunks;
    {
      TimelineEvent ev;
      ev.phase = Phase::TierLookup;
      ev.t_ns = mono_ns() - t0;
      std::ostringstream oss;
      oss << "tier prefetch (async, prefix): ready=" << pf.ready_chunks << "/"
          << pf.requested_chunks << " l1_hit=" << pf.l1_hit_chunks
          << " l2_loaded=" << pf.l2_hit_chunks << " failed=" << pf.failed_chunks
          << " truncated=" << pf.truncated_chunks
          << " | L2 lookup " << pf.lookup_ns << " ns, L2->L1 load " << pf.load_ns
          << " ns (blocked on result " << (mono_ns() - t0) << " ns)";
      ev.detail = oss.str();
      result.timeline.push_back(std::move(ev));
    }
    uint32_t restored = 0;
    try {
      restored = storage_->retrieve(pf, pages_, seq.req_id, &result.timeline);
    } catch (...) {
      storage_->release(pf);
      pages_.free_reqid(seq.req_id, /*defer_reclaim=*/false);
      throw;
    }
    restored_chunks = restored;
    seq.restored_pages = restored * storage_->pages_per_chunk();
    result.tier_restored_chunks = restored;
    result.tier_reused_tokens = restored * storage_->chunk_tokens();
  }
  result.tier_computed_tokens =
      static_cast<uint32_t>(prompt_tokens.size()) - result.tier_reused_tokens;

  {
    TimelineEvent ev;
    ev.phase = Phase::Compute;
    ev.t_ns = 0;
    ev.detail = "scheduler: prefill request (stub; single-seq FIFO)";
    result.timeline.push_back(std::move(ev));
  }

  model_.prefill(seq, pages_, &result.timeline);
  result.tier_verify_failures = seq.verify_failures;

  if (tier_) {
    // seq.tokens now holds prompt + first sampled token; only the prompt's
    // full chunks are cacheable.
    const std::vector<uint32_t> prompt_only(
        seq.tokens.begin(), seq.tokens.begin() + prompt_tokens.size());
    result.tier_stored_chunks = tier_->store_chunks(
        prompt_only, restored_chunks, pages_, seq.req_id, &result.timeline);
  }
  if (storage_) {
    const std::vector<uint32_t> prompt_only(
        seq.tokens.begin(), seq.tokens.begin() + prompt_tokens.size());
    result.tier_stored_chunks =
        storage_->admit(prompt_only, restored_chunks, pages_, seq.req_id,
                        &result.timeline)
            .admitted;
  }

  connector_.store_kv_blocks(pages_.physical_pool(), seq.block_table,
                             &result.timeline);

  // Pages already persisted to the IO path (new decode pages are not).
  size_t io_pages = seq.block_table.size();

  // Clear host staging to prove decode reloads from the IO path.
  for (uint32_t bid : seq.block_table) {
    float* p = pages_.physical_pool().data(bid);
    const uint32_t n = pages_.physical_pool().bytes_per_block() / 4u;
    for (uint32_t i = 0; i < n; ++i) p[i] = 0.f;
  }

  // --- Decode: step may map one more page; load → compute → store ---
  for (uint32_t step_i = 0; step_i < max_new_tokens; ++step_i) {
    if (!pages_.step(seq.req_id, seq.num_tokens + 1, &result.timeline)) {
      pages_.free_reqid(seq.req_id, /*defer_reclaim=*/false);
      throw std::runtime_error("Engine: step failed during decode");
    }
    seq.block_table = pages_.active_physical_blocks(seq.req_id);

    {
      TimelineEvent ev;
      ev.phase = Phase::Compute;
      ev.t_ns = 0;
      std::ostringstream oss;
      oss << "scheduler: decode step " << step_i;
      ev.detail = oss.str();
      result.timeline.push_back(std::move(ev));
    }

    // Only reload pages that were stored; a page that just became live has no
    // slab content yet (the slab may hold another request's bytes for that
    // physical block id).
    const std::vector<uint32_t> load_set(
        seq.block_table.begin(),
        seq.block_table.begin() +
            static_cast<std::ptrdiff_t>(std::min(io_pages, seq.block_table.size())));
    connector_.load_kv_blocks(pages_.physical_pool(), load_set,
                              &result.timeline);
    const uint32_t tok = model_.decode_step(seq, pages_, &result.timeline);
    result.output_tokens.push_back(tok);

    connector_.store_kv_blocks(pages_.physical_pool(), seq.block_table,
                               &result.timeline);
    io_pages = seq.block_table.size();
  }

  result.blocks_used = pages_.mapped_pages(seq.req_id);
  result.virt_pages_span = pages_.active_pages(seq.req_id);
  result.map_calls = pages_.stats().map_calls;
  result.deferred_reuse_hits = pages_.stats().deferred_reuse_hits;
  result.io_store_bytes = connector_.bytes_stored();
  result.io_load_bytes = connector_.bytes_loaded();
  result.io_ops = connector_.io_ops();

  // Deferred reclaim: keep physical maps on the slot for a future req.
  pages_.free_reqid(seq.req_id, /*defer_reclaim=*/cfg_.deferred_reclaim);
  {
    TimelineEvent ev;
    ev.phase = Phase::Compute;
    ev.t_ns = 0;
    ev.detail = cfg_.deferred_reclaim
                    ? "free_reqid (deferred reclaim: phys maps retained)"
                    : "free_reqid (eager unmap physical)";
    result.timeline.push_back(std::move(ev));
  }
  return result;
}

}  // namespace engine
}  // namespace iodirect
