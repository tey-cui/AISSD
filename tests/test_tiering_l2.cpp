// Contract tests for the LMCache-style L2 adapter slice.
// The same contract runs against: Mock (memory), LocalSlab, and iodirectd
// (in-process server over Unix socket / TCP on Windows).

#include "iodirect/engine/tiering/mock_l2_adapter.hpp"
#include "iodirect/engine/tiering/slab_l2_adapters.hpp"
#include "iodirect/store.hpp"
#include "slab_store.hpp"
#include "test_server_harness.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <functional>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace iodirect::engine::tiering;

namespace {

int failures = 0;

#define CHECK(cond)                                                       \
  do {                                                                    \
    if (!(cond)) {                                                        \
      std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ << " " << #cond \
                << " [" << g_label << "]\n";                              \
      ++failures;                                                         \
    }                                                                     \
  } while (0)

std::string g_label;

constexpr uint64_t kSlot = 256;
constexpr int64_t kWaitMs = 5000;

ObjectKey key(uint64_t h, const char* salt = "salt-a") {
  ObjectKey k;
  k.hash = h;
  k.chunk_tokens = 32;
  k.model_id = 1;
  k.cache_salt = salt;
  return k;
}

std::vector<uint8_t> blob(uint8_t seed, uint64_t n = kSlot) {
  std::vector<uint8_t> v(n);
  for (uint64_t i = 0; i < n; ++i) v[i] = static_cast<uint8_t>(seed + i * 7);
  return v;
}

L2StoreResult store_sync(L2Adapter& a, const std::vector<ObjectKey>& keys,
                         std::vector<std::vector<uint8_t>>& bufs,
                         bool* found = nullptr) {
  std::vector<MemoryView> views;
  for (auto& b : bufs) views.push_back({b.data(), b.size()});
  const L2TaskId id = a.submit_store_task(keys, views);
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(kWaitMs);
  while (std::chrono::steady_clock::now() < deadline) {
    a.store_notify().wait(100);
    a.store_notify().consume();
    for (auto& kv : a.pop_completed_store_tasks()) {
      if (kv.first == id) {
        if (found) *found = true;
        return kv.second;
      }
    }
  }
  if (found) *found = false;
  return {};
}

KeyBitmap lookup_sync(L2Adapter& a, const std::vector<ObjectKey>& keys) {
  const L2TaskId id = a.submit_lookup_and_lock_task(keys);
  KeyBitmap bm;
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(kWaitMs);
  while (std::chrono::steady_clock::now() < deadline) {
    a.lookup_notify().wait(100);
    a.lookup_notify().consume();
    if (a.query_lookup_and_lock_result(id, &bm)) return bm;
  }
  return KeyBitmap();
}

KeyBitmap load_sync(L2Adapter& a, const std::vector<ObjectKey>& keys,
                    std::vector<std::vector<uint8_t>>& bufs) {
  std::vector<MemoryView> views;
  for (auto& b : bufs) views.push_back({b.data(), b.size()});
  const L2TaskId id = a.submit_load_task(keys, views);
  KeyBitmap bm;
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(kWaitMs);
  while (std::chrono::steady_clock::now() < deadline) {
    a.load_notify().wait(100);
    a.load_notify().consume();
    if (a.query_load_result(id, &bm)) return bm;
  }
  return KeyBitmap();
}

struct CountingListener : L2AdapterListener {
  std::atomic<uint64_t> stored_keys{0}, stored_bytes{0}, accessed{0},
      deleted_keys{0}, deleted_bytes{0};
  void on_keys_stored(const std::vector<ObjectKey>& k, uint64_t b) override {
    stored_keys += k.size();
    stored_bytes += b;
  }
  void on_keys_accessed(const std::vector<ObjectKey>& k) override {
    accessed += k.size();
  }
  void on_keys_deleted(const std::vector<ObjectKey>& k, uint64_t b) override {
    deleted_keys += k.size();
    deleted_bytes += b;
  }
};

using Factory =
    std::function<std::unique_ptr<SlotL2Adapter>(const SlotL2Config&)>;

SlotL2Config cfg(uint64_t slots) {
  SlotL2Config c;
  c.slot_bytes = kSlot;
  c.capacity_slots = slots;
  return c;
}

void contract(const std::string& label, const Factory& make) {
  g_label = label;

  // Distinct notifiers.
  {
    auto a = make(cfg(8));
    auto b = make(cfg(8));
    const uint64_t k[] = {a->store_notify().wait_key(),
                          a->lookup_notify().wait_key(),
                          a->load_notify().wait_key(),
                          b->store_notify().wait_key(),
                          b->lookup_notify().wait_key(),
                          b->load_notify().wait_key()};
    for (int i = 0; i < 6; ++i)
      for (int j = i + 1; j < 6; ++j) CHECK(k[i] != k[j]);
  }

  // store -> lookup_and_lock -> load -> unlock, one-shot queries.
  {
    auto a = make(cfg(8));
    CountingListener lis;
    a->register_listener(&lis);
    std::vector<ObjectKey> keys = {key(1), key(2), key(3)};
    std::vector<std::vector<uint8_t>> src = {blob(10), blob(20), blob(30)};
    bool done = false;
    const auto r = store_sync(*a, keys, src, &done);
    CHECK(done && r.ok && r.bytes_transferred == 3 * kSlot);
    CHECK(a->stored_key_count() == 3);
    const auto u = a->get_usage();
    CHECK(u.total_bytes_used == 3 * kSlot);
    CHECK(u.total_capacity_bytes == 8 * kSlot);
    CHECK(u.bytes_by_cache_salt.size() == 1 &&
          u.bytes_by_cache_salt[0].first == "salt-a" &&
          u.bytes_by_cache_salt[0].second == 3 * kSlot);
    CHECK(lis.stored_keys == 3 && lis.stored_bytes == 3 * kSlot);

    // Same key in different salt / chunk_tokens is a different object.
    CHECK(!a->contains(key(1, "salt-b")));
    ObjectKey other = key(1);
    other.chunk_tokens = 64;
    CHECK(!a->contains(other));

    std::vector<ObjectKey> q = {key(1), key(2), key(99), key(3)};
    const L2TaskId lid = a->submit_lookup_and_lock_task(q);
    KeyBitmap bm;
    bool got = false;
    for (int i = 0; i < 100 && !got; ++i) {
      a->lookup_notify().wait(100);
      a->lookup_notify().consume();
      got = a->query_lookup_and_lock_result(lid, &bm);
    }
    CHECK(got);
    CHECK(bm.size() == 4 && bm.test(0) && bm.test(1) && !bm.test(2) && bm.test(3));
    CHECK(bm.count() == 3 && bm.prefix_run() == 2);
    KeyBitmap again;
    CHECK(!a->query_lookup_and_lock_result(lid, &again));  // one-shot
    CHECK(a->locked_key_count() == 3);

    // Locked keys survive delete_keys.
    CHECK(a->delete_keys({key(1)}) == 0);
    CHECK(a->contains(key(1)));

    std::vector<ObjectKey> lk = {key(1), key(2), key(3)};
    std::vector<std::vector<uint8_t>> dst(3, std::vector<uint8_t>(kSlot, 0));
    const KeyBitmap lb = load_sync(*a, lk, dst);
    CHECK(lb.count() == 3);
    CHECK(dst[0] == src[0] && dst[1] == src[1] && dst[2] == src[2]);
    CHECK(lis.accessed == 3);

    a->submit_unlock(lk);
    CHECK(a->wait_idle(kWaitMs));
    CHECK(a->locked_key_count() == 0);
    CHECK(a->delete_keys({key(1)}) == 1);
    CHECK(a->stored_key_count() == 2);
    CHECK(a->get_usage().total_bytes_used == 2 * kSlot);
    CHECK(lis.deleted_keys == 1 && lis.deleted_bytes == kSlot);
  }

  // Duplicate stores: ok, zero bytes, no double accounting.
  {
    auto a = make(cfg(8));
    std::vector<std::vector<uint8_t>> src = {blob(1), blob(2)};
    auto r1 = store_sync(*a, {key(1), key(2)}, src);
    CHECK(r1.ok && r1.bytes_transferred == 2 * kSlot);
    std::vector<std::vector<uint8_t>> src2 = {blob(9), blob(2)};
    auto r2 = store_sync(*a, {key(1), key(2)}, src2);
    CHECK(r2.ok && r2.bytes_transferred == 0);
    CHECK(a->stats().duplicate_skips == 2);
    CHECK(a->get_usage().total_bytes_used == 2 * kSlot);
    // Original payload preserved (first writer wins).
    std::vector<std::vector<uint8_t>> d(1, std::vector<uint8_t>(kSlot));
    CHECK(load_sync(*a, {key(1)}, d).test(0));
    CHECK(d[0] == src[0]);
    // Same key twice in one batch stores once.
    std::vector<std::vector<uint8_t>> src3 = {blob(5), blob(6)};
    auto r3 = store_sync(*a, {key(7), key(7)}, src3);
    CHECK(r3.ok && r3.bytes_transferred == kSlot);
  }

  // Unlock semantics: unknown keys ignored; refcounted; never underflows.
  {
    auto a = make(cfg(4));
    std::vector<std::vector<uint8_t>> src = {blob(1)};
    store_sync(*a, {key(1)}, src);
    a->submit_unlock({key(1), key(404)});
    CHECK(a->wait_idle(kWaitMs));
    CHECK(a->locked_key_count() == 0);
    CHECK(lookup_sync(*a, {key(1)}).test(0));
    CHECK(lookup_sync(*a, {key(1)}).test(0));
    a->submit_unlock({key(1)});
    CHECK(a->wait_idle(kWaitMs));
    CHECK(a->locked_key_count() == 1);  // one ref still held
    CHECK(a->delete_keys({key(1)}) == 0);
    a->submit_unlock({key(1)});
    a->submit_unlock({key(1)});  // extra unlock is harmless
    CHECK(a->wait_idle(kWaitMs));
    CHECK(a->locked_key_count() == 0);
    CHECK(a->delete_keys({key(1)}) == 1);
  }

  // Ordering: unlock queued right behind a lookup nets to zero.
  {
    auto a = make(cfg(4));
    std::vector<std::vector<uint8_t>> src = {blob(1)};
    store_sync(*a, {key(1)}, src);
    const L2TaskId lid = a->submit_lookup_and_lock_task({key(1)});
    a->submit_unlock({key(1)});
    CHECK(a->wait_idle(kWaitMs));
    KeyBitmap bm;
    CHECK(a->query_lookup_and_lock_result(lid, &bm) && bm.test(0));
    CHECK(a->locked_key_count() == 0);
  }

  // Fine-grained load bitmap: missing key and wrong-size buffer.
  {
    auto a = make(cfg(4));
    std::vector<std::vector<uint8_t>> src = {blob(1), blob(2)};
    store_sync(*a, {key(1), key(2)}, src);
    std::vector<uint8_t> small(kSlot / 2, 0xAA);
    std::vector<uint8_t> ok_buf(kSlot, 0), miss_buf(kSlot, 0xBB);
    std::vector<MemoryView> views = {{ok_buf.data(), ok_buf.size()},
                                     {miss_buf.data(), miss_buf.size()},
                                     {small.data(), small.size()}};
    const L2TaskId id = a->submit_load_task({key(1), key(55), key(2)}, views);
    KeyBitmap bm;
    bool got = false;
    for (int i = 0; i < 100 && !got; ++i) {
      a->load_notify().wait(100);
      a->load_notify().consume();
      got = a->query_load_result(id, &bm);
    }
    CHECK(got && bm.test(0) && !bm.test(1) && !bm.test(2));
    CHECK(ok_buf == src[0]);
    CHECK(miss_buf[0] == 0xBB);   // untouched
    CHECK(small[0] == 0xAA);      // untouched
    CHECK(!a->query_load_result(id, &bm));
  }

  // Capacity: skip beyond capacity, report real bytes; delete frees a slot.
  {
    auto a = make(cfg(2));
    std::vector<std::vector<uint8_t>> src = {blob(1), blob(2), blob(3)};
    auto r = store_sync(*a, {key(1), key(2), key(3)}, src);
    CHECK(r.ok && r.bytes_transferred == 2 * kSlot);
    CHECK(a->stats().capacity_skips == 1);
    CHECK(a->contains(key(1)) && a->contains(key(2)) && !a->contains(key(3)));
    CHECK(a->get_usage().usage_fraction() == 1.0);
    CHECK(a->delete_keys({key(1)}) == 1);
    std::vector<std::vector<uint8_t>> s3 = {blob(3)};
    auto r3 = store_sync(*a, {key(3)}, s3);
    CHECK(r3.ok && r3.bytes_transferred == kSlot);
    std::vector<std::vector<uint8_t>> d(1, std::vector<uint8_t>(kSlot));
    CHECK(load_sync(*a, {key(3)}, d).test(0) && d[0] == s3[0]);
  }

  // Wrong object size: whole task fails, nothing stored.
  {
    auto a = make(cfg(4));
    std::vector<std::vector<uint8_t>> src = {blob(1), blob(2, kSlot / 2)};
    auto r = store_sync(*a, {key(1), key(2)}, src);
    CHECK(!r.ok && r.bytes_transferred == 0);
    CHECK(a->stored_key_count() == 0);
    CHECK(a->stats().store_failed == 1);
  }

  // Multi-salt accounting.
  {
    auto a = make(cfg(8));
    std::vector<std::vector<uint8_t>> src = {blob(1), blob(2), blob(3)};
    store_sync(*a, {key(1, "a"), key(2, "b"), key(3, "b")}, src);
    const auto u = a->get_usage();
    CHECK(u.bytes_by_cache_salt.size() == 2);
    CHECK(u.bytes_by_cache_salt[0].first == "a" &&
          u.bytes_by_cache_salt[0].second == kSlot);
    CHECK(u.bytes_by_cache_salt[1].first == "b" &&
          u.bytes_by_cache_salt[1].second == 2 * kSlot);
    a->delete_keys({key(2, "b"), key(3, "b")});
    CHECK(a->get_usage().bytes_by_cache_salt.size() == 1);
  }

  // Concurrency: disjoint keys from several threads, interleaved ops.
  {
    auto a = make(cfg(64));
    constexpr int kThreads = 4;
    constexpr int kIters = 8;
    std::atomic<int> bad{0};
    std::vector<std::vector<uint8_t>> payloads;
    for (int t = 0; t < kThreads; ++t)
      for (int i = 0; i < kIters; ++i)
        payloads.push_back(blob(static_cast<uint8_t>(1000 + t * 100 + i)));
    std::vector<std::thread> ts;
    for (int t = 0; t < kThreads; ++t) {
      ts.emplace_back([&, t] {
        for (int i = 0; i < kIters; ++i) {
          const uint64_t h = 1000 + t * 100 + i;
          auto& p = payloads[static_cast<size_t>(t * kIters + i)];
          a->submit_store_task({key(h)}, {{p.data(), p.size()}});
        }
      });
    }
    for (auto& th : ts) th.join();
    CHECK(a->wait_idle(kWaitMs));
    a->pop_completed_store_tasks();
    CHECK(a->stored_key_count() == kThreads * kIters);

    ts.clear();
    for (int t = 0; t < kThreads; ++t) {
      ts.emplace_back([&, t] {
        for (int i = 0; i < kIters; ++i) {
          const uint64_t h = 1000 + t * 100 + i;
          const L2TaskId lid = a->submit_lookup_and_lock_task({key(h)});
          std::vector<uint8_t> dst(kSlot, 0);
          const L2TaskId ld = a->submit_load_task({key(h)}, {{dst.data(), dst.size()}});
          a->submit_unlock({key(h)});
          KeyBitmap lb, bm;
          bool g1 = false, g2 = false;
          for (int s = 0; s < 2000 && !(g1 && g2); ++s) {
            if (!g1) g1 = a->query_lookup_and_lock_result(lid, &lb);
            if (!g2) g2 = a->query_load_result(ld, &bm);
            if (!(g1 && g2)) std::this_thread::sleep_for(std::chrono::milliseconds(1));
          }
          if (!(g1 && g2 && lb.test(0) && bm.test(0) &&
                dst == blob(static_cast<uint8_t>(h)))) {
            ++bad;
          }
        }
      });
    }
    for (auto& th : ts) th.join();
    CHECK(bad.load() == 0);
    CHECK(a->wait_idle(kWaitMs));
    CHECK(a->locked_key_count() == 0);
  }

  // close(): submit afterwards throws; double close is safe.
  {
    auto a = make(cfg(2));
    a->close();
    a->close();
    bool threw = false;
    try {
      a->submit_lookup_and_lock_task({key(1)});
    } catch (const std::exception&) {
      threw = true;
    }
    CHECK(threw);
  }
}

void test_types() {
  g_label = "types";
  KeyBitmap bm(5);
  bm.set(0);
  bm.set(1);
  bm.set(3);
  CHECK(bm.prefix_run() == 2 && bm.count() == 3 && !bm.test(99));

  ObjectKey a = key(5), b = key(5);
  CHECK(a == b);
  b.cache_salt = "other";
  CHECK(a != b);
  b = a;
  b.model_id = 2;
  CHECK(a != b);
  CHECK(ObjectKeyHash()(a) == ObjectKeyHash()(key(5)));

  const uint64_t s = prefix_hash_seed(1);
  const uint64_t h1 = prefix_hash_extend(prefix_hash_extend(s, 1), 2);
  const uint64_t h2 = prefix_hash_extend(prefix_hash_extend(s, 2), 1);
  CHECK(h1 != h2);  // order sensitive => prefix semantics
  CHECK(prefix_hash_seed(1) != prefix_hash_seed(2));

  CondNotifier n;
  CHECK(!n.wait(1));
  n.notify();
  n.notify();
  CHECK(n.wait(0));
  CHECK(n.consume() == 2);
  CHECK(n.consume() == 0);
}

void test_mock_specific() {
  g_label = "mock-specific";
  // Fault injection: failed write => task not ok, key invisible, slot reusable.
  {
    MockL2Adapter a(cfg(2));
    a.fail_next_writes(1);
    std::vector<std::vector<uint8_t>> src = {blob(1), blob(2)};
    auto r = store_sync(a, {key(1), key(2)}, src);
    CHECK(!r.ok && r.bytes_transferred == 0);
    CHECK(a.stored_key_count() == 0);
    CHECK(!lookup_sync(a, {key(1)}).test(0));
    auto r2 = store_sync(a, {key(1), key(2)}, src);
    CHECK(r2.ok && r2.bytes_transferred == 2 * kSlot);  // slots were returned
  }
  // Fault injection: failed read => bitmap clear, lock still released later.
  {
    MockL2Adapter a(cfg(2));
    std::vector<std::vector<uint8_t>> src = {blob(1)};
    store_sync(a, {key(1)}, src);
    CHECK(lookup_sync(a, {key(1)}).test(0));
    a.fail_next_reads(1);
    std::vector<std::vector<uint8_t>> d(1, std::vector<uint8_t>(kSlot));
    CHECK(load_sync(a, {key(1)}, d).count() == 0);
    a.submit_unlock({key(1)});
    CHECK(a.wait_idle(kWaitMs));
    CHECK(a.locked_key_count() == 0);
    CHECK(load_sync(a, {key(1)}, d).test(0));
  }
  // Simulated bandwidth delays completion (sleep only lengthens => no flake).
  {
    SlotL2Config c = cfg(4);
    c.sim_bandwidth_bytes_per_s = 4096.0;  // 256B*2 => ~125 ms
    MockL2Adapter a(c);
    std::vector<std::vector<uint8_t>> src = {blob(1), blob(2)};
    const auto t0 = std::chrono::steady_clock::now();
    auto r = store_sync(a, {key(1), key(2)}, src);
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - t0)
                        .count();
    CHECK(r.ok && ms >= 100);
  }
  // Memory tags.
  {
    MockL2Adapter a(cfg(1));
    CHECK(a.get_memory_tags().segment == MemorySegment::Dram);
    CHECK(a.get_memory_tags().residency == MemoryResidency::Local);
  }
}

}  // namespace

