#include "iodirect/engine/engine.hpp"

#include "time.hpp"

#include <sstream>

namespace iodirect {
namespace engine {

Engine::Engine(ModelConfig cfg)
    : cfg_(cfg),
      pool_(cfg_),
      connector_(cfg_),
      model_(cfg_) {}

void Engine::ensure_pages(SequenceState& seq, uint32_t needed_tokens,
                          std::vector<TimelineEvent>* tl) {
  const uint32_t need_pages =
      (needed_tokens + cfg_.block_size - 1) / cfg_.block_size;
  while (seq.block_table.size() < need_pages) {
    const uint32_t bid = pool_.alloc();
    seq.block_table.push_back(bid);
    if (tl) {
      TimelineEvent ev;
      ev.phase = Phase::Compute;
      ev.t_ns = 0;
      std::ostringstream oss;
      oss << "alloc block id=" << bid
          << " → page=" << (seq.block_table.size() - 1)
          << " (paged KV table)";
      ev.detail = oss.str();
      tl->push_back(std::move(ev));
    }
  }
}

EngineResult Engine::run(const std::vector<uint32_t>& prompt_tokens,
                         uint32_t max_new_tokens) {
  EngineResult result;
  SequenceState seq;
  seq.seq_id = next_seq_id_++;
  seq.tokens = prompt_tokens;
  seq.num_tokens = static_cast<uint32_t>(prompt_tokens.size());

  // --- Prefill path: allocate → write fake KV → store via gpu_sim ---
  ensure_pages(seq, seq.num_tokens, &result.timeline);

  {
    TimelineEvent ev;
    ev.phase = Phase::Compute;
    ev.t_ns = 0;
    ev.detail = "scheduler: prefill request (stub; single-seq FIFO)";
    result.timeline.push_back(std::move(ev));
  }

  model_.prefill(seq, pool_, &result.timeline);
  connector_.store_kv_blocks(pool_, seq.block_table, &result.timeline);

  // Clear host staging to prove decode reloads from the IO path.
  for (uint32_t bid : seq.block_table) {
    float* p = pool_.data(bid);
    const uint32_t n = pool_.bytes_per_block() / 4u;
    for (uint32_t i = 0; i < n; ++i) p[i] = 0.f;
  }

  // --- Decode path: load KV via gpu_sim → stub compute → emit tokens ---
  for (uint32_t step = 0; step < max_new_tokens; ++step) {
    ensure_pages(seq, seq.num_tokens + 1, &result.timeline);

    {
      TimelineEvent ev;
      ev.phase = Phase::Compute;
      ev.t_ns = 0;
      std::ostringstream oss;
      oss << "scheduler: decode step " << step;
      ev.detail = oss.str();
      result.timeline.push_back(std::move(ev));
    }

    connector_.load_kv_blocks(pool_, seq.block_table, &result.timeline);
    const uint32_t tok = model_.decode_step(seq, pool_, &result.timeline);
    result.output_tokens.push_back(tok);

    // Persist updated pages after decode (vLLM-like write-back of new KV).
    connector_.store_kv_blocks(pool_, seq.block_table, &result.timeline);
  }

  result.blocks_used = static_cast<uint32_t>(seq.block_table.size());
  result.io_store_bytes = connector_.bytes_stored();
  result.io_load_bytes = connector_.bytes_loaded();
  result.io_ops = connector_.io_ops();

  // Free blocks back to the pool (demo cleanup).
  for (uint32_t bid : seq.block_table) {
    pool_.free(bid);
  }
  return result;
}

}  // namespace engine
}  // namespace iodirect
