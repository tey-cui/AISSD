// Async StoreController / PrefetchController / EvictionController, driven
// through StorageManager on the Mock L2 adapter (simulated latency exposes the
// asynchrony; fault injection exercises the error paths).

#include "iodirect/engine/tiering/mock_l2_adapter.hpp"
#include "iodirect/engine/tiering/storage_manager.hpp"

#include <atomic>
#include <chrono>
#include <cstring>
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
  return c;
}

TieringConfig tier_cfg() {
  TieringConfig t;
  t.tier_chunk_tokens = 16;
  t.cache_salt = "tenant";
  return t;
}

std::vector<uint32_t> prompt(uint32_t len, uint32_t salt = 0) {
  std::vector<uint32_t> p(len);
  for (uint32_t i = 0; i < len; ++i) p[i] = (i * 7u + 3u + salt * 13u) % 200u;
  return p;
}

uint8_t pattern(size_t i) { return static_cast<uint8_t>(0x11 * (i + 1)); }

struct RigOpts {
  uint64_t l1_chunks = 16;
  uint64_t l2_slots = 64;
  int64_t l2_latency_us = 0;
  bool eviction_thread = false;  // tests tick() by hand unless they need it
  uint64_t store_budget_bytes = 0;
  size_t store_batch = 64;
  int64_t prefetch_timeout_ms = 10000;
  EvictionConfig eviction;
};

struct Rig {
  std::shared_ptr<MockL2Adapter> l2;
  std::unique_ptr<StorageManager> sm;
  uint64_t chunk_bytes = 0;

  explicit Rig(const RigOpts& o = {}) {
    const ModelConfig mc = model_cfg();
    SlotL2Config sc;
    sc.slot_bytes = 2ull * block_bytes(mc);
    sc.capacity_slots = o.l2_slots;
    sc.sim_latency_us = o.l2_latency_us;
    chunk_bytes = sc.slot_bytes;
    l2 = std::make_shared<MockL2Adapter>(sc);
    StorageManagerConfig s;
    s.l1_capacity_chunks = o.l1_chunks;
    s.eviction_thread = o.eviction_thread;
    s.store.budget_bytes = o.store_budget_bytes;
    s.store.max_batch_chunks = o.store_batch;
    s.prefetch.request_timeout_ms = o.prefetch_timeout_ms;
    s.eviction = o.eviction;
    sm.reset(new StorageManager(mc, tier_cfg(), s, l2));
  }

  // Write chunks into L1 (as the engine's admit() would); the StoreController
  // pushes them to L2 asynchronously.
  void put(const std::vector<ObjectKey>& keys, size_t first_pattern = 0) {
    auto& l1 = sm->l1();
    auto g = l1.reserve_write(keys);
    std::vector<uint64_t> tickets;
    for (size_t i = 0; i < keys.size(); ++i) {
      CHECK(g[i].ok());
      std::memset(g[i].view.data, pattern(first_pattern + i), chunk_bytes);
      tickets.push_back(g[i].ticket);
    }
    for (auto s : l1.finish_write(keys, tickets)) CHECK(s == L1Status::Ok);
  }

  bool all_bytes(const MemoryView& v, uint8_t b) const {
    if (v.nbytes != chunk_bytes) return false;
    const uint8_t* p = static_cast<const uint8_t*>(v.data);
    for (uint64_t i = 0; i < v.nbytes; ++i) {
      if (p[i] != b) return false;
    }
    return true;
  }

  void quiesce() {
    CHECK(sm->flush(10000));
    CHECK(l2->wait_idle(10000));
  }

  // Nothing locked anywhere.
  void expect_clean() {
    CHECK(l2->wait_idle(10000));
    CHECK(sm->l1().locked_count() == 0);
    CHECK(sm->l1().read_lock_count() == 0);
    CHECK(l2->locked_key_count() == 0);
  }
};

ObjectKey mk(uint64_t h, const std::string& salt = "s", uint32_t model = 1) {
  ObjectKey k;
  k.hash = h;
  k.chunk_tokens = 16;
  k.model_id = model;
  k.cache_salt = salt;
  return k;
}

