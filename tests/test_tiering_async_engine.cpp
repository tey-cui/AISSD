// End-to-end async tiering: Engine + StorageManager (L1 + Store/Prefetch/
// Eviction controllers) on Mock / LocalSlab / iodirectd L2 backends. KV is a
// pure function of the token prefix and decode tokens hash every live KV
// float, so "same tokens as the non-tiered engine" proves the restored bytes.

#include "iodirect/engine/engine.hpp"
#include "iodirect/engine/tiering/mock_l2_adapter.hpp"
#include "iodirect/engine/tiering/slab_l2_adapters.hpp"
#include "iodirect/engine/tiering/storage_manager.hpp"
#include "test_server_harness.hpp"

#include <atomic>
#include <functional>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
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
  t.tier_chunk_tokens = 16;
  t.cache_salt = "tenant-x";
  return t;
}

SlotL2Config l2_cfg(uint64_t slots) {
  SlotL2Config s;
  s.slot_bytes = 2ull * block_bytes(model_cfg());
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

constexpr uint32_t kNew = 6;

std::shared_ptr<StorageManager> make_sm(std::shared_ptr<SlotL2Adapter> l2,
                                        uint64_t l1_chunks,
                                        bool eviction_thread = false) {
  StorageManagerConfig s;
  s.l1_capacity_chunks = l1_chunks;
  s.eviction_thread = eviction_thread;
  return std::make_shared<StorageManager>(model_cfg(), tier_cfg(), s, l2);
}

void expect_no_leaks(StorageManager& sm, SlotL2Adapter& l2) {
  CHECK(sm.flush(10000));
  CHECK(l2.wait_idle(10000));
  CHECK(sm.l1().locked_count() == 0);
  CHECK(sm.l1().read_lock_count() == 0);
  CHECK(sm.l1().store_pending_count() == 0);
  CHECK(l2.locked_key_count() == 0);
  CHECK(sm.store().inflight_tasks() == 0 && sm.store().inflight_bytes() == 0);
  CHECK(sm.prefetch().inflight() == 0);
}

void scenarios(const std::string& label, const Factory& make) {
  g_label = label;
  const auto A = prompt(40);  // 2 full chunks + 8 tail
  const auto base_a = baseline(A, kNew);

  // Cold -> warm (L1) -> L1 flushed (L2) -> shared prefix -> unrelated.
  {
    auto l2 = make(16);
    auto sm = make_sm(l2, 8);
    Engine e(model_cfg(), sm);
    CHECK(e.storage() == sm.get() && e.tier() == nullptr);

    const auto r1 = e.run(A, kNew);
    CHECK(r1.tier_enabled && r1.tier_async);
    CHECK(r1.tier_chunk_tokens == 16 && r1.tier_chunk_tokens != e.config().block_size);
    CHECK(r1.tier_hit_chunks == 0 && r1.tier_restored_chunks == 0);
    CHECK(r1.tier_stored_chunks == 2);  // admitted to L1, L2 push is async
    CHECK(r1.tier_reused_tokens == 0 && r1.tier_computed_tokens == 40);
    CHECK(r1.output_tokens == base_a);
    expect_no_leaks(*sm, *l2);
    CHECK(l2->stored_key_count() == 2);

    const auto r2 = e.run(A, kNew);  // served straight from L1
    CHECK(r2.tier_hit_chunks == 2 && r2.tier_restored_chunks == 2);
    CHECK(r2.tier_l1_hit_chunks == 2 && r2.tier_l2_hit_chunks == 0);
    CHECK(r2.tier_reused_tokens == 32 && r2.tier_computed_tokens == 8);
    CHECK(r2.tier_stored_chunks == 0 && r2.tier_verify_failures == 0);
    CHECK(r2.output_tokens == base_a);
    CHECK(r2.deferred_reuse_hits > r1.deferred_reuse_hits);
    expect_no_leaks(*sm, *l2);

    bool saw_lookup = false, saw_load = false;
    for (const auto& ev : r2.timeline) {
      saw_lookup |= ev.phase == Phase::TierLookup;
      saw_load |= ev.phase == Phase::TierLoad;
    }
    CHECK(saw_lookup && saw_load);

    // Drop L1: the next request is served by an async L2 -> L1 load.
    CHECK(sm->l1().evict_lru(100).size() == 2);
    const uint64_t loads0 = l2->stats().load_tasks;
    const auto r3 = e.run(A, kNew);
    CHECK(r3.tier_hit_chunks == 2 && r3.tier_restored_chunks == 2);
    CHECK(r3.tier_l1_hit_chunks == 0 && r3.tier_l2_hit_chunks == 2);
    CHECK(r3.tier_verify_failures == 0 && r3.output_tokens == base_a);
    CHECK(l2->stats().load_tasks == loads0 + 1);
    CHECK(r3.tier_stored_chunks == 0);  // loaded chunks are not re-pushed
    CHECK(sm->store().stats().enqueued == 2);
    expect_no_leaks(*sm, *l2);

    // B shares exactly the first chunk with A.
    auto B = A;
    for (size_t i = 16; i < B.size(); ++i) B[i] = (B[i] + 91u) % 200u;
    const auto r4 = e.run(B, kNew);
    CHECK(r4.tier_hit_chunks == 1 && r4.tier_reused_tokens == 16);
    CHECK(r4.tier_stored_chunks == 1 && r4.tier_verify_failures == 0);
    CHECK(r4.output_tokens == baseline(B, kNew));
    expect_no_leaks(*sm, *l2);
    CHECK(l2->stored_key_count() == 3);

    // C differs at token 0 => no chunk matches.
    auto C = A;
    C[0] = (C[0] + 1u) % 200u;
    const auto r5 = e.run(C, kNew);
    CHECK(r5.tier_hit_chunks == 0 && r5.tier_stored_chunks == 2);
    CHECK(r5.output_tokens == baseline(C, kNew));

    // Shorter than one chunk: nothing to look up or store.
    const auto S = prompt(10);
    const auto r6 = e.run(S, 3);
    CHECK(r6.tier_hit_chunks == 0 && r6.tier_stored_chunks == 0);
    CHECK(r6.output_tokens == baseline(S, 3));

    // Exactly one chunk, no tail.
    const auto E = prompt(16, 5);
    e.run(E, 2);
    const auto r7 = e.run(E, 2);
    CHECK(r7.tier_hit_chunks == 1 && r7.tier_computed_tokens == 0);
    CHECK(r7.output_tokens == baseline(E, 2));
    expect_no_leaks(*sm, *l2);
    sm->shutdown();
  }

  // L1 holds a single chunk: admission is partial, tokens still correct, and
  // later requests are served from L2 for whatever got there.
  {
    auto l2 = make(16);
    auto sm = make_sm(l2, 1, /*eviction_thread=*/true);
    Engine e(model_cfg(), sm);
    for (int i = 0; i < 4; ++i) {
      const auto r = e.run(A, kNew);
      CHECK(r.output_tokens == base_a && r.tier_verify_failures == 0);
      CHECK(sm->flush(10000));
    }
    expect_no_leaks(*sm, *l2);
    CHECK(l2->stored_key_count() >= 1);
    sm->shutdown();
  }

  // A corrupted L2 object is caught by restored-page verification.
  {
    auto l2 = make(16);
    auto sm = make_sm(l2, 8);
    Engine e(model_cfg(), sm);
    const auto D = prompt(40, 9);
    const auto keys = sm->chunk_keys(D);
    std::vector<uint8_t> junk(static_cast<size_t>(l2->config().slot_bytes), 0x5A);
    l2->submit_store_task({keys[0]}, {{junk.data(), junk.size()}});
    CHECK(l2->wait_idle(5000));
    const auto r = e.run(D, kNew);
    CHECK(r.tier_hit_chunks >= 1);
    CHECK(r.tier_verify_failures == 2);  // both pages of the poisoned chunk
    sm->shutdown();
  }

  // Two engines share one StorageManager from two threads.
  {
    auto l2 = make(32);
    auto sm = make_sm(l2, 12, /*eviction_thread=*/true);
    const std::vector<std::vector<uint32_t>> prompts = {
        prompt(40, 1), prompt(48, 2), prompt(40, 3), prompt(33, 4)};
    std::vector<std::vector<uint32_t>> want;
    for (const auto& p : prompts) want.push_back(baseline(p, kNew));
    std::atomic<int> bad{0};
    std::atomic<uint32_t> verify{0};
    auto worker = [&](int tid) {
      Engine e(model_cfg(), sm);
      for (int it = 0; it < 12; ++it) {
        const size_t i = (static_cast<size_t>(tid) + it) % prompts.size();
        const auto r = e.run(prompts[i], kNew);
        if (r.output_tokens != want[i]) ++bad;
        verify += r.tier_verify_failures;
        if (it % 4 == 3) sm->l1().evict_lru(3);
      }
    };
    std::thread t1(worker, 0), t2(worker, 1);
    t1.join();
    t2.join();
    CHECK(bad.load() == 0 && verify.load() == 0);
    expect_no_leaks(*sm, *l2);
    sm->shutdown();
  }
}

void test_mock_faults() {
  g_label = "mock-faults";
  const auto A = prompt(40);
  const auto base_a = baseline(A, kNew);

  // L2 read failure => request falls back to recompute, nothing leaks.
  {
    auto l2 = std::make_shared<MockL2Adapter>(l2_cfg(16));
    auto sm = make_sm(l2, 8);
    Engine e(model_cfg(), sm);
    e.run(A, kNew);
    CHECK(sm->flush(5000));
    sm->l1().evict_lru(100);
    l2->fail_next_reads(1);
    const auto r = e.run(A, kNew);
    CHECK(r.tier_restored_chunks == 0 && r.tier_computed_tokens == 40);
    CHECK(r.output_tokens == base_a);
    expect_no_leaks(*sm, *l2);
    const auto r2 = e.run(A, kNew);  // recomputed chunks were re-admitted
    CHECK(r2.tier_hit_chunks == 2 && r2.output_tokens == base_a);
    expect_no_leaks(*sm, *l2);
  }

  // L2 write failure is non-fatal and the chunk stays servable from L1.
  {
    auto l2 = std::make_shared<MockL2Adapter>(l2_cfg(16));
    auto sm = make_sm(l2, 8);
    Engine e(model_cfg(), sm);
    l2->fail_next_writes(1);
    const auto r = e.run(A, kNew);
    CHECK(r.output_tokens == base_a);
    CHECK(sm->flush(5000));
    CHECK(sm->store().stats().tasks_failed == 1);
    CHECK(l2->stored_key_count() == 0);
    const auto r2 = e.run(A, kNew);
    CHECK(r2.tier_l1_hit_chunks == 2 && r2.output_tokens == base_a);
    expect_no_leaks(*sm, *l2);
  }

  // Slow L2: the prefetch is submitted before page mapping and the request is
  // still correct; the L2->L1 load shows up in the prefetch timing.
  {
    SlotL2Config c = l2_cfg(16);
    c.sim_latency_us = 30000;
    auto l2 = std::make_shared<MockL2Adapter>(c);
    auto sm = make_sm(l2, 8);
    Engine e(model_cfg(), sm);
    e.run(A, kNew);
    CHECK(sm->flush(5000));
    sm->l1().evict_lru(100);
    const auto r = e.run(A, kNew);
    CHECK(r.tier_l2_hit_chunks == 2 && r.output_tokens == base_a);
    expect_no_leaks(*sm, *l2);
  }
}

}  // namespace

int main() {
  scenarios("mock", [](uint64_t n) {
    return std::shared_ptr<SlotL2Adapter>(new MockL2Adapter(l2_cfg(n)));
  });
  test_mock_faults();
  scenarios("local_slab", [](uint64_t n) {
    return std::shared_ptr<SlotL2Adapter>(new LocalSlabL2Adapter(l2_cfg(n)));
  });

  try {
    iodirect::test::ServerHarness server(19704);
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
  std::cout << "test_tiering_async_engine OK\n";
  return 0;
}
