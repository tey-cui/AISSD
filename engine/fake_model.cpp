#include "iodirect/engine/fake_model.hpp"

#include "time.hpp"

#include <sstream>

namespace iodirect {
namespace engine {

uint32_t FakeModel::fake_logits_argmax(uint32_t seed) const {
  return (seed * 2654435761u) % cfg_.vocab_size;
}

uint32_t FakeModel::prefill(SequenceState& seq, KvPageManager& pages,
                            std::vector<TimelineEvent>* timeline) {
  const uint64_t t0 = mono_ns();
  const uint32_t n = pages.mapped_pages(seq.req_id);

  // Virtual-contiguous fill: virt_page 0..n-1 (physical may be non-contig).
  for (uint32_t page = 0; page < n; ++page) {
    const uint32_t phys = pages.phys_of(seq.req_id, page);
    pages.physical_pool().fill_fake_kv(phys, seq.seq_id, page);
  }

  if (n > 0) {
    volatile float sink = pages.virt_data(seq.req_id, 0)[0];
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
    oss << "prefill seq=" << seq.seq_id << " req=" << seq.req_id
        << " virt_pages=" << n << " prompt_tokens=" << (seq.num_tokens - 1)
        << " next_token=" << next << " (fake logits; virt-contiguous)";
    ev.detail = oss.str();
    timeline->push_back(std::move(ev));
  }
  return next;
}

uint32_t FakeModel::decode_step(SequenceState& seq, KvPageManager& pages,
                                std::vector<TimelineEvent>* timeline) {
  const uint64_t t0 = mono_ns();
  const uint32_t n = pages.mapped_pages(seq.req_id);

  float acc = 0.f;
  for (uint32_t page = 0; page < n; ++page) {
    const float* p = pages.virt_data(seq.req_id, page);
    acc += p[0] + p[pages.physical_pool().bytes_per_block() / 4u - 1];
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
    oss << "decode seq=" << seq.seq_id << " req=" << seq.req_id
        << " step_token=" << next << " virt_pages_touched=" << n
        << " (fake logits; virt-contiguous)";
    ev.detail = oss.str();
    timeline->push_back(std::move(ev));
  }
  return next;
}

}  // namespace engine
}  // namespace iodirect