bool wait_until(const std::function<bool()>& pred, int ms = 5000) {
  const auto t0 = std::chrono::steady_clock::now();
  while (!pred()) {
    if (std::chrono::steady_clock::now() - t0 > std::chrono::milliseconds(ms)) {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  return true;
}

// ---------------------------------------------------------------- store ----

void test_store_async() {
  g_label = "store-async";
  RigOpts o;
  o.l2_latency_us = 150000;  // 150 ms per L2 task
  Rig r(o);
  const auto keys = r.sm->chunk_keys(prompt(48));
  CHECK(keys.size() == 3);

  const auto t0 = std::chrono::steady_clock::now();
  r.put(keys);
  const auto put_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now() - t0)
                          .count();
  CHECK(put_ms < 100);  // admission does not wait for the L2 push
  CHECK(r.sm->store().stats().tasks_completed == 0);  // push still in flight
  for (const auto& k : keys) CHECK(r.sm->l1().evict({k}).empty());  // protected

  // While the push is in flight the object is read-locked by the controller.
  CHECK(wait_until([&] { return r.sm->l1().read_lock_count() > 0; }, 2000));
  for (const auto& k : keys) CHECK(r.sm->l1().evict({k}).empty());

  r.quiesce();
  CHECK(r.l2->stored_key_count() == 3);
  CHECK(r.sm->l1().read_lock_count() == 0);
  CHECK(r.sm->l1().store_pending_count() == 0);
  CHECK(r.sm->l1().evictable_count() == 3);
  const auto st = r.sm->store().stats();
  CHECK(st.enqueued == 3 && st.chunks_submitted == 3);
  CHECK(st.tasks_failed == 0 && st.tasks_completed == st.tasks_submitted);
  CHECK(st.bytes_stored == 3 * r.chunk_bytes);
  r.expect_clean();

  // Re-admitting an already stored chunk pushes nothing new to the adapter's
  // directory (duplicate skip), and still releases its locks.
  r.sm->l1().evict({keys[0]});
  r.put({keys[0]});
  r.quiesce();
  CHECK(r.l2->stored_key_count() == 3);
  r.expect_clean();
}

void test_store_budget() {
  g_label = "store-budget";
  RigOpts o;
  o.l2_latency_us = 20000;
  o.store_budget_bytes = 2;  // set below once chunk size is known
  Rig probe(o);
  const uint64_t cb = probe.chunk_bytes;
  probe.sm->shutdown();

  o.store_budget_bytes = 2 * cb;
  o.store_batch = 64;
  o.l1_chunks = 16;
  Rig r(o);
  std::vector<ObjectKey> keys;
  for (uint64_t i = 0; i < 8; ++i) keys.push_back(mk(100 + i));
  r.put(keys);
  r.quiesce();
  const auto st = r.sm->store().stats();
  CHECK(st.chunks_submitted == 8);
  CHECK(st.inflight_bytes_peak <= 2 * cb);
  CHECK(st.inflight_bytes_peak >= cb);
  CHECK(st.tasks_submitted >= 4);
  CHECK(r.l2->stored_key_count() == 8);
  CHECK(r.sm->store().inflight_bytes() == 0);
  r.expect_clean();
}

void test_store_group_by_shape() {
  g_label = "store-shape";
  Rig r;
  std::vector<ObjectKey> keys = {mk(1, "s", 1), mk(2, "s", 2), mk(3, "s", 1),
                                 mk(4, "s", 2)};
  r.put(keys);  // one finish_write => one listener batch
  r.quiesce();
  const auto st = r.sm->store().stats();
  CHECK(st.chunks_submitted == 4);
  CHECK(st.tasks_submitted == 2);  // grouped by (model_id, chunk_tokens)
  CHECK(r.l2->stored_key_count() == 4);
  r.expect_clean();
}

void test_store_failure() {
  g_label = "store-failure";
  Rig r;
  r.l2->fail_next_writes(1);
  std::vector<ObjectKey> keys = {mk(10), mk(11)};
  r.put(keys);
  r.quiesce();
  const auto st = r.sm->store().stats();
  CHECK(st.tasks_failed == 1);
  CHECK(r.l2->stored_key_count() == 0);
  // L1 keeps the data, locks are released, and the chunk is evictable again.
  CHECK(r.sm->l1().store_pending_count() == 0);
  CHECK(r.sm->l1().evictable_count() == 2);
  r.expect_clean();
}

void test_store_overlapping_batches() {
  g_label = "store-overlap";
  RigOpts o;
  o.l2_latency_us = 100000;
  Rig r(o);
  // A second admission while the first push is still in flight is queued and
  // pushed afterwards; nothing is lost or double-locked.
  r.put({mk(20)});
  CHECK(wait_until([&] { return r.sm->store().inflight_tasks() >= 1; }, 2000));
  r.put({mk(21), mk(22)});
  r.quiesce();
  CHECK(r.l2->stored_key_count() == 3);
  CHECK(r.sm->store().stats().tasks_submitted >= 2);
  r.expect_clean();
}

// ------------------------------------------------------------- prefetch ----

// Chunks stored in L2 only (evicted from L1).
std::vector<ObjectKey> l2_only(Rig& r, uint32_t chunks, uint32_t salt = 0) {
  const auto keys = r.sm->chunk_keys(prompt(chunks * 16, salt));
  CHECK(keys.size() == chunks);
  r.put(keys);
  r.quiesce();
  CHECK(r.sm->l1().evict(keys).size() == chunks);
  return keys;
}

void test_prefetch_l2_cold_lock() {
  g_label = "prefetch-l2-lock";
  Rig r;
  const auto P = prompt(48);
  const auto keys = l2_only(r, 3);
  CHECK(r.sm->l1().object_count() == 0);

  const auto id = r.sm->submit_prefetch(P, PrefetchLockMode::Lock);
  PrefetchResult res = r.sm->wait_prefetch(id);
  CHECK(!res.error && !res.timed_out);
  CHECK(res.requested_chunks == 3 && res.ready_chunks == 3);
  CHECK(res.l1_hit_chunks == 0 && res.l2_hit_chunks == 3);
  CHECK(res.views.size() == 3 && res.tickets.size() == 3 && res.keys == keys);
  for (size_t i = 0; i < 3; ++i) CHECK(r.all_bytes(res.views[i], pattern(i)));
  CHECK(r.sm->l1().read_lock_count() == 3);
  CHECK(r.sm->l1().evict(keys).empty());  // locked views can't be evicted
  CHECK(r.l2->wait_idle(5000) && r.l2->locked_key_count() == 0);
  CHECK(res.lookup_ns > 0 && res.load_ns > 0);
  // Loaded-from-L2 objects are not re-pushed.
  CHECK(r.sm->store().stats().enqueued == 3);
  r.sm->release(res);
  r.sm->release(res);  // double release is harmless
  CHECK(r.sm->l1().read_lock_count() == 0);
  r.expect_clean();

  const auto ps = r.sm->prefetch().stats();
  CHECK(ps.l2_hit_chunks == 3 && ps.lookup_tasks == 1 && ps.load_tasks == 1);
}

void test_prefetch_nolock_and_l1_hit() {
  g_label = "prefetch-nolock";
  Rig r;
  const auto P = prompt(32);
  const auto keys = l2_only(r, 2);

  // NoLock only warms L1.
  auto id = r.sm->submit_prefetch(P, PrefetchLockMode::NoLock);
  PrefetchResult res = r.sm->wait_prefetch(id);
  CHECK(res.ready_chunks == 2 && res.l2_hit_chunks == 2);
  CHECK(res.tickets.empty());
  CHECK(r.sm->l1().read_lock_count() == 0);
  CHECK(r.sm->l1().state_of(keys[0]) == L1State::Ready);
  r.expect_clean();

  // Now an L1 hit: no L2 lookup at all.
  const uint64_t lookups = r.l2->stats().lookup_tasks;
  id = r.sm->submit_prefetch(P, PrefetchLockMode::Lock);
  res = r.sm->wait_prefetch(id);
  CHECK(res.ready_chunks == 2 && res.l1_hit_chunks == 2 && res.l2_hit_chunks == 0);
  CHECK(r.l2->stats().lookup_tasks == lookups);
  for (size_t i = 0; i < 2; ++i) CHECK(r.all_bytes(res.views[i], pattern(i)));
  r.sm->release(res);
  r.expect_clean();
}

void test_prefetch_mixed_and_gap() {
  g_label = "prefetch-mixed";
  {
    Rig r;
    const auto P = prompt(64);
    const auto keys = l2_only(r, 4);
    // Chunks 0,1 back in L1; 2,3 still only in L2.
    auto id = r.sm->submit_prefetch(prompt(32), PrefetchLockMode::NoLock);
    CHECK(r.sm->wait_prefetch(id).ready_chunks == 2);
    id = r.sm->submit_prefetch(P, PrefetchLockMode::Lock);
    PrefetchResult res = r.sm->wait_prefetch(id);
    CHECK(res.ready_chunks == 4 && res.l1_hit_chunks == 2 && res.l2_hit_chunks == 2);
    for (size_t i = 0; i < 4; ++i) CHECK(r.all_bytes(res.views[i], pattern(i)));
    r.sm->release(res);
    r.expect_clean();
  }
  // Prefix gap: chunk 0 gone everywhere, chunks 1,2 present in L2 and L1.
  {
    Rig r;
    const auto P = prompt(48);
    const auto keys = l2_only(r, 3);
    // bring 1,2 back into L1 by loading them directly via adapter-independent put
    r.put({keys[1], keys[2]}, 1);  // L1-resident again (re-push is a dup skip)
    r.quiesce();
    CHECK(r.l2->delete_keys({keys[0]}) == 1);
    auto id = r.sm->submit_prefetch(P, PrefetchLockMode::Lock);
    PrefetchResult res = r.sm->wait_prefetch(id);
    CHECK(res.ready_chunks == 0 && res.tickets.empty());
    r.expect_clean();  // stray L1 read locks released
  }
  // Prefix gap with stray L2 hits: chunk 0 gone, 1,2 only in L2 (locked by
  // lookup, then unlocked by the plan).
  {
    Rig r;
    const auto P = prompt(48);
    const auto keys = l2_only(r, 3);
    CHECK(r.l2->delete_keys({keys[0]}) == 1);
    const uint64_t unlock0 = r.sm->prefetch().stats().l2_unlock_ops;
    auto id = r.sm->submit_prefetch(P, PrefetchLockMode::Lock);
    PrefetchResult res = r.sm->wait_prefetch(id);
    CHECK(res.ready_chunks == 0);
    r.expect_clean();
    CHECK(r.sm->prefetch().stats().l2_unlock_ops == unlock0 + 2);
    CHECK(r.sm->l1().object_count() == 0);
  }
}

void test_prefetch_load_failure_and_oom() {
  g_label = "prefetch-faults";
  {
    Rig r;
    const auto P = prompt(48);
    const auto keys = l2_only(r, 3);
    r.l2->fail_next_reads(1);
    auto id = r.sm->submit_prefetch(P, PrefetchLockMode::Lock);
    PrefetchResult res = r.sm->wait_prefetch(id);
    CHECK(res.ready_chunks == 0 && res.failed_chunks == 3);
    CHECK(r.sm->l1().object_count() == 0);  // half-written objects aborted
    r.expect_clean();
    id = r.sm->submit_prefetch(P, PrefetchLockMode::Lock);  // retry succeeds
    res = r.sm->wait_prefetch(id);
    CHECK(res.ready_chunks == 3 && res.failed_chunks == 0);
    r.sm->release(res);
    r.expect_clean();
  }
  // L1 full of locked objects => load truncates, never leaves a gap.
  {
    RigOpts o;
    o.l1_chunks = 4;
    Rig r(o);
    const auto P = prompt(64);
    const auto keys = l2_only(r, 4);
    std::vector<ObjectKey> other = {mk(900), mk(901), mk(902)};
    r.put(other);
    r.quiesce();
    auto held = r.sm->l1().reserve_read(other);  // pin 3 of 4 slots
    for (auto& g : held) CHECK(g.ok());
    auto id = r.sm->submit_prefetch(P, PrefetchLockMode::Lock);
    PrefetchResult res = r.sm->wait_prefetch(id);
    CHECK(res.ready_chunks == 1 && res.l2_hit_chunks == 1);
    CHECK(res.truncated_chunks == 3);
    CHECK(r.all_bytes(res.views[0], pattern(0)));
    CHECK(r.sm->prefetch().stats().oom_truncations >= 1);
    r.sm->release(res);
    std::vector<uint64_t> tk;
    for (auto& g : held) tk.push_back(g.ticket);
    r.sm->l1().finish_read(other, tk);
    r.expect_clean();
  }
}

void test_prefetch_concurrent() {
  g_label = "prefetch-concurrent";
  RigOpts o;
  o.l2_latency_us = 2000;
  Rig r(o);
  const auto P = prompt(64);
  const auto keys = l2_only(r, 4);

  std::atomic<int> bad{0};
  std::atomic<uint32_t> total_ready{0};
  auto worker = [&](int tid) {
    for (int it = 0; it < 15; ++it) {
      const auto mode = (tid + it) % 3 == 0 ? PrefetchLockMode::NoLock
                                            : PrefetchLockMode::Lock;
      const auto id = r.sm->submit_prefetch(P, mode);
      PrefetchResult res = r.sm->wait_prefetch(id);
      if (res.error || res.timed_out || res.ready_chunks > 4) ++bad;
      if (mode == PrefetchLockMode::Lock) {
        if (res.views.size() != res.ready_chunks) ++bad;
        for (size_t i = 0; i < res.views.size(); ++i) {
          if (!r.all_bytes(res.views[i], pattern(i))) ++bad;
        }
      }
      total_ready += res.ready_chunks;
      r.sm->release(res);
      if (it % 5 == 4) r.sm->l1().evict_lru(2);  // churn L1
    }
  };
  std::vector<std::thread> ts;
  for (int t = 0; t < 6; ++t) ts.emplace_back(worker, t);
  for (auto& t : ts) t.join();
  CHECK(bad.load() == 0);
  CHECK(total_ready.load() > 0);
  CHECK(wait_until([&] { return r.sm->prefetch().inflight() == 0; }));
  r.quiesce();
  r.expect_clean();
  // Everything is still servable.
  auto id = r.sm->submit_prefetch(P, PrefetchLockMode::Lock);
  PrefetchResult res = r.sm->wait_prefetch(id);
  CHECK(res.ready_chunks == 4);
  r.sm->release(res);
  r.expect_clean();
}

void test_prefetch_timeout() {
  g_label = "prefetch-timeout";
  RigOpts o;
  o.l2_latency_us = 400000;
  o.prefetch_timeout_ms = 60;
  Rig r(o);
  const auto P = prompt(32);
  const auto keys = l2_only(r, 2);

  const auto t0 = std::chrono::steady_clock::now();
  auto id = r.sm->submit_prefetch(P, PrefetchLockMode::Lock);
  PrefetchResult res = r.sm->wait_prefetch(id);
  const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now() - t0)
                      .count();
  CHECK(res.timed_out && res.ready_chunks == 0 && res.tickets.empty());
  CHECK(ms < 350);  // answered at the timeout, not when L2 finally replies
  // The abandoned request keeps its resources until L2 answers, then cleans up.
  CHECK(wait_until([&] { return r.sm->prefetch().inflight() == 0; }, 8000));
  r.expect_clean();
  CHECK(r.sm->prefetch().stats().timeouts >= 1);
}

