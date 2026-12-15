#include "iodirect/engine/engine.hpp"

#include <sstream>
#include <stdexcept>

namespace iodirect {
namespace engine {

Engine::Engine(ModelConfig cfg)
    : cfg_(cfg),
      pages_(cfg_),
      connector_(cfg_),
      model_(cfg_) {}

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

  // --- Prefill: step maps physical lazily, then fake compute + IO store ---
  if (!pages_.step(seq.req_id, seq.num_tokens, &result.timeline)) {
    pages_.free_reqid(seq.req_id, /*defer_reclaim=*/false);
    throw std::runtime_error("Engine: step failed during prefill");
  }
  seq.block_table = pages_.mapped_physical_blocks(seq.req_id);

  {
    TimelineEvent ev;
    ev.phase = Phase::Compute;
    ev.t_ns = 0;
    ev.detail = "scheduler: prefill request (stub; single-seq FIFO)";
    result.timeline.push_back(std::move(ev));
  }

  model_.prefill(seq, pages_, &result.timeline);
  connector_.store_kv_blocks(pages_.physical_pool(), seq.block_table,
                             &result.timeline);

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
    seq.block_table = pages_.mapped_physical_blocks(seq.req_id);

    {
      TimelineEvent ev;
      ev.phase = Phase::Compute;
      ev.t_ns = 0;
      std::ostringstream oss;
      oss << "scheduler: decode step " << step_i;
      ev.detail = oss.str();
      result.timeline.push_back(std::move(ev));
    }

    connector_.load_kv_blocks(pages_.physical_pool(), seq.block_table,
                              &result.timeline);
    const uint32_t tok = model_.decode_step(seq, pages_, &result.timeline);
    result.output_tokens.push_back(tok);

    connector_.store_kv_blocks(pages_.physical_pool(), seq.block_table,
                               &result.timeline);
  }

  result.blocks_used = pages_.mapped_pages(seq.req_id);
  result.virt_pages_span = result.blocks_used;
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
