#include "iodirect/engine/fake_model.hpp"

#include "time.hpp"

#include <sstream>

namespace iodirect {
namespace engine {

uint32_t FakeModel::fake_logits_argmax(uint32_t seed) const {
  // Deterministic stub: not a real matmul — just a reproducible token id.
  return (seed * 2654435761u) % cfg_.vocab_size;
}

uint32_t FakeModel::prefill(SequenceState& seq, BlockPool& pool,
                            std::vector<TimelineEvent>* timeline) {
  const uint64_t t0 = mono_ns();

  // Materialize fake K/V into every allocated page for this sequence.
  for (uint32_t page = 0; page < seq.block_table.size(); ++page) {
    pool.fill_fake_kv(seq.block_table[page], seq.seq_id, page);
  }

  // Stub "attention + FFN": touch page 0 so the compiler cannot DCE the fill.
  if (!seq.block_table.empty()) {
    volatile float sink = pool.data(seq.block_table[0])[0];
    (void)sink;
  }

  const uint32_t next =
      fake_logits_argmax(seq.seq_id * 31u + seq.num_tokens);
  seq.tokens.push_back(next);
  seq.num_tokens += 1;

  if (timeline) {
    TimelineEvent ev;
    ev.phase = Phase::Prefill;
    ev.t_ns = mono_ns() - t0;
    std::ostringstream oss;
    oss << "prefill seq=" << seq.seq_id << " pages=" << seq.block_table.size()
        << " prompt_tokens=" << (seq.num_tokens - 1) << " next_token=" << next
        << " (fake logits)";
    ev.detail = oss.str();
    timeline->push_back(std::move(ev));
  }
  return next;
}

uint32_t FakeModel::decode_step(SequenceState& seq, BlockPool& pool,
                                std::vector<TimelineEvent>* timeline) {
  const uint64_t t0 = mono_ns();

  // "Read" KV from resident pages (checksum touch).
  float acc = 0.f;
  for (uint32_t bid : seq.block_table) {
    const float* p = pool.data(bid);
    acc += p[0] + p[pool.bytes_per_block() / 4u - 1];
  }
  volatile float sink = acc;
  (void)sink;

  const uint32_t next =
      fake_logits_argmax(seq.seq_id * 17u + seq.num_tokens + 7u);
  seq.tokens.push_back(next);
  seq.num_tokens += 1;

  if (timeline) {
    TimelineEvent ev;
    ev.phase = Phase::Decode;
    ev.t_ns = mono_ns() - t0;
    std::ostringstream oss;
    oss << "decode seq=" << seq.seq_id << " step_token=" << next
        << " pages_touched=" << seq.block_table.size() << " (fake logits)";
    ev.detail = oss.str();
    timeline->push_back(std::move(ev));
  }
  return next;
}

}  // namespace engine
}  // namespace iodirect