// ------------------------------------------------------------- eviction ----

void test_eviction_l1_watermark() {
  g_label = "evict-l1";
  RigOpts o;
  o.l1_chunks = 10;
  o.eviction.l1_high = 0.9;
  o.eviction.l1_low = 0.5;
  Rig r(o);
  const auto P = prompt(160);
  const auto keys = r.sm->chunk_keys(P);
  CHECK(keys.size() == 10);
  r.put(keys);
  r.quiesce();
  CHECK(r.sm->l1().used_fraction() == 1.0);

  r.sm->eviction().tick();
  CHECK(r.sm->l1().used_chunks() == 5);
  const auto es = r.sm->eviction().stats();
  CHECK(es.l1_evicted == 5);
  // Oldest chunks went first; the newest survive.
  for (size_t i = 0; i < 5; ++i) CHECK(r.sm->l1().state_of(keys[i]) == L1State::None);
  for (size_t i = 5; i < 10; ++i) CHECK(r.sm->l1().state_of(keys[i]) == L1State::Ready);

  // Evicted-from-L1 chunks are still served from L2 (prefix of 5 is gone from
  // L1, but L2 has the whole thing).
  auto id = r.sm->submit_prefetch(P, PrefetchLockMode::Lock);
  PrefetchResult res = r.sm->wait_prefetch(id);
  CHECK(res.ready_chunks == 10 && res.l2_hit_chunks == 5 && res.l1_hit_chunks == 5);
  for (size_t i = 0; i < 10; ++i) CHECK(r.all_bytes(res.views[i], pattern(i)));
  r.sm->release(res);
  r.expect_clean();

  // Synchronous OOM fallback frees the requested headroom.
  const size_t freed = r.sm->eviction().evict_l1_now(8);
  CHECK(freed >= 1);
  CHECK(r.sm->l1().capacity_chunks() - r.sm->l1().used_chunks() >= 8);
  CHECK(r.sm->eviction().stats().l1_oom_evictions >= 1);
}

