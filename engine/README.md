# iodirect engine (vLLM-like demo)

Tiny **paged-KV inference engine** that plugs KV load/store into the existing
**gpu_sim** path (`QueuePair` + **LocalSlab**). Concepts only — not a vLLM fork,
no real Tutti/snvme, no GPU weights required.

Page management follows **vAttention** ideas (virtual contiguous KV + lazy
physical mapping) on the host — **not** CUDA VMM. See Project Library
`docs/vattention-lessons.md`.

## What maps to what

| Idea | Here |
|------|------|
| vAttention virtual span | `KvPageManager` per-`req_id` contiguous virt pages |
| Lazy physical map | `step(req, seq_len)` allocs from `BlockPool` |
| Deferred reclaim | `free_reqid` may keep maps for next `alloc_reqid` |
| Prefill / decode | `FakeModel` touches **virt** pages (fake logits) |
| Block IO | `KvIoConnector` on **mapped physical** ids → gpu_sim |
| Device IO path | `sq_enqueue` → `sq_submit` → `wait_cq` → **LocalSlab** |

**IO connector target:** `gpu_sim` QueuePair with LocalSlab (default).  
Not the host Portal RPC cache — that remains available for other demos.

**Real vs simplified:** virtual indices + lazy phys map + deferred reclaim are
real in this stub; CUDA VMM, map∥compute overlap, and multi-layer \(2N\)
tensors are **not** implemented.

## KV tiering (LMCache-style L2, prefix cache)

`engine/include/iodirect/engine/tiering/` adds an **L2 tier** behind the page
manager. Design target: LMCache's multiprocess `L2AdapterInterface` semantics
(research: Project Library `docs/lmcache-research.md`).

| Piece | Role |
|-------|------|
| `L2Adapter` | submit / notifier / query contract: 3 distinct `NotifyHandle`s, caller-owned `MemoryView` buffers, coarse `L2StoreResult` (real bytes only), one-shot `KeyBitmap` for lookup/load, `lookup_and_lock` + fire-and-forget `submit_unlock`, `delete_keys` (skips locked), usage/tags/listeners |
| `SlotL2Adapter` | shared implementation: one worker thread (FIFO, so unlock after lookup is ordered), key directory, lock refcounts, capacity, simulated latency/bandwidth |
| `MockL2Adapter` | in-memory + fault injection (failed write/read) |
| `LocalSlabL2Adapter` | in-process `SlabStore` slots (Windows / unit tests) |
| `IodirectStoreL2Adapter` | slots in one slab on **iodirectd** via `put_batch`/`get_batch` (first remote L2; adapter-local key→slot directory because the wire has no keyed-exists RPC) |
| `KvTierManager` | sync facade: chunk keys (rolling prefix hash), `lookup_prefix` / `retrieve_prefix` / `store_chunks`, packing `pages_per_chunk` pages into one L2 object |
| `TieringConfig` | `tier_chunk_tokens` (default `2 * block_size`, must be a multiple of `block_size` in v1), `model_id`, `cache_salt` |

`Engine(cfg, l2, tcfg)`: lookup before prefill, restore hit chunks into the
mapped pages, **prefill only the remaining pages**, then store newly computed
full chunks. Restored pages are verified against the recomputed pattern
(`EngineResult::tier_verify_failures`). Fake KV is a pure function of the token
prefix and decode tokens hash every live KV float, so identical output tokens
imply byte-correct restores.

### Async tiering (L1 + Store / Prefetch / Eviction controllers)

`Engine(cfg, std::shared_ptr<StorageManager>)` replaces the blocking facade with
an LMCache `StorageManager`-style pipeline (one `StorageManager` may be shared by
several engines/threads; do not share an L2 adapter between a `StorageManager`
and a `KvTierManager`).

| Piece | Role |
|-------|------|
| `L1Manager` | host-memory chunk cache with the LMCache object state machine `None -> WriteLocked -> Ready -> ReadLocked(n)`. Locks are **tickets with TTL deadlines** (injectable clock): a lapsed write lock drops the half-written object, a lapsed read lock is released, and a stale ticket never disturbs another holder. `finish_write_and_read` is atomic, `from_l2` loads are not pushed back, only Ready + unlocked + non-store-pending objects are evictable (LRU). |
| `WaitSet` | portable `poll()` analogue over several `NotifyHandle`s (level-triggered; no eventfd), used by the controller loops |
| `StoreController` | L1 write listener -> batch by shape `(model_id, chunk_tokens)` -> `reserve_read` (read-lock across the L2 store) -> `submit_store_task`; in-flight byte budget; releases locks only on completion or TTL lapse; coarse errors, real bytes counted |
| `PrefetchController` | per-request state machine (L1 tentative read-lock -> L2 `lookup_and_lock` for misses -> prefix plan -> `reserve_write` + `submit_load_task` -> finish). Prefix policy, L1 wins over L2, OOM / lost races truncate the prefix (never a gap), `Lock` (returns read-locked views) or `NoLock` (warm L1) modes, request timeout answers early but keeps resources until the adapter finishes |
| `EvictionController` | L1 high/low watermark LRU, synchronous OOM fallback (`evict_l1_now`), L2 high/low watermark LRU via `delete_keys` (L2 listener tracker; locked keys skipped), optional per-`cache_salt` L2 byte quotas |
| `StorageManager` | owns the above; `submit_prefetch` / `wait_prefetch` / `retrieve` / `release` / `admit` / `flush` / `shutdown` |

