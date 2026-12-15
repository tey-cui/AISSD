# Windows demo — IO Direct (simulated GPU IO)

Audience story: show **SQE → coalesced doorbell → CQ completion** without WSL, kernel modules, NVMe, or CUDA.

Default path is **in-process LocalSlab** (`windows_demo` with no args). Optional TCP talks to `iodirectd --tcp` on the same machine.

## Prerequisites

- Windows 10/11
- CMake ≥ 3.16
- Visual Studio 2019+ with **Desktop development with C++** (MSVC), **or** LLVM clang-cl
- No CUDA required

> This cloud agent builds/tests on Linux. The sources are written for MSVC/clang-cl; please run the steps below on a Windows box to confirm.

## Build (Visual Studio / MSVC)

From a **x64 Native Tools** Developer PowerShell / CMD:

```bat
cd path\to\AISSD
cmake -S . -B build-win -G "Visual Studio 17 2022" -A x64 -DIODIRECT_ENABLE_CUDA=OFF
cmake --build build-win --config Release
```

Binaries land under `build-win\Release\` (or `build-win\examples\Release\` depending on generator layout). Look for:

- `windows_demo.exe`
- `gpu_sim_demo.exe`
- `iodirectd.exe` (TCP server; optional)

### Ninja + clang-cl (optional)

```bat
cmake -S . -B build-win -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=clang-cl -DIODIRECT_ENABLE_CUDA=OFF
cmake --build build-win
```

## Run (recommended)

```bat
.\build-win\Release\windows_demo.exe
```

or if nested:

```bat
.\build-win\examples\Release\windows_demo.exe
```

Expected console narrative:

1. Banner stating **SIMULATED** (fake doorbell, not snvme/PCIe)
2. `device_put` → SQE + `sq_submit` → `wait_cq`
3. `device_get` verifies payload
4. Batch of 8 SQEs with **one** coalesced doorbell
5. Stats line + `windows_demo OK`

## Optional: TCP localhost (still no Unix sockets)

Terminal A:

```bat
.\iodirectd.exe --tcp 9701
```

Terminal B:

```bat
.\windows_demo.exe --tcp 127.0.0.1:9701
```

Unix domain sockets are **not** available on Windows builds; use `--tcp` or `--local`.

## What is / isn’t real

| Piece | On this demo |
|-------|----------------|
| `sq_enqueue` / `sq_submit` / `cq_poll` | Simulated (host memory) |
| LocalSlab data movement | In-process memcpy |
| TCP `iodirectd` | Real user-mode IPC |
| NVMe / P2P / kernel driver | **Not present** |

## Troubleshoot

- `ws2_32` link errors → ensure Windows SDK is installed with VS
- Firewall prompt on TCP → allow localhost or stick to `--local`
- Antivirus locking `build-win` → exclude the folder or rebuild