void test_eviction_l1_background() {
  g_label = "evict-l1-thread";
  RigOpts o;
  o.l1_chunks = 8;
  o.eviction_thread = true;
  o.eviction.interval_ms = 10;
  o.eviction.l1_high = 0.75;
  o.eviction.l1_low = 0.5;
  Rig r(o);
  std::vector<ObjectKey> keys;
  for (uint64_t i = 0; i < 8; ++i) keys.push_back(mk(300 + i));
  r.put(keys);
  CHECK(wait_until([&] { return r.sm->l1().used_chunks() <= 4; }, 5000));
  r.quiesce();
  CHECK(r.l2->stored_key_count() == 8);  // nothing lost: all pushed before/after
  r.expect_clean();
}

void test_eviction_l2() {
  g_label = "evict-l2";
  RigOpts o;
  o.l1_chunks = 32;
  o.l2_slots = 10;
  o.eviction.l2_high = 0.9;
  o.eviction.l2_low = 0.5;
  o.eviction.l2_batch = 3;
  Rig r(o);
  std::vector<ObjectKey> keys;
  for (uint64_t i = 0; i < 10; ++i) keys.push_back(mk(400 + i));
  r.put(keys);
  r.quiesce();
  CHECK(r.l2->stored_key_count() == 10);

  // Pin the oldest key with an L2 lock (as a running prefetch would).
  const L2TaskId lk = r.l2->submit_lookup_and_lock_task({keys[0]});
  KeyBitmap bm;
  CHECK(wait_until([&] { return r.l2->query_lookup_and_lock_result(lk, &bm); }));
  CHECK(bm.test(0));

  r.sm->eviction().tick();
  CHECK(r.l2->stored_key_count() <= 5 + 1);  // low watermark (+ the locked key)
  CHECK(r.l2->stored_key_count() >= 5);
  CHECK(r.l2->locked_key_count() == 1);
  // Locked key survived; next-oldest were deleted first.
  KeyBitmap probe;
  const L2TaskId q = r.l2->submit_lookup_and_lock_task(keys);
  CHECK(wait_until([&] { return r.l2->query_lookup_and_lock_result(q, &probe); }));
  CHECK(probe.test(0));
  CHECK(!probe.test(1));
  CHECK(probe.test(9));
  std::vector<ObjectKey> found;
  for (size_t i = 0; i < keys.size(); ++i) {
    if (probe.test(i)) found.push_back(keys[i]);
  }
  r.l2->submit_unlock(found);
  r.l2->submit_unlock({keys[0]});
  CHECK(r.sm->eviction().stats().l2_deleted >= 4);
  r.expect_clean();
}

