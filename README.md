# IO Direct Prototype (AISSD)

Tutti/SCADA-like **client + server** so host (and GPU-emulated) code can initiate access to remote storage via a shared WQE-style protocol, plus a **simulated GPU-initiated SQ/CQ path** (no kernel module / NVMe / P2P required).

This is an original Apache-2.0 prototype for Project **IO Direct**. It is **inspired by** (not a fork of):

| Project | What we borrowed (ideas) |
|---------|--------------------------|
| [NVIDIA/scada-client](https://github.com/NVIDIA/scada-client) | `alloc`/`free`/`get`/`put` WQE ops, store/slab/portal shape, ADSC-like software cache |
| [xPU-IO/Tutti](https://github.com/xPU-IO/Tutti) | Batched host hand-off; SQE → doorbell → CQ control-plane shape (**simulated** here) |
| BaM (ASPLOS'23) | GPU-initiated storage control lineage |

See `NOTICE` for attribution. Protocol and implementation here are original.

## Layout

```text
include/iodirect/   Protocol, Store/Portal API, gpu_queue + gpu_sim
common/             Framing, Unix/TCP sockets, clocks
server/             iodirectd — in-memory slab store
client/             Store, Portal, GpuIoRuntime (+ CUDA optional)
examples/           smoke_demo, bench_latency, gpu_sim_demo, bench_gpu_sim
tests/              protocol + gpu_sim smoke tests
```

## Build

Requires: Linux, CMake ≥ 3.16, C++17 toolchain. CUDA is optional.

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=g++
cmake --build build -j
ctest --test-dir build --output-on-failure
```

## Run (Unix / TCP server)

```bash
./build/server/iodirectd --unix /tmp/iodirect.sock
./build/examples/smoke_demo --unix /tmp/iodirect.sock
./build/examples/bench_latency --unix /tmp/iodirect.sock --iters 1000

./build/server/iodirectd --tcp 9701
./build/examples/smoke_demo --tcp 127.0.0.1:9701
```

## Simulated GPU-initiated path (Tutti-like)

Control plane (all **simulated**):

```text
device / CPU emulator threads
    write SQE(s) into host-memory SQ
    ring fake doorbell (atomic publish of SQ tail)
            │
            ▼
host GpuIoRuntime simulator
    drain SQ → Store get/put (Unix/TCP iodirectd)
    post CQE(s)
            │
            ▼
device cq_poll / wait_cq
```

```bash
./build/examples/gpu_sim_demo --unix /tmp/iodirect.sock
./build/examples/bench_gpu_sim --unix /tmp/iodirect.sock --iters 400
# If CUDA toolkit + GPU present:
./build/examples/gpu_sim_demo --unix /tmp/iodirect.sock --cuda
```

Without CUDA, the **CPU device emulator** uses the same `sq_enqueue` / `ring_doorbell` / `cq_poll` APIs as the CUDA kernels.

## Emulated vs hardware-real

| Path | Status |
|------|--------|
| Host Store ↔ Unix/TCP server, in-memory slabs | **Real** (this repo) |
| Portal software cache + `prefetch` / `get_batch` | **Real** (host) |
| SQE / fake doorbell / CQ + CPU device emulator | **Simulated** Tutti-like control plane |
| CUDA submit kernels | **Optional / simulated** (same host queues; not NVMe BAR) |
| snvme / PCIe doorbell / P2P DMA to NVMe | **Not implemented** (needs driver + topology) |
| Production SCADA server | **Out of scope** |

## Protocol

Domain id: `iodirect-swap:v0`. Ops: `handshake`, `alloc`, `free`, `get`, `put`, `ping`, `get_batch`, `put_batch`.  
Framing: fixed 32-byte header (`magic=IODR`) + payload. TCP uses `TCP_NODELAY`.  
GPU sim does **not** change the wire protocol; the simulator calls existing Store RPCs.

## License

Apache-2.0. See `LICENSE` and `NOTICE`.
