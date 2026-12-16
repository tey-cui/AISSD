// L1Manager state machine / TTL tickets / LRU eviction and the portable
// WaitSet (poll analogue) used by the async controllers.

#include "iodirect/engine/tiering/l1_manager.hpp"
#include "iodirect/engine/tiering/notify.hpp"

#include <atomic>
#include <chrono>
#include <cstring>
#include <iostream>
#include <thread>
#include <vector>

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

constexpr uint64_t kChunk = 64;

ObjectKey key(uint64_t h) {
  ObjectKey k;
  k.hash = h;
  k.chunk_tokens = 16;
  k.model_id = 1;
  k.cache_salt = "s";
  return k;
}

struct Fixture {
  std::atomic<uint64_t> clk{1000};
  L1Config cfg;
  std::unique_ptr<L1Manager> l1;
  explicit Fixture(uint64_t cap, int64_t wttl = 100, int64_t rttl = 100) {
    cfg.chunk_bytes = kChunk;
    cfg.capacity_chunks = cap;
    cfg.write_lock_ttl_ms = wttl;
    cfg.read_lock_ttl_ms = rttl;
    cfg.now_ms = [this] { return clk.load(); };
    l1.reset(new L1Manager(cfg));
  }
  // write + finish one object
  void put(uint64_t h, uint8_t fill = 0) {
    auto g = l1->reserve_write({key(h)});
    CHECK(g[0].ok());
    std::memset(g[0].view.data, fill, kChunk);
    CHECK(l1->finish_write({key(h)}, {g[0].ticket})[0] == L1Status::Ok);
  }
};

struct CountingListener : L1WriteListener {
  std::vector<ObjectKey> seen;
  void on_write_finished(const std::vector<ObjectKey>& k) override {
    seen.insert(seen.end(), k.begin(), k.end());
  }
};

void test_lifecycle() {
  g_label = "lifecycle";
  Fixture f(4);
  auto& l1 = *f.l1;
  CountingListener lis;
  l1.add_write_listener(&lis);

  CHECK(l1.state_of(key(1)) == L1State::None);
  auto w = l1.reserve_write({key(1)});
  CHECK(w[0].ok() && w[0].view.nbytes == kChunk && w[0].view.data);
  CHECK(l1.state_of(key(1)) == L1State::WriteLocked);
  CHECK(l1.reserve_write({key(1)})[0].status == L1Status::AlreadyExists);
  CHECK(l1.reserve_read({key(1)})[0].status == L1Status::NotReady);
  CHECK(l1.reserve_read({key(99)})[0].status == L1Status::NotFound);
  std::memset(w[0].view.data, 0xAB, kChunk);

  // Wrong ticket cannot finish a write.
  CHECK(l1.finish_write({key(1)}, {w[0].ticket + 12345})[0] == L1Status::Stale);
  CHECK(lis.seen.empty());
  CHECK(l1.finish_write({key(1)}, {w[0].ticket})[0] == L1Status::Ok);
  CHECK(l1.state_of(key(1)) == L1State::Ready);
  CHECK(lis.seen.size() == 1 && lis.seen[0] == key(1));
  CHECK(l1.finish_write({key(1)}, {w[0].ticket})[0] == L1Status::Stale);

  auto r1 = l1.reserve_read({key(1)});
  auto r2 = l1.reserve_read({key(1)});
  CHECK(r1[0].ok() && r2[0].ok() && r1[0].ticket != r2[0].ticket);
  CHECK(r1[0].view.data == w[0].view.data);  // same slot, stable view
  CHECK(static_cast<uint8_t*>(r1[0].view.data)[5] == 0xAB);
  CHECK(l1.state_of(key(1)) == L1State::ReadLocked);
  CHECK(l1.read_lock_count() == 2);
  CHECK(l1.finish_read({key(1)}, {r1[0].ticket})[0] == L1Status::Ok);
  CHECK(l1.state_of(key(1)) == L1State::ReadLocked);
  CHECK(l1.finish_read({key(1)}, {r1[0].ticket})[0] == L1Status::Stale);  // double
  CHECK(l1.state_of(key(1)) == L1State::ReadLocked);  // r2 unaffected
  CHECK(l1.finish_read({key(1)}, {r2[0].ticket})[0] == L1Status::Ok);
  CHECK(l1.state_of(key(1)) == L1State::Ready);

  // abort_write frees the slot, stale abort is rejected.
  auto w2 = l1.reserve_write({key(2)});
  CHECK(l1.abort_write(key(2), w2[0].ticket + 1) == L1Status::Stale);
  CHECK(l1.abort_write(key(2), w2[0].ticket) == L1Status::Ok);
  CHECK(l1.state_of(key(2)) == L1State::None && l1.used_chunks() == 1);
  CHECK(lis.seen.size() == 1);  // abort never notifies

  // finish_write_and_read => read-locked atomically; listener fires once.
  auto w3 = l1.reserve_write({key(3)});
  auto g3 = l1.finish_write_and_read(key(3), w3[0].ticket);
  CHECK(g3.ok() && l1.state_of(key(3)) == L1State::ReadLocked);
  CHECK(lis.seen.size() == 2);
  CHECK(l1.evict({key(3)}).empty());  // read-locked
  CHECK(l1.finish_read({key(3)}, {g3.ticket})[0] == L1Status::Ok);
  CHECK(l1.evict({key(3)}).size() == 1);

  // Write-locked objects are not evictable.
  auto w4 = l1.reserve_write({key(4)});
  CHECK(l1.evict({key(4)}).empty());
  l1.abort_write(key(4), w4[0].ticket);
}

