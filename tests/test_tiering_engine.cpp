// End-to-end tiering tests: Engine + KvTierManager + L2 adapter
// (Mock / LocalSlab / iodirectd). KV content is a pure function of the token
// prefix and decode tokens hash every live KV float, so "same tokens as the
// non-tiered engine" proves restored KV bytes are correct.

#include "iodirect/engine/engine.hpp"
#include "iodirect/engine/tiering/kv_tier_manager.hpp"
#include "iodirect/engine/tiering/mock_l2_adapter.hpp"
#include "iodirect/engine/tiering/slab_l2_adapters.hpp"
#include "test_server_harness.hpp"

#include <cstdint>
#include <functional>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

using namespace iodirect::engine;
using namespace iodirect::engine::tiering;

namespace {

int failures = 0;
std::string g_label;

#define CHECK(cond)                                                       \
  do {                                                                    \
    if (!(cond)) {                                                        \
      std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ << " " << #cond \
                << " [" << g_label << "]\n";                              \
      ++failures;                                                         \
    }                                                                     \
  } while (0)

ModelConfig model_cfg() {
  ModelConfig c;
  c.block_size = 8;
  c.max_blocks = 48;
  c.vocab_size = 251;
  c.max_batch = 4;
  c.max_seq_tokens = 128;
  c.deferred_reclaim = true;
  return c;
}

TieringConfig tier_cfg() {
  TieringConfig t;
  t.tier_chunk_tokens = 16;  // 2 pages per chunk (block_size = 8)
  t.cache_salt = "tenant-x";
  return t;
}

SlotL2Config l2_cfg(uint64_t slots) {
  const ModelConfig c = model_cfg();
  SlotL2Config s;
  s.slot_bytes = 2ull * block_bytes(c);  // pages_per_chunk * block_bytes
  s.capacity_slots = slots;
  return s;
}

std::vector<uint32_t> prompt(uint32_t len, uint32_t salt = 0) {
  std::vector<uint32_t> p(len);
  for (uint32_t i = 0; i < len; ++i) p[i] = (i * 7u + 3u + salt * 13u) % 200u;
  return p;
}

std::vector<uint32_t> baseline(const std::vector<uint32_t>& p, uint32_t n) {
  Engine e(model_cfg());
  return e.run(p, n).output_tokens;
}

using Factory = std::function<std::shared_ptr<SlotL2Adapter>(uint64_t slots)>;

constexpr uint32_t kNew = 6;  // crosses a page boundary for len 40

void scenarios(const std::string& label, const Factory& make) {
  g_label = label;
  const auto A = prompt(40);  // 2 full chunks (32 tokens) + 8 tail
  const auto base_a = baseline(A, kNew);
  CHECK(base_a.size() == kNew);

  // Cold -> warm -> shared prefix -> unrelated.
  {
    auto l2 = make(16);
    Engine e(model_cfg(), l2, tier_cfg());
    CHECK(e.tier() && e.tier()->chunk_tokens() == 16);
    CHECK(e.tier()->chunk_tokens() != e.config().block_size);
    CHECK(e.tier()->pages_per_chunk() == 2);

    const auto r1 = e.run(A, kNew);
    CHECK(r1.tier_enabled && r1.tier_hit_chunks == 0 && r1.tier_stored_chunks == 2);
    CHECK(r1.tier_reused_tokens == 0 && r1.tier_computed_tokens == 40);
    CHECK(r1.output_tokens == base_a);
    CHECK(l2->stored_key_count() == 2 && l2->locked_key_count() == 0);

    const auto r2 = e.run(A, kNew);  // same engine: deferred-reclaim slot reuse
    CHECK(r2.tier_hit_chunks == 2 && r2.tier_restored_chunks == 2);
    CHECK(r2.tier_reused_tokens == 32 && r2.tier_computed_tokens == 8);
    CHECK(r2.tier_stored_chunks == 0);
    CHECK(r2.tier_verify_failures == 0);
    CHECK(r2.output_tokens == base_a);
    CHECK(l2->locked_key_count() == 0);
    CHECK(r2.deferred_reuse_hits > r1.deferred_reuse_hits);

    bool saw_lookup = false, saw_load = false, saw_store = false;
    for (const auto& ev : r2.timeline) {
      saw_lookup |= ev.phase == Phase::TierLookup;
      saw_load |= ev.phase == Phase::TierLoad;
      saw_store |= ev.phase == Phase::TierStore;
    }
    CHECK(saw_lookup && saw_load && !saw_store);

    // B shares exactly the first chunk (16 tokens) with A.
    auto B = A;
    for (size_t i = 16; i < B.size(); ++i) B[i] = (B[i] + 91u) % 200u;
    const auto r3 = e.run(B, kNew);
    CHECK(r3.tier_hit_chunks == 1 && r3.tier_reused_tokens == 16);
    CHECK(r3.tier_stored_chunks == 1);
    CHECK(r3.tier_verify_failures == 0);
    CHECK(r3.output_tokens == baseline(B, kNew));
    CHECK(l2->stored_key_count() == 3);

    // C differs at token 0 => chained hash differs for every chunk.
    auto C = A;
    C[0] = (C[0] + 1u) % 200u;
    const auto r4 = e.run(C, kNew);
    CHECK(r4.tier_hit_chunks == 0 && r4.tier_stored_chunks == 2);
    CHECK(r4.output_tokens == baseline(C, kNew));
    CHECK(l2->locked_key_count() == 0);

    // Prompt shorter than one tier chunk: no lookup, no store.
    const auto S = prompt(10);
    const auto r5 = e.run(S, 3);
    CHECK(r5.tier_hit_chunks == 0 && r5.tier_stored_chunks == 0);
    CHECK(r5.output_tokens == baseline(S, 3));
    CHECK(l2->stored_key_count() == 5);

    // Exactly one chunk, no tail.
    const auto E = prompt(16, 5);
    e.run(E, 2);
    const auto r6 = e.run(E, 2);
    CHECK(r6.tier_hit_chunks == 1 && r6.tier_computed_tokens == 0);
    CHECK(r6.output_tokens == baseline(E, 2));
  }

  // Prefix policy: chunk 1 present but chunk 0 evicted => no hit, and the
  // stray lock on chunk 1 is released.
  {
    auto l2 = make(16);
    Engine e(model_cfg(), l2, tier_cfg());
    e.run(A, kNew);
    const auto keys = e.tier()->chunk_keys(A);
    CHECK(keys.size() == 2);
    CHECK(l2->delete_keys({keys[0]}) == 1);
    const auto r = e.run(A, kNew);
    CHECK(r.tier_hit_chunks == 0 && r.tier_restored_chunks == 0);
    CHECK(r.tier_stored_chunks == 1);  // chunk 0 rewritten, chunk 1 duplicate
    CHECK(r.output_tokens == base_a);
    CHECK(l2->locked_key_count() == 0 && l2->stored_key_count() == 2);
    const auto r2 = e.run(A, kNew);
    CHECK(r2.tier_hit_chunks == 2);
  }

  // Capacity pressure: only one chunk fits; later run hits only chunk 0.
  {
    auto l2 = make(1);
    Engine e(model_cfg(), l2, tier_cfg());
    const auto r1 = e.run(A, kNew);
    CHECK(r1.tier_stored_chunks == 1);
    CHECK(l2->stats().capacity_skips == 1);
    const auto r2 = e.run(A, kNew);
    CHECK(r2.tier_hit_chunks == 1 && r2.tier_reused_tokens == 16);
    CHECK(r2.output_tokens == base_a);
  }

  // A corrupted L2 object is caught by restored-page verification.
  {
    auto l2 = make(16);
    Engine e(model_cfg(), l2, tier_cfg());
    const auto D = prompt(40, 9);
    const auto keys = e.tier()->chunk_keys(D);
    std::vector<uint8_t> junk(static_cast<size_t>(l2->config().slot_bytes), 0x5A);
    const L2TaskId id =
        l2->submit_store_task({keys[0]}, {{junk.data(), junk.size()}});
    (void)id;
    CHECK(l2->wait_idle(5000));
    const auto r = e.run(D, kNew);
    CHECK(r.tier_hit_chunks >= 1);
    CHECK(r.tier_verify_failures == 2);  // both pages of the poisoned chunk
  }

  // Two engines share one L2: the second serves from the first's chunks.
  {
    auto l2 = make(16);
    Engine e1(model_cfg(), l2, tier_cfg());
    e1.run(A, kNew);
    Engine e2(model_cfg(), l2, tier_cfg());
    const auto r = e2.run(A, kNew);
    CHECK(r.tier_hit_chunks == 2 && r.tier_verify_failures == 0);
    CHECK(r.output_tokens == base_a);
  }
}

void test_mock_faults() {
  g_label = "mock-faults";
  const auto A = prompt(40);
  const auto base_a = baseline(A, kNew);

  // Load failure after a successful lookup: recompute, release locks.
  {
    auto l2 = std::make_shared<MockL2Adapter>(l2_cfg(16));
    Engine e(model_cfg(), l2, tier_cfg());
    e.run(A, kNew);
    l2->fail_next_reads(1);
    const auto r = e.run(A, kNew);
    CHECK(r.tier_hit_chunks == 2 && r.tier_restored_chunks == 0);
    CHECK(r.tier_reused_tokens == 0 && r.tier_computed_tokens == 40);
    CHECK(r.output_tokens == base_a);
    CHECK(e.tier()->stats().retrieve_failures == 2);
    CHECK(l2->wait_idle(5000) && l2->locked_key_count() == 0);
  }

  // Store failure is non-fatal for the request.
  {
    auto l2 = std::make_shared<MockL2Adapter>(l2_cfg(16));
    Engine e(model_cfg(), l2, tier_cfg());
    l2->fail_next_writes(1);
    const auto r = e.run(A, kNew);
    CHECK(r.tier_stored_chunks == 0 && r.output_tokens == base_a);
    CHECK(e.tier()->stats().store_failures == 1);
    const auto r2 = e.run(A, kNew);
    CHECK(r2.tier_stored_chunks == 2);
  }

  // Slow L2 (simulated bandwidth) still correct.
  {
    SlotL2Config c = l2_cfg(16);
    c.sim_bandwidth_bytes_per_s = 8.0 * 1024 * 1024;
    auto l2 = std::make_shared<MockL2Adapter>(c);
    Engine e(model_cfg(), l2, tier_cfg());
    e.run(A, kNew);
    const auto r = e.run(A, kNew);
    CHECK(r.tier_hit_chunks == 2 && r.output_tokens == base_a);
  }
}

void test_config() {
  g_label = "config";
  auto l2 = std::make_shared<MockL2Adapter>(l2_cfg(4));
  // Default tier chunk = 2 * block_size (never equal to block_size).
  {
    Engine e(model_cfg(), l2, TieringConfig{});
    CHECK(e.tier()->chunk_tokens() == 16 && e.tier()->pages_per_chunk() == 2);
  }
  // Larger multiple.
  {
    TieringConfig t;
    t.tier_chunk_tokens = 32;
    KvTierManager m(model_cfg(), t, l2);
    CHECK(m.pages_per_chunk() == 4);
    CHECK(m.chunk_bytes() == 4ull * block_bytes(model_cfg()));
    // Keys: only full chunks, prefix-chained.
    const auto p = prompt(70);
    CHECK(m.chunk_keys(p).size() == 2);
    auto q = p;
    q[40] ^= 1;  // changes chunk 1 only
    const auto kp = m.chunk_keys(p), kq = m.chunk_keys(q);
    CHECK(kp[0] == kq[0] && kp[1] != kq[1]);
  }
  // Not a multiple of block_size => rejected.
  {
    TieringConfig t;
    t.tier_chunk_tokens = 12;
    bool threw = false;
    try {
      KvTierManager m(model_cfg(), t, l2);
    } catch (const std::invalid_argument&) {
      threw = true;
    }
    CHECK(threw);
  }
  // Salt / model id isolate namespaces.
  {
    TieringConfig a = tier_cfg(), b = tier_cfg();
    b.cache_salt = "tenant-y";
    KvTierManager ma(model_cfg(), a, l2), mb(model_cfg(), b, l2);
    const auto p = prompt(32);
    CHECK(ma.chunk_keys(p)[0] != mb.chunk_keys(p)[0]);
    TieringConfig c = tier_cfg();
    c.model_id = 2;
    KvTierManager mc(model_cfg(), c, l2);
    CHECK(ma.chunk_keys(p)[0] != mc.chunk_keys(p)[0]);
  }
}

void test_page_manager_live_span() {
  g_label = "live-span";
  // Deferred-retained pages must not leak stale bytes into the next request.
  ModelConfig c = model_cfg();
  KvPageManager pm(c);
  const uint32_t a = pm.alloc_reqid();
  CHECK(pm.step(a, 24));
  for (uint32_t p = 0; p < pm.active_pages(a); ++p) {
    pm.physical_pool().fill_fake_kv(pm.phys_of(a, p), 77 + p);
  }
  pm.free_reqid(a, /*defer_reclaim=*/true);
  const uint32_t b = pm.alloc_reqid();
  CHECK(b == a);  // deferred slot reused
  CHECK(pm.active_pages(b) == 0 && pm.mapped_pages(b) == 3);
  CHECK(pm.step(b, 8));
  CHECK(pm.active_pages(b) == 1 && pm.active_physical_blocks(b).size() == 1);
  CHECK(pm.mapped_physical_blocks(b).size() == 3);
  const float* p0 = pm.virt_data(b, 0);
  bool zero = true;
  for (uint32_t i = 0; i < pm.physical_pool().bytes_per_block() / 4; ++i) {
    zero &= p0[i] == 0.f;
  }
  CHECK(zero);
  pm.free_reqid(b, false);
}

}  // namespace

int main() {
  test_config();
  test_page_manager_live_span();

  scenarios("mock", [](uint64_t n) {
    return std::shared_ptr<SlotL2Adapter>(new MockL2Adapter(l2_cfg(n)));
  });
  test_mock_faults();
  scenarios("local_slab", [](uint64_t n) {
    return std::shared_ptr<SlotL2Adapter>(new LocalSlabL2Adapter(l2_cfg(n)));
  });

  try {
    iodirect::test::ServerHarness server(19703);
    iodirect::Store store = server.connect();
    scenarios("iodirectd", [&](uint64_t n) {
      return std::shared_ptr<SlotL2Adapter>(
          new IodirectStoreL2Adapter(store, l2_cfg(n)));
    });
  } catch (const std::exception& e) {
    std::cerr << "exception: " << e.what() << "\n";
    ++failures;
  }

  if (failures) {
    std::cerr << failures << " failure(s)\n";
    return 1;
  }
  std::cout << "test_tiering_engine OK\n";
  return 0;
}
