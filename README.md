# IO Direct Prototype (AISSD)

Tutti/SCADA-like **client + server** so host (and GPU-emulated) code can initiate access to remote storage via a shared WQE-style protocol, plus a **simulated GPU-initiated SQ/CQ path** (no kernel module / NVMe / P2P required).

This is an original Apache-2.0 prototype for Project **IO Direct**. It is **inspired by** (not a fork of):

| Project | What we borrowed (ideas) |
|---------|--------------------------|
| [NVIDIA/scada-client](https://github.com/NVIDIA/scada-client) | `alloc`/`free`/`get`/`put` WQE ops, store/slab/portal shape, ADSC-like software cache |
| [xPU-IO/Tutti](https://github.com/xPU-IO/Tutti) | Batched host hand-off; SQE → doorbell → CQ control-plane shape (**simulated** here) |
| [BaM](https://github.com/ZaidQureshi/bam) (ASPLOS’23) | Three primitives `sq_enqueue` / `sq_submit` / `cq_poll`; coalesced doorbell; 64B/16B shapes; phase+CID |
| GeminiFS (FAST’25) | GPU companion FS lineage → Tutti (ideas only) |

See `NOTICE` and Project Library `docs/gpu-direct-ssd-refs.md` for attribution. Protocol and implementation here are original.

## Layout

```text
include/iodirect/   Protocol, Store/Portal API, gpu_queue + gpu_sim
common/             Framing, Unix/TCP, clocks, SlabStore
server/             iodirectd — Unix/TCP slab server
client/             Store, Portal, GpuIoRuntime (+ CUDA optional)
engine/             vLLM-like paged KV + KvIoConnector → gpu_sim LocalSlab
examples/           smoke_demo, gpu_sim_demo, windows_demo, engine_demo, …
tests/              protocol + gpu_sim + engine smoke tests
```

## Build (Linux)

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=g++ -DIODIRECT_ENABLE_CUDA=OFF
cmake --build build -j
ctest --test-dir build --output-on-failure
```

## Build & demo (Windows)

No WSL, kernel, or NVMe required. Prefer **LocalSlab** (`windows_demo`).

See **[`demo/windows/README.md`](demo/windows/README.md)** for Visual Studio / CMake steps.

```bat
cmake -S . -B build-win -G "Visual Studio 17 2022" -A x64 -DIODIRECT_ENABLE_CUDA=OFF
cmake --build build-win --config Release
.\build-win\examples\Release\windows_demo.exe
```

Unix sockets are unavailable on Windows; use `--local` or `--tcp`.

## Run (Unix / TCP server)

```bash
./build/server/iodirectd --unix /tmp/iodirect.sock
./build/examples/smoke_demo --unix /tmp/iodirect.sock
./build/examples/bench_latency --unix /tmp/iodirect.sock --iters 1000
```

## Simulated GPU-initiated path (BaM/Tutti-like)

```text
device / CPU emulator
    sq_enqueue (64B SQE + ready mark)
    sq_submit  (coalesced fake doorbell)     ← SIMULATED
            │
            ▼
host GpuIoRuntime simulator
    drain SQ → IoBackend → post CQE (phase+CID)
            │
     ┌──────┴──────┐
     ▼             ▼
 LocalSlab     Store RPC → iodirectd        ← choose with --local or --unix/--tcp
 (in-process)  (real Unix/TCP IPC)
            │
            ▼
device cq_poll / wait_cq
```

```bash
# Default: in-process LocalSlab (also the Windows story)
./build/examples/windows_demo
./build/examples/gpu_sim_demo
./build/examples/bench_gpu_sim --local --iters 400

# Via iodirectd (POSIX unix or TCP)
./build/examples/gpu_sim_demo --unix /tmp/iodirect.sock
./build/examples/gpu_sim_demo --tcp 127.0.0.1:9701
```

Without CUDA, the **CPU device emulator** uses the same `sq_enqueue` / `sq_submit` / `cq_poll` APIs as optional CUDA kernels. LocalSlab uses **inline drain** (submitter completes CQ) for low demo latency.

## vLLM-like engine demo (paged KV ↔ gpu_sim)

Stub scheduler + **vAttention-inspired** page manager (`alloc_reqid` / `step` / `free_reqid`: virtual contiguous span, lazy physical map, deferred reclaim). Prefill **stores** and decode **loads** via `KvIoConnector` → **gpu_sim QueuePair / LocalSlab**. Fake logits only (no weights / CUDA VMM).

```bash
./build/examples/engine_demo --prompt-len 24 --max-new 4
./build/tests/test_engine
```

**KV tiering (LMCache-style L2):** `engine/.../tiering/` provides an `L2Adapter` contract modelled on LMCache's `L2AdapterInterface` (async submit/notify/query, lookup-and-lock, caller-owned buffers) with Mock, LocalSlab and **iodirectd**-backed adapters, plus a `KvTierManager` that prefix-caches `tier_chunk_tokens`-sized KV chunks (independent of page `block_size`). `engine_demo --tier mock|local|iodirectd` shows cold / warm / shared-prefix requests. An async mode (default in the demo, `--tier-mode async`) adds an `L1Manager` (object state machine with TTL lock tickets) and `StorageManager`-owned Store / Prefetch / Eviction controllers. CacheGen/CacheBlend and Redis/S3 are out of scope.

Details: [`engine/README.md`](engine/README.md).

## Emulated vs hardware-real

| Path | Status |
|------|--------|
| Host Store ↔ Unix/TCP iodirectd, in-memory slabs | **Real IPC** (not NVMe) |
| Portal software cache + `prefetch` / `get_batch` | **Real** (host) |
| SQE / coalesced fake doorbell / CQ + phase+CID | **Simulated** BaM/Tutti-like control plane |
| LocalSlab in-process backend | **Simulated** data plane (no socket, still not NVMe) |
| CPU device emulator / CUDA submit kernels | **Simulated** device threads |
| Engine paged KV + stub prefill/decode | **Demo** (fake logits; IO via LocalSlab) |
| snvme / PCIe BAR doorbell / P2P DMA | **Not implemented** |

## Protocol

Domain id: `iodirect-swap:v0`. Ops: `handshake`, `alloc`, `free`, `get`, `put`, `ping`, `get_batch`, `put_batch`.  
GPU sim does **not** change the wire protocol; the Store-backed simulator calls existing Store RPCs.

## License

Apache-2.0. See `LICENSE` and `NOTICE`.