void test_capacity_and_lru() {
  g_label = "capacity+lru";
  Fixture f(3);
  auto& l1 = *f.l1;
  f.put(1);
  f.put(2);
  f.put(3);
  CHECK(l1.used_fraction() == 1.0);
  CHECK(l1.reserve_write({key(4)})[0].status == L1Status::OutOfMemory);
  CHECK(l1.stats().oom == 1);

  // Touch key 1 => key 2 is now LRU.
  auto r = l1.reserve_read({key(1)});
  l1.finish_read({key(1)}, {r[0].ticket});
  auto gone = l1.evict_lru(1);
  CHECK(gone.size() == 1 && gone[0] == key(2));
  CHECK(l1.reserve_write({key(4)})[0].ok());  // slot reused

  // Locked objects are skipped by evict_lru (even if oldest).
  auto rr = l1.reserve_read({key(3)});  // key 3 is oldest but now read-locked
  l1.finish_write({key(4)}, {0});       // stale no-op
  auto gone2 = l1.evict_lru(5);
  for (const auto& k : gone2) CHECK(k != key(3));
  CHECK(l1.state_of(key(3)) == L1State::ReadLocked);
  l1.finish_read({key(3)}, {rr[0].ticket});
}

void test_ttl() {
  g_label = "ttl";
  // Write lock lapses: half-written object is dropped; stale ticket harmless.
  {
    Fixture f(2, /*wttl=*/100, /*rttl=*/100);
    auto& l1 = *f.l1;
    auto w = l1.reserve_write({key(1)});
    f.clk += 99;
    CHECK(l1.state_of(key(1)) == L1State::WriteLocked);
    f.clk += 2;
    l1.sweep();
    CHECK(l1.state_of(key(1)) == L1State::None && l1.used_chunks() == 0);
    CHECK(l1.stats().write_lock_lapsed == 1);
    CHECK(l1.finish_write({key(1)}, {w[0].ticket})[0] == L1Status::Stale);
    auto w2 = l1.reserve_write({key(1)});  // fresh owner
    CHECK(w2[0].ok() && w2[0].ticket != w[0].ticket);
    CHECK(l1.finish_write({key(1)}, {w[0].ticket})[0] == L1Status::Stale);
    CHECK(l1.finish_write({key(1)}, {w2[0].ticket})[0] == L1Status::Ok);
  }
  // Lapsed write lock is also noticed lazily by a competing reserve_write.
  {
    Fixture f(2);
    auto& l1 = *f.l1;
    l1.reserve_write({key(1)});
    f.clk += 500;
    CHECK(l1.reserve_write({key(1)})[0].ok());
  }
  // Read locks: a lapsed ticket must not release another holder's lock.
  {
    Fixture f(2, 100, 100);
    auto& l1 = *f.l1;
    f.put(1);
    auto t1 = l1.reserve_read({key(1)});
    f.clk += 60;
    auto t2 = l1.reserve_read({key(1)});  // deadline +160
    f.clk += 60;                          // t1 lapsed (deadline 1100+100)
    l1.sweep();
    CHECK(l1.read_lock_count() == 1);
    CHECK(l1.state_of(key(1)) == L1State::ReadLocked);
    CHECK(l1.finish_read({key(1)}, {t1[0].ticket})[0] == L1Status::Stale);
    CHECK(l1.state_of(key(1)) == L1State::ReadLocked);
    CHECK(l1.evict({key(1)}).empty());
    f.clk += 100;  // t2 lapses too
    l1.sweep();
    CHECK(l1.state_of(key(1)) == L1State::Ready && l1.read_lock_count() == 0);
    CHECK(l1.finish_read({key(1)}, {t2[0].ticket})[0] == L1Status::Stale);
    CHECK(l1.stats().read_lock_lapsed == 2);
    CHECK(l1.evict({key(1)}).size() == 1);
  }
}

