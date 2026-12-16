# Windows demo — IO Direct (simulated GPU IO)

Audience story: show **SQE → coalesced doorbell → CQ completion** without WSL, kernel modules, NVMe, or CUDA.

Default path is **in-process LocalSlab** (`windows_demo` with no args). Optional TCP talks to `iodirectd --tcp` on the same machine.

## Prerequisites

- Windows 10/11 x64
- **Visual Studio 2019 or 2022** with the *Desktop development with C++* workload
  (MSVC v142/v143, Windows SDK, and the bundled CMake), **or** standalone
  CMake >= 3.16 plus MSVC Build Tools; LLVM clang-cl also works
- C++17 (set by the project; nothing to configure)
- Winsock2 (`ws2_32`) comes with the Windows SDK; it is linked automatically
- **No** CUDA, WSL, NVMe driver or admin rights required (`-DIODIRECT_ENABLE_CUDA=OFF`)

> Verification status: this repo is developed on Linux. The Windows code paths
> (Winsock TCP instead of Unix sockets, `QueryPerformanceCounter`, no eventfd)
> were cross-compiled with MinGW-w64 and **all 8 test executables plus
> `windows_demo` / `engine_demo` / TCP `iodirectd` were run under Wine**. An
> actual MSVC build has not been run yet; if it fails, please report the first
> error line.

## Build (Visual Studio / MSVC)

From a **x64 Native Tools Command Prompt for VS** (or any shell where `cmake` and
the VS generator work), starting from a clean checkout of the PR branch:

```bat
git clone https://github.com/tey-cui/AISSD.git
cd AISSD
git checkout cursor/iodirect-prototype-v0-4ba1
cmake -S . -B build-win -G "Visual Studio 17 2022" -A x64 -DIODIRECT_ENABLE_CUDA=OFF
cmake --build build-win --config Release --parallel
```

(Use `-G "Visual Studio 16 2019"` for VS 2019.) The default target builds
everything: demos, `iodirectd.exe`, and all tests. To build only what you need:

```bat
cmake --build build-win --config Release --target windows_demo engine_demo iodirectd
```

With the Visual Studio generator, binaries land in **per-folder `Release`
directories** (the project does not set a common output dir):

| Binary | Path |
|--------|------|
| `windows_demo.exe`, `engine_demo.exe`, `gpu_sim_demo.exe`, ... | `build-win\examples\Release\` |
| `iodirectd.exe` | `build-win\server\Release\` |
| `test_*.exe` | `build-win\tests\Release\` |

(With Ninja there is no `Release` subfolder: `build-win\examples\`, etc.)

### Ninja + clang-cl (optional)

```bat
cmake -S . -B build-win -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=clang-cl -DIODIRECT_ENABLE_CUDA=OFF
cmake --build build-win
```

## Run the demos

```bat
.\build-win\examples\Release\windows_demo.exe
.\build-win\examples\Release\engine_demo.exe
```

`windows_demo` expected console narrative:

1. Banner stating **SIMULATED** (fake doorbell, not snvme/PCIe)
2. `device_put` -> SQE + `sq_submit` -> `wait_cq`
3. `device_get` verifies payload
4. Batch of 8 SQEs with **one** coalesced doorbell
5. Stats line, then `windows_demo OK`

`engine_demo` (default `--tier local`, async tiering) prints a timeline and:

```text
tier mode: async  L1=16 chunks ...
req1 (cold)         : tier_hit_chunks=0 ... stored_chunks=2 verify_failures=0
req2 (same prompt)  : tier_hit_chunks=2 ... l1_hit=2 l2_hit=0
req3 (shared prefix): tier_hit_chunks=1 ...
req4 (L1 dropped)   : tier_hit_chunks=2 ... l1_hit=0 l2_hit=2
req2 tokens == req1 tokens: yes
req4 tokens == req1 tokens: yes
```

Useful flags: `--tier none|mock|local|iodirectd`, `--tier-mode sync|async`,
`--l1-chunks N`, `--l2-latency-us N`, `--tier-chunk-tokens N`.

## Run the tests

```bat
cd build-win
ctest -C Release --output-on-failure
```

Expected: **8/8 passed** (`test_protocol`, `test_gpu_sim`, `test_engine`,
`test_tiering_l2`, `test_tiering_engine`, `test_tiering_l1`,
`test_tiering_controllers`, `test_tiering_async_engine`), roughly 5-15 s total.
The tiering tests start an in-process `iodirectd` on **TCP ports 19702-19704**
(Unix sockets are not used on Windows); allow localhost if the firewall prompts,
and make sure nothing else holds those ports. A single test:
`.\tests\Release\test_tiering_controllers.exe` (prints `... OK`, exit code 0).

## Optional: TCP localhost (still no Unix sockets)

Terminal A:

```bat
.\build-win\server\Release\iodirectd.exe --tcp 9701
```

Terminal B:

```bat
.\build-win\examples\Release\windows_demo.exe --tcp 127.0.0.1:9701
.\build-win\examples\Release\engine_demo.exe --tier iodirectd --tcp 127.0.0.1:9701
```

The second command uses the real `iodirectd` process as the L2 KV tier (same
req1..req4 table as above, plus `StoreController:` / `PrefetchController:` stats).

Unix domain sockets are **not** available on Windows builds: use `--tcp` or
`--local` (`--unix` is rejected). `iodirectd` on Windows defaults to `--tcp 9701`.

## What is / isn’t real

| Piece | On this demo |
|-------|----------------|
| `sq_enqueue` / `sq_submit` / `cq_poll` | Simulated (host memory) |
| LocalSlab data movement | In-process memcpy |
| TCP `iodirectd` | Real user-mode IPC |
| NVMe / P2P / kernel driver | **Not present** |

## Linux-only / not covered on Windows

- `--unix PATH` sockets (`iodirectd --unix`, `engine_demo --unix`) - POSIX only
- CUDA portal stubs (`-DIODIRECT_ENABLE_CUDA=ON`) - not part of the Windows story
- No real GPU, NVMe, P2P DMA, Tutti/snvme kernel path; `gpu_sim` is a host-memory
  simulation on every OS, and `KvPageManager` is a host stub, **not** CUDA VMM
- Sanitizer builds (TSAN/ASAN) used by the developers are Linux g++/clang only

## Troubleshoot

- Wrong path / "file not found" for `.exe`: with the VS generator it is `build-win\\<dir>\\Release\\...` (see table above)
- `ws2_32` link errors → ensure Windows SDK is installed with VS
- Firewall prompt on TCP → allow localhost or stick to `--local`
- Test port in use (19702-19704) → close the other process and rerun
- Antivirus locking `build-win` → exclude the folder or rebuild
