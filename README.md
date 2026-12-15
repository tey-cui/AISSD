# IO Direct Prototype (AISSD)

Tutti/SCADA-like **client + server** so host (and GPU-emulated) code can initiate access to remote storage via a shared WQE-style protocol.

This is an original Apache-2.0 prototype for Project **IO Direct**. It is **inspired by** (not a fork of):

| Project | What we borrowed (ideas) |
|---------|--------------------------|
| [NVIDIA/scada-client](https://github.com/NVIDIA/scada-client) | `alloc`/`free`/`get`/`put` WQE ops, store/slab/portal shape, ADSC-like software cache |
| [xPU-IO/Tutti](https://github.com/xPU-IO/Tutti) | Batched host hand-off, register-once / submit-many mindset |
| BaM (ASPLOS'23) | GPU-initiated storage control lineage |

See `NOTICE` for attribution. Protocol and implementation here are original.

## Layout

```text
include/iodirect/   Shared protocol + public client API
common/             Framing, Unix/TCP sockets, clocks
server/             iodirectd — in-memory slab store
client/             Store + Portal (CPU; CUDA stubs if nvcc present)
examples/           smoke_demo, bench_latency
tests/              protocol smoke test
```

## Build

Requires: Linux, CMake ≥ 3.16, C++17 toolchain. CUDA is optional.

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
```

## Run (v0 local Unix socket)

```bash
# terminal 1
./build/server/iodirectd --unix /tmp/iodirect.sock

# terminal 2
./build/examples/smoke_demo --unix /tmp/iodirect.sock
./build/examples/bench_latency --unix /tmp/iodirect.sock --iters 1000
```

## Run (v1 TCP remote)

```bash
./build/server/iodirectd --tcp 9701
./build/examples/smoke_demo --tcp 127.0.0.1:9701
./build/examples/bench_latency --tcp 127.0.0.1:9701 --elem-size 512
```

## API sketch

```cpp
auto store = iodirect::Store::connect_unix("/tmp/iodirect.sock");
auto slab = store.alloc(/*n_elems=*/1024, /*elem_size=*/64);
store.put(slab, /*offset=*/0, /*n=*/1, buf);
store.get(slab, 0, 1, buf);

iodirect::Portal portal(store);  // software cache in front of get/put
portal.store(slab, 7, buf);
portal.load(slab, 7, buf);
portal.sync();
store.free(slab);
```

## Emulated vs hardware-real

| Path | Status |
|------|--------|
| Host Store ↔ Unix/TCP server, in-memory slabs | **Real** in this repo |
| Portal software cache (ADSC-like) + `prefetch` / `get_batch` | **Real** (host) |
| CUDA portal | **Stub / emulated**: optional kernel touch; I/O still via host Store |
| GPU doorbell → NVMe (Tutti/BaM style) | **Not implemented** (needs driver + topology) |
| Production SCADA server / snvme | **Out of scope** |

## Protocol

Domain id: `iodirect-swap:v0`. Ops: `handshake`, `alloc`, `free`, `get`, `put`, `ping`, plus v1 `get_batch` / `put_batch`.  
Framing: fixed 32-byte header (`magic=IODR`) + payload. TCP sockets use `TCP_NODELAY`. Shared headers under `include/iodirect/protocol.hpp`.

## License

Apache-2.0. See `LICENSE` and `NOTICE`.