void test_store_tracking() {
  g_label = "store-tracking";
  Fixture f(4);
  auto& l1 = *f.l1;
  CountingListener lis;
  l1.add_write_listener(&lis);
  l1.set_store_tracking(true);

  f.put(1);  // pending L2 push
  CHECK(l1.store_pending_count() == 1 && l1.evictable_count() == 0);
  CHECK(l1.evict({key(1)}).empty());
  CHECK(l1.evict_lru(4).empty());
  l1.clear_store_pending({key(1)});
  CHECK(l1.evictable_count() == 1);

  // Objects loaded from L2 are neither pending nor announced to listeners.
  auto w = l1.reserve_write({key(2)});
  CHECK(l1.finish_write({key(2)}, {w[0].ticket}, /*from_l2=*/true)[0] == L1Status::Ok);
  CHECK(l1.store_pending_count() == 0);
  CHECK(lis.seen.size() == 1);
  auto w3 = l1.reserve_write({key(3)});
  auto g3 = l1.finish_write_and_read(key(3), w3[0].ticket, true);
  CHECK(g3.ok() && lis.seen.size() == 1 && l1.store_pending_count() == 0);
  l1.finish_read({key(3)}, {g3.ticket});
  CHECK(l1.evictable_count() == 3);

  l1.remove_write_listener(&lis);
  f.put(5);
  CHECK(lis.seen.size() == 1);
}

void test_concurrent() {
  g_label = "concurrent";
  L1Config cfg;
  cfg.chunk_bytes = kChunk;
  cfg.capacity_chunks = 8;
  L1Manager l1(cfg);
  std::atomic<bool> stop{false};
  std::atomic<int> corrupt{0};
  auto worker = [&](int tid) {
    uint64_t rng = 0x1234567u + tid * 7919u;
    auto next = [&] {
      rng ^= rng << 13;
      rng ^= rng >> 7;
      rng ^= rng << 17;
      return rng;
    };
    for (int it = 0; it < 4000; ++it) {
      const ObjectKey k = key(next() % 12);
      const uint8_t pat = static_cast<uint8_t>(k.hash * 31 + 7);
      switch (next() % 4) {
        case 0: {
          auto w = l1.reserve_write({k});
          if (w[0].ok()) {
            std::memset(w[0].view.data, pat, kChunk);
            if (next() % 5 == 0) {
              l1.abort_write(k, w[0].ticket);
            } else {
              l1.finish_write({k}, {w[0].ticket});
            }
          }
          break;
        }
        case 1: {
          auto r = l1.reserve_read({k});
          if (r[0].ok()) {
            const uint8_t* p = static_cast<const uint8_t*>(r[0].view.data);
            for (uint64_t i = 0; i < kChunk; ++i) {
              if (p[i] != pat) {
                ++corrupt;
                break;
              }
            }
            l1.finish_read({k}, {r[0].ticket});
          }
          break;
        }
        case 2:
          l1.evict_lru(1);
          break;
        default:
          l1.evict({k});
      }
    }
  };
  std::vector<std::thread> ts;
  for (int t = 0; t < 4; ++t) ts.emplace_back(worker, t);
  for (auto& t : ts) t.join();
  (void)stop;
  CHECK(corrupt.load() == 0);
  CHECK(l1.locked_count() == 0 && l1.read_lock_count() == 0);
  CHECK(l1.used_chunks() == l1.object_count());
  l1.evict_lru(100);
  CHECK(l1.used_chunks() == 0);
}