void test_eviction_salt_quota() {
  g_label = "evict-quota";
  RigOpts o;
  o.l1_chunks = 32;
  o.l2_slots = 64;
  Rig probe(o);
  const uint64_t cb = probe.chunk_bytes;
  probe.sm->shutdown();

  o.eviction.l2_salt_quota_bytes["tenant-a"] = 2 * cb;
  Rig r(o);
  std::vector<ObjectKey> a, b;
  for (uint64_t i = 0; i < 4; ++i) a.push_back(mk(500 + i, "tenant-a"));
  for (uint64_t i = 0; i < 3; ++i) b.push_back(mk(600 + i, "tenant-b"));
  r.put(a);
  r.put(b);
  r.quiesce();
  CHECK(r.l2->stored_key_count() == 7);
  r.sm->eviction().tick();
  CHECK(r.l2->stored_key_count() == 5);  // tenant-a trimmed to its quota
  KeyBitmap bm;
  std::vector<ObjectKey> all = a;
  all.insert(all.end(), b.begin(), b.end());
  const L2TaskId q = r.l2->submit_lookup_and_lock_task(all);
  CHECK(wait_until([&] { return r.l2->query_lookup_and_lock_result(q, &bm); }));
  CHECK(!bm.test(0) && !bm.test(1) && bm.test(2) && bm.test(3));  // oldest of a
  CHECK(bm.test(4) && bm.test(5) && bm.test(6));                   // b untouched
  std::vector<ObjectKey> found;
  for (size_t i = 0; i < all.size(); ++i) {
    if (bm.test(i)) found.push_back(all[i]);
  }
  r.l2->submit_unlock(found);
  CHECK(r.sm->eviction().stats().l2_quota_deleted == 2);
  r.expect_clean();
}

