#include "iodirect/engine/fake_model.hpp"

#include "iodirect/engine/tiering/types.hpp"
#include "time.hpp"

#include <cstring>
#include <sstream>

namespace iodirect {
namespace engine {

namespace {

inline uint32_t fold64(uint64_t x) {
  return static_cast<uint32_t>(x ^ (x >> 32));
}

}  // namespace

uint32_t FakeModel::fake_logits_argmax(uint32_t seed) const {
  return (seed * 2654435761u) % cfg_.vocab_size;
}

std::vector<uint64_t> FakeModel::page_seeds(
    const std::vector<uint32_t>& tokens) const {
  // Seed of page p = hash of the whole token prefix up to the page's last
  // token. Real KV has the same property (it depends on all earlier tokens),
  // which is what makes prefix reuse across requests valid.
  const uint32_t B = cfg_.block_size;
  std::vector<uint64_t> seeds;
  uint64_t h = tiering::kPrefixHashSeed;
  for (size_t i = 0; i < tokens.size(); ++i) {
    h = tiering::prefix_hash_extend(h, tokens[i]);
    if ((i + 1) % B == 0 || i + 1 == tokens.size()) seeds.push_back(h);
  }
  return seeds;
}

uint32_t FakeModel::prefill(SequenceState& seq, KvPageManager& pages,
                            std::vector<TimelineEvent>* timeline) {
  const uint64_t t0 = mono_ns();
  const uint32_t n = pages.active_pages(seq.req_id);
  const std::vector<uint64_t> seeds = page_seeds(seq.tokens);
  const uint32_t first_compute = seq.restored_pages;

  // Restored pages are *not* recomputed; verify them against what compute
  // would have produced so a bad L2 round-trip cannot go unnoticed.
  for (uint32_t page = 0; page < first_compute && page < n; ++page) {
    const uint32_t phys = pages.phys_of(seq.req_id, page);
    if (!pages.physical_pool().check_fake_kv(phys, seeds.at(page))) {
      seq.verify_failures += 1;
    }
  }
  // Virtual-contiguous fill: virt_page first_compute..n-1.
  for (uint32_t page = first_compute; page < n; ++page) {
    const uint32_t phys = pages.phys_of(seq.req_id, page);
    pages.physical_pool().fill_fake_kv(phys, seeds.at(page));
  }

  if (n > 0) {
    volatile float sink = pages.virt_data(seq.req_id, 0)[0];
    (void)sink;
  }

  const uint64_t prompt_hash = seeds.empty() ? tiering::kPrefixHashSeed
                                             : seeds.back();
  const uint32_t next =
      fake_logits_argmax(fold64(prompt_hash) ^ (seq.num_tokens * 31u));
  seq.tokens.push_back(next);
  seq.num_tokens += 1;

  if (timeline) {
    TimelineEvent ev;
    ev.phase = Phase::Prefill;
    ev.t_ns = mono_ns() - t0;
    std::ostringstream oss;
    oss << "prefill seq=" << seq.seq_id << " req=" << seq.req_id
        << " virt_pages=" << n << " computed_pages=" << (n - first_compute)
        << " restored_pages=" << first_compute
        << " prompt_tokens=" << (seq.num_tokens - 1) << " next_token=" << next
        << " (fake logits; virt-contiguous)";
    ev.detail = oss.str();
    timeline->push_back(std::move(ev));
  }
  return next;
}

uint32_t FakeModel::decode_step(SequenceState& seq, KvPageManager& pages,
                                std::vector<TimelineEvent>* timeline) {
  const uint64_t t0 = mono_ns();
  const uint32_t n = pages.active_pages(seq.req_id);

  // Hash every float of every live page: any corrupted/stale KV byte changes
  // the sampled token, so output equality across runs checks KV integrity.
  uint64_t acc = 1469598103934665603ull;
  const uint32_t floats = pages.physical_pool().bytes_per_block() / 4u;
  for (uint32_t page = 0; page < n; ++page) {
    const float* p = pages.virt_data(seq.req_id, page);
    for (uint32_t i = 0; i < floats; ++i) {
      uint32_t bits;
      std::memcpy(&bits, &p[i], sizeof(bits));
      acc = (acc ^ bits) * 1099511628211ull;
    }
  }

  const uint32_t next =
      fake_logits_argmax(fold64(acc) ^ (seq.num_tokens * 17u + 7u));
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