void test_waitset() {
  g_label = "waitset";
  CondNotifier a, b;
  {
    WaitSet ws;
    ws.add(a);
    ws.add(b);
    CHECK(ws.wait(10).empty());  // timeout

    b.notify();
    auto r = ws.wait(1000);
    CHECK(r.size() == 1 && r[0] == b.wait_key());
    r = ws.wait(10);  // level-triggered: still ready until consumed
    CHECK(r.size() == 1 && r[0] == b.wait_key());
    b.consume();
    CHECK(ws.wait(10).empty());

    a.notify();
    b.notify();
    r = ws.wait(1000);
    CHECK(r.size() == 2);
    a.consume();
    b.consume();

    // Wake from another thread.
    std::thread t([&] {
      std::this_thread::sleep_for(std::chrono::milliseconds(30));
      a.notify();
    });
    const auto t0 = std::chrono::steady_clock::now();
    r = ws.wait(5000);
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - t0)
                        .count();
    t.join();
    CHECK(r.size() == 1 && r[0] == a.wait_key() && ms < 3000);
    a.consume();

    // wake() ends a wait early with an empty ready list; a stale notify
    // (counter already consumed) is not mistaken for a wake().
    {
      std::thread w([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        ws.wake();
      });
      const auto w0 = std::chrono::steady_clock::now();
      auto wr = ws.wait(5000);
      const auto wms = std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::steady_clock::now() - w0)
                           .count();
      w.join();
      CHECK(wr.empty() && wms < 3000);
    }

    // Removed handles are no longer reported.
    b.notify();
    ws.remove(b);
    CHECK(ws.wait(10).empty());
    b.consume();

    // add() of an already-pending handle is immediately ready.
    a.notify();
    ws.remove(a);
    ws.add(a);
    CHECK(ws.wait(100).size() == 1);
    a.consume();

    // Many notifies from many threads never lose a wakeup.
    std::atomic<int> seen{0};
    std::thread waiter([&] {
      int got = 0;
      while (got < 200) {
        auto rd = ws.wait(2000);
        if (rd.empty()) break;
        got += static_cast<int>(a.consume());
      }
      seen = got;
    });
    std::vector<std::thread> ps;
    for (int i = 0; i < 4; ++i) {
      ps.emplace_back([&] {
        for (int j = 0; j < 50; ++j) a.notify();
      });
    }
    for (auto& p : ps) p.join();
    waiter.join();
    CHECK(seen.load() == 200);
  }
  // WaitSet destroyed while handles live; notifying afterwards is safe.
  a.notify();
  b.notify();
  CHECK(a.pending() > 0);
}

}  // namespace

int main() {
  test_lifecycle();
  test_capacity_and_lru();
  test_ttl();
  test_store_tracking();
  test_concurrent();
  test_waitset();
  if (failures) {
    std::cerr << failures << " failure(s)\n";
    return 1;
  }
  std::cout << "test_tiering_l1 OK\n";
  return 0;
}