Engine flow: `submit_prefetch` at admission (overlaps with `alloc_reqid` /
`step`), `wait_prefetch`, `retrieve` (L1 views -> pages, tickets released),
prefill only the non-restored pages, `admit` new full chunks into L1 (the L2 push
is asynchronous). `EngineResult::tier_stored_chunks` means *admitted to L1* in
this mode; `tier_l1_hit_chunks` / `tier_l2_hit_chunks` split the hits.

Known limits: a concurrent cold prefetch of the same key makes the losing
request truncate its prefix (correct, but hit counts are non-deterministic); the
L2 LRU tracker does not know keys that were already in the adapter before the
manager attached; one L2 adapter (no cascade); an L1 object that is never pushed
stays unevictable until its store attempt completes.

**Not in this version (deliberate):** CacheGen/CacheBlend, Redis/S3, non-prefix
reuse, multi-rank/multi-group objects, multi-adapter L2 cascade. Device KV
(HBM <-> storage) stays in `KvIoConnector`; L2 adapters never call gpu_sim.

Related page-manager fix landed with this slice: a page becomes *live*
(zero-filled) when `step()` first covers it, and compute/IO use the live span
(`active_pages`), so deferred-reclaim pages can no longer leak stale bytes into
the next request.

## Layout

```text
engine/include/iodirect/engine/
  types.hpp            ModelConfig, TimelineEvent, SequenceState
  block_pool.hpp       physical free list + host staging
  kv_page_manager.hpp  alloc_reqid / step / free_reqid (vAttention-like)
  kv_connector.hpp     load_kv_blocks / store_kv_blocks → GpuIoRuntime
  fake_model.hpp       stub compute (virt-contiguous)
  engine.hpp           scheduler stub + run(prompt, max_new)
  tiering/
    types.hpp          ObjectKey, MemoryView, KeyBitmap, L2StoreResult, hashes
    notify.hpp         NotifyHandle + portable CondNotifier (no eventfd)
    l2_adapter.hpp     L2Adapter contract
    slot_l2_adapter.hpp  shared worker/directory/lock implementation
    mock_l2_adapter.hpp / slab_l2_adapters.hpp   Mock, LocalSlab, iodirectd
    kv_tier_manager.hpp  sync facade: chunk packing + prefix lookup/retrieve/store
    l1_manager.hpp       L1 state machine + TTL tickets + LRU
    store_/prefetch_/eviction_controller.hpp   async controllers
    storage_manager.hpp  owns L1 + controllers; engine-facing async API
    chunking.hpp         shared chunk-key helper
```

## Build & run

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=g++ -DIODIRECT_ENABLE_CUDA=OFF
cmake --build build -j --target engine_demo test_engine windows_demo
./build/examples/engine_demo --prompt-len 80 --max-new 4          # tier=local
./build/examples/engine_demo --tier mock --tier-chunk-tokens 48
./build/examples/engine_demo --tier mock --l2-latency-us 20000      # async (default), shows L1 vs L2 hits
./build/examples/engine_demo --tier local --tier-mode sync          # blocking KvTierManager
./build/examples/engine_demo --tier none                           # no L2
# real iodirectd as L2:
./build/server/iodirectd --unix /tmp/iodirect.sock &
./build/examples/engine_demo --tier iodirectd --unix /tmp/iodirect.sock
ctest --test-dir build --output-on-failure   # test_engine, test_tiering_l2, test_tiering_engine, test_tiering_l1, test_tiering_controllers, test_tiering_async_engine
```

Windows (LocalSlab, no server):

```bat
cmake --build build-win --config Release --target engine_demo
.\build-win\examples\Release\engine_demo.exe
cd build-win && ctest -C Release --output-on-failure   :: 8 tests
```

Full Windows build/run/test guide: [`demo/windows/README.md`](../demo/windows/README.md).

`windows_demo` is unchanged and should still build/run as before.
