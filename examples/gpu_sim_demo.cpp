#include "iodirect/error.hpp"
#include "iodirect/gpu_sim.hpp"
#include "iodirect/store.hpp"

#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

int main(int argc, char** argv) {
  std::string path = "/tmp/iodirect.sock";
  std::string host;
  uint16_t port = 0;
  auto backend = iodirect::gpu_sim::DeviceBackend::CpuEmulator;

  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "--unix" && i + 1 < argc) {
      path = argv[++i];
    } else if (a == "--tcp" && i + 1 < argc) {
      const std::string hp = argv[++i];
      const auto colon = hp.find(':');
      host = hp.substr(0, colon);
      port = static_cast<uint16_t>(std::stoi(hp.substr(colon + 1)));
    } else if (a == "--cuda") {
      backend = iodirect::gpu_sim::DeviceBackend::Cuda;
    } else if (a == "-h" || a == "--help") {
      std::cerr << "Usage: " << argv[0]
                << " [--unix PATH | --tcp HOST:PORT] [--cuda]\n";
      return 0;
    }
  }

  try {
    auto store = host.empty() ? iodirect::Store::connect_unix(path)
                              : iodirect::Store::connect_tcp(host, port);

    constexpr uint32_t kElem = 64;
    constexpr uint64_t kN = 256;
    auto slab = store.alloc(kN, kElem);

    iodirect::gpu_sim::GpuIoRuntime runtime(store, /*depth=*/128);
    runtime.start();

    backend = iodirect::gpu_sim::GpuIoRuntime::resolve_backend(backend);
    std::cout << "disclaimer: " << iodirect::gpu_sim::simulation_disclaimer()
              << "\n";
    std::cout << "device_backend: "
              << iodirect::gpu_sim::device_backend_name(backend) << "\n";
    std::cout << "cuda_kernels_available: "
              << (iodirect::gpu_sim::GpuIoRuntime::cuda_kernels_available()
                      ? "yes"
                      : "no")
              << "\n";

    // Seed remote slab via host Store, then device-GET into a buffer.
    std::vector<uint8_t> seed(kElem, 0);
    seed[0] = 0xA5;
    store.put(slab, 0, 1, seed.data());

    std::vector<uint8_t> got(kElem, 0);
    runtime.device_get(slab, 0, 1, got.data(), backend);
    const uint32_t n1 = runtime.wait_cq(1);
    if (n1 < 1 || got[0] != 0xA5) {
      std::cerr << "device get failed or data mismatch\n";
      return 1;
    }
    std::cout << "device_get -> CQ ok (cid polled via wait_cq)\n";

    // Device-PUT then verify with host get.
    std::vector<uint8_t> putbuf(kElem, 0);
    putbuf[0] = 0x5A;
    runtime.device_put(slab, 1, 1, putbuf.data(), backend);
    runtime.wait_cq(1);
    store.get(slab, 1, 1, got.data());
    if (got[0] != 0x5A) {
      std::cerr << "device put not visible via host get\n";
      return 1;
    }
    std::cout << "device_put -> CQ ok; host get matches\n";

    // Batch: several SQEs, one doorbell (Tutti-like).
    std::vector<iodirect::gpu_sim::Sqe> batch(8);
    std::vector<std::vector<uint8_t>> bufs(8, std::vector<uint8_t>(kElem, 0));
    for (size_t i = 0; i < batch.size(); ++i) {
      bufs[i][0] = static_cast<uint8_t>(0x10 + i);
      batch[i].opcode =
          static_cast<uint32_t>(iodirect::gpu_sim::SqOpcode::Put);
      batch[i].slab_id = slab.slab_id;
      batch[i].offset_elems = 10 + i;
      batch[i].n_elems = 1;
      batch[i].elem_size = kElem;
      batch[i].buf_iova =
          static_cast<uint64_t>(reinterpret_cast<uintptr_t>(bufs[i].data()));
    }
    runtime.device_submit(batch.data(), batch.size(), backend);
    runtime.wait_cq(static_cast<uint32_t>(batch.size()));
    for (size_t i = 0; i < batch.size(); ++i) {
      store.get(slab, 10 + i, 1, got.data());
      if (got[0] != static_cast<uint8_t>(0x10 + i)) {
        std::cerr << "batch put mismatch at " << i << "\n";
        return 1;
      }
    }
    std::cout << "batch device_submit (8 SQEs, 1 doorbell) -> CQ ok\n";

    const auto& st = runtime.stats();
    std::cout << "stats sqes=" << st.sqes_submitted
              << " cqes=" << st.cqes_completed
              << " doorbells=" << st.doorbell_rings
              << " drain_batches=" << st.drain_batches
              << " bytes=" << st.bytes_moved << "\n";

    store.free(slab);
    runtime.stop();
    std::cout << "gpu_sim_demo OK\n";
    return 0;
  } catch (const std::exception& e) {
    std::cerr << "error: " << e.what() << "\n";
    return 1;
  }
}
