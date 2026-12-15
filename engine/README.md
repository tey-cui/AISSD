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

## Layout

```text
engine/include/iodirect/engine/
  types.hpp            ModelConfig, TimelineEvent, SequenceState
  block_pool.hpp       physical free list + host staging
  kv_page_manager.hpp  alloc_reqid / step / free_reqid (vAttention-like)
  kv_connector.hpp     load_kv_blocks / store_kv_blocks → GpuIoRuntime
  fake_model.hpp       stub compute (virt-contiguous)
  engine.hpp           scheduler stub + run(prompt, max_new)
```

## Build & run

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=g++ -DIODIRECT_ENABLE_CUDA=OFF
cmake --build build -j --target engine_demo test_engine windows_demo
./build/examples/engine_demo --prompt-len 24 --max-new 4
./build/tests/test_engine
```

Windows (LocalSlab, no server):

```bat
cmake --build build-win --config Release --target engine_demo
.\build-win\Release\engine_demo.exe
```

`windows_demo` is unchanged and should still build/run as before.