// ------------------------------------------------------------- shutdown ----

void test_shutdown_with_inflight() {
  g_label = "shutdown";
  RigOpts o;
  o.l2_latency_us = 80000;
  Rig r(o);
  std::vector<ObjectKey> keys;
  for (uint64_t i = 0; i < 5; ++i) keys.push_back(mk(700 + i));
  r.put(keys);
  const auto P = prompt(16);
  r.sm->submit_prefetch(P, PrefetchLockMode::NoLock);  // in flight, never waited
  const auto t0 = std::chrono::steady_clock::now();
  r.sm->shutdown();
  const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now() - t0)
                      .count();
  CHECK(ms < 8000);
  CHECK(r.l2->stored_key_count() == 5);  // flushed before closing
  r.sm->shutdown();                      // idempotent
}

void test_destroy_without_shutdown() {
  g_label = "destroy";
  RigOpts o;
  o.l2_latency_us = 30000;
  o.eviction_thread = true;
  auto rig = std::make_unique<Rig>(o);
  std::vector<ObjectKey> keys = {mk(800), mk(801)};
  rig->put(keys);
  rig.reset();  // destructor must drain/close without deadlock or UAF
  CHECK(true);
}

}  // namespace

int main() {
  test_store_async();
  test_store_budget();
  test_store_group_by_shape();
  test_store_failure();
  test_store_overlapping_batches();
  test_prefetch_l2_cold_lock();
  test_prefetch_nolock_and_l1_hit();
  test_prefetch_mixed_and_gap();
  test_prefetch_load_failure_and_oom();
  test_prefetch_concurrent();
  test_prefetch_timeout();
  test_eviction_l1_watermark();
  test_eviction_l1_background();
  test_eviction_l2();
  test_eviction_salt_quota();
  test_shutdown_with_inflight();
  test_destroy_without_shutdown();
  if (failures) {
    std::cerr << failures << " failure(s)\n";
    return 1;
  }
  std::cout << "test_tiering_controllers OK\n";
  return 0;
}