int main() {
  test_types();

  contract("mock", [](const SlotL2Config& c) {
    return std::unique_ptr<SlotL2Adapter>(new MockL2Adapter(c));
  });
  test_mock_specific();

  contract("local_slab", [](const SlotL2Config& c) {
    return std::unique_ptr<SlotL2Adapter>(new LocalSlabL2Adapter(c));
  });

  try {
    iodirect::test::ServerHarness server(19702);
    iodirect::Store store = server.connect();
    contract("iodirectd", [&](const SlotL2Config& c) {
      return std::unique_ptr<SlotL2Adapter>(new IodirectStoreL2Adapter(store, c));
    });
    g_label = "iodirectd-specific";
    {
      IodirectStoreL2Adapter a(store, cfg(4));
      CHECK(a.get_memory_tags().segment == MemorySegment::Storage);
      CHECK(a.get_memory_tags().residency == MemoryResidency::Remote);
      CHECK(server.server_used_bytes() >= 4 * kSlot);
    }
    // Adapter destruction frees its slab on the server.
    CHECK(server.server_used_bytes() == 0);

    // > kMaxBatchOps objects in one task are split across RPCs.
    {
      constexpr int kN = 150;
      IodirectStoreL2Adapter a(store, cfg(kN));
      std::vector<ObjectKey> keys;
      std::vector<std::vector<uint8_t>> src;
      for (int i = 0; i < kN; ++i) {
        keys.push_back(key(5000 + i));
        src.push_back(blob(static_cast<uint8_t>(i)));
      }
      auto r = store_sync(a, keys, src);
      CHECK(r.ok && r.bytes_transferred == kN * kSlot);
      std::vector<std::vector<uint8_t>> dst(kN, std::vector<uint8_t>(kSlot));
      const KeyBitmap bm = load_sync(a, keys, dst);
      CHECK(bm.count() == kN);
      CHECK(dst == src);
    }
  } catch (const std::exception& e) {
    std::cerr << "exception: " << e.what() << "\n";
    ++failures;
  }

  if (failures) {
    std::cerr << failures << " failure(s)\n";
    return 1;
  }
  std::cout << "test_tiering_l2 OK\n";
  return 0;
}
