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

**Not in v1 (deliberate):** CacheGen/CacheBlend, Redis/S3, L1 object state
machine + TTL locks, async Store/Prefetch/Eviction controllers (the facade is
synchronous), non-prefix reuse, multi-rank/multi-group objects. Device KV
(HBM ↔ storage) stays in `KvIoConnector`; L2 adapters never call gpu_sim.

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
    kv_tier_manager.hpp  chunk packing + prefix lookup/retrieve/store
```

## Build & run

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=g++ -DIODIRECT_ENABLE_CUDA=OFF
cmake --build build -j --target engine_demo test_engine windows_demo
./build/examples/engine_demo --prompt-len 80 --max-new 4          # tier=local
./build/examples/engine_demo --tier mock --tier-chunk-tokens 48
./build/examples/engine_demo --tier none                           # no L2
# real iodirectd as L2:
./build/server/iodirectd --unix /tmp/iodirect.sock &
./build/examples/engine_demo --tier iodirectd --unix /tmp/iodirect.sock
ctest --test-dir build --output-on-failure   # test_engine, test_tiering_l2, test_tiering_engine, ...
```

Windows (LocalSlab, no server):

```bat
cmake --build build-win --config Release --target engine_demo
.\build-win\Release\engine_demo.exe
```

`windows_demo` is unchanged and should still build/run as before.
