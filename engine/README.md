# iodirect engine (vLLM-like demo)

Tiny **paged-KV inference engine** that plugs KV load/store into the existing
**gpu_sim** path (`QueuePair` + **LocalSlab**). Concepts only — not a vLLM fork,
no real Tutti/snvme, no GPU weights required.

## What maps to what

| vLLM-ish idea | Here |
|---------------|------|
| KV pages / blocks | `BlockPool` free list + `SequenceState::block_table` |
| Prefill / decode | `FakeModel` stubs (deterministic fake logits) |
| Block manager IO | `KvIoConnector::store_kv_blocks` / `load_kv_blocks` |
| Device IO path | **gpu_sim** `sq_enqueue` → `sq_submit` → `wait_cq` → **LocalSlab** |

**IO connector target:** `gpu_sim` QueuePair with LocalSlab (default).  
Not the host Portal RPC cache — that remains available for other demos.

## Layout

```text
engine/include/iodirect/engine/
  types.hpp         ModelConfig, TimelineEvent, SequenceState
  block_pool.hpp    physical block free list + host staging
  kv_connector.hpp  load_kv_blocks / store_kv_blocks → GpuIoRuntime
  fake_model.hpp    stub compute
  engine.hpp        scheduler stub + run(prompt, max_new)
```

## Build & run

From repo root (same CMake as the rest of AISSD):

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
