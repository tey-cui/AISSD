#pragma once

// L1Manager: host-DRAM object store for tier chunks (LMCache L1Manager analogue).
//
// Object state machine:
//
//     None --reserve_write--> WriteLocked --finish_write--> Ready
//                                  |                         |  ^
//                            abort_write                reserve_read finish_read
//                                  v                         v  |
//                                None                    ReadLocked(n readers)
//
//  * Locks are *tickets*, each with a TTL (crash/lost-owner safety). A lapsed
//    write lock drops the half-written object; a lapsed read lock is released.
//    Operations carrying a lapsed/unknown ticket return L1Status::Stale and
//    never disturb other holders.
//  * Only Ready objects with no locks (and no pending L2 store) are evictable.
//  * finish_write may atomically convert to a read lock (no window in which
//    the eviction controller could take a just-loaded object).
//  * Write listeners fire after the L1 mutex is released but run on the
//    writer's thread: they must be non-blocking (append + notify only).
//
// Buffers are fixed-size slots (chunk_bytes) in one contiguous host region;
// MemoryViews stay valid for as long as the caller holds the ticket.

#include "iodirect/engine/tiering/types.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace iodirect {
namespace engine {
namespace tiering {

enum class L1Status {
  Ok,
  AlreadyExists,  // reserve_write: object present (any state)
  OutOfMemory,    // reserve_write: no free slot (evict and retry)
  NotFound,       // reserve_read / finish_*: no such object
  NotReady,       // reserve_read: object is WriteLocked
  Stale,          // finish_*: ticket unknown or lapsed
};

enum class L1State { None, WriteLocked, Ready, ReadLocked };

struct L1Config {
  uint64_t chunk_bytes = 0;
  uint64_t capacity_chunks = 0;
  int64_t write_lock_ttl_ms = 30000;
  int64_t read_lock_ttl_ms = 30000;
  // Injectable clock (ms) so TTL behaviour is testable deterministically.
  std::function<uint64_t()> now_ms;
};

struct L1Grant {
  L1Status status = L1Status::NotFound;
  MemoryView view{};
  uint64_t ticket = 0;
  bool ok() const { return status == L1Status::Ok; }
};

class L1WriteListener {
 public:
  virtual ~L1WriteListener() = default;
  virtual void on_write_finished(const std::vector<ObjectKey>& keys) = 0;
};

struct L1Stats {
  uint64_t write_reserved = 0;
  uint64_t write_finished = 0;
  uint64_t write_aborted = 0;
  uint64_t read_reserved = 0;
  uint64_t read_finished = 0;
  uint64_t evicted = 0;
  uint64_t oom = 0;
  uint64_t stale_ops = 0;
  uint64_t write_lock_lapsed = 0;
  uint64_t read_lock_lapsed = 0;
};

class L1Manager {
 public:
  explicit L1Manager(const L1Config& cfg);

  uint64_t chunk_bytes() const { return cfg_.chunk_bytes; }
  uint64_t capacity_chunks() const { return cfg_.capacity_chunks; }

  std::vector<L1Grant> reserve_write(const std::vector<ObjectKey>& keys);
  // `from_l2` marks objects that were just loaded *from* L2: they are not
  // store-pending and do not notify write listeners (no pointless re-push).
  std::vector<L1Status> finish_write(const std::vector<ObjectKey>& keys,
                                     const std::vector<uint64_t>& tickets,
                                     bool from_l2 = false);
  L1Grant finish_write_and_read(const ObjectKey& key, uint64_t write_ticket,
                                bool from_l2 = false);
  L1Status abort_write(const ObjectKey& key, uint64_t ticket);

  std::vector<L1Grant> reserve_read(const std::vector<ObjectKey>& keys);
  std::vector<L1Status> finish_read(const std::vector<ObjectKey>& keys,
                                    const std::vector<uint64_t>& tickets);

  // Eviction. evict() skips anything not evictable and returns the evicted
  // keys; evict_lru() frees up to `n` chunks starting from the LRU end.
  std::vector<ObjectKey> evict(const std::vector<ObjectKey>& keys);
  std::vector<ObjectKey> evict_lru(size_t n);

  // Objects written by finish_write are tracked as "store pending" (and so are
  // not evictable) when tracking is on; the StoreController clears the flag
  // once the object reached L2 (or the store was abandoned).
  void set_store_tracking(bool on);
  void clear_store_pending(const std::vector<ObjectKey>& keys);

  void add_write_listener(L1WriteListener* l);
  void remove_write_listener(L1WriteListener* l);

  // Expire lapsed TTL locks across all objects.
  void sweep();

  // Introspection.
  L1State state_of(const ObjectKey& key) const;
  size_t object_count() const;
  size_t used_chunks() const;
  size_t locked_count() const;        // WriteLocked + ReadLocked objects
  size_t read_lock_count() const;     // total live read tickets
  size_t store_pending_count() const;
  size_t evictable_count() const;
  double used_fraction() const;
  L1Stats stats() const;

 private:
  struct Reader {
    uint64_t ticket;
    uint64_t deadline;
  };
  struct Obj {
    uint64_t slot = 0;
    L1State state = L1State::WriteLocked;
    uint64_t write_ticket = 0;
    uint64_t write_deadline = 0;
    std::vector<Reader> readers;
    uint64_t lru_seq = 0;
    bool store_pending = false;
  };
  using Map = std::unordered_map<ObjectKey, Obj, ObjectKeyHash>;

  uint64_t now() const;
  // Drop lapsed locks on `it`; returns true if the object was removed.
  bool expire_locked(Map::iterator it, uint64_t t);
  void remove_locked(Map::iterator it);
  void touch_locked(Obj& o, const ObjectKey& k);
  bool evictable_locked(const Obj& o) const;
  MemoryView view_of(const Obj& o);

  L1Config cfg_;
  mutable std::mutex mu_;
  std::vector<uint8_t> storage_;
  std::vector<uint64_t> free_slots_;
  Map objs_;
  std::map<uint64_t, ObjectKey> lru_;  // lru_seq -> key (Ready/ReadLocked only)
  uint64_t seq_ = 0;
  uint64_t next_ticket_ = 1;
  bool track_store_ = false;
  L1Stats stats_;

  mutable std::mutex lmu_;
  std::vector<L1WriteListener*> listeners_;
};

}  // namespace tiering
}  // namespace engine
}  // namespace iodirect
