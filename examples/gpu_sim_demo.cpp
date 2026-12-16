#include "iodirect/error.hpp"
#include "iodirect/gpu_sim.hpp"
#include "iodirect/store.hpp"

#include <cstdint>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

int main(int argc, char** argv) {
  std::string path = "/tmp/iodirect.sock";
  std::string host;
  uint16_t port = 0;
  // Default to local slab (portable Windows story; no server required).
  bool use_local = true;
  bool transport_set = false;
  auto backend = iodirect::gpu_sim::DeviceBackend::CpuEmulator;

  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "--unix" && i + 1 < argc) {
      path = argv[++i];
      use_local = false;
      transport_set = true;
    } else if (a == "--tcp" && i + 1 < argc) {
      const std::string hp = argv[++i];
      const auto colon = hp.find(':');
      host = hp.substr(0, colon);
      port = static_cast<uint16_t>(std::stoi(hp.substr(colon + 1)));
      use_local = false;
      transport_set = true;
    } else if (a == "--local") {
      use_local = true;
      transport_set = true;
    } else if (a == "--cuda") {
      backend = iodirect::gpu_sim::DeviceBackend::Cuda;
    } else if (a == "-h" || a == "--help") {
      std::cerr << "Usage: " << argv[0]
                << " [--local | --unix PATH | --tcp HOST:PORT] [--cuda]\n"
                << "  Default: --local\n";
      return 0;
    }
  }
  (void)transport_set;

  try {
    constexpr uint32_t kElem = 64;
    constexpr uint64_t kN = 256;

    std::unique_ptr<iodirect::gpu_sim::GpuIoRuntime> runtime;
    iodirect::SlabHandle slab{};
    std::unique_ptr<iodirect::Store> store_holder;

    if (use_local) {
      auto local = std::make_unique<iodirect::gpu_sim::LocalSlabIoBackend>();
      auto* local_raw = local.get();
      runtime = std::make_unique<iodirect::gpu_sim::GpuIoRuntime>(std::move(local),
                                                                  128);
      slab = local_raw->alloc(kN, kElem);
    } else {
      store_holder = std::make_unique<iodirect::Store>(
          host.empty() ? iodirect::Store::connect_unix(path)
                       : iodirect::Store::connect_tcp(host, port));
      runtime = std::make_unique<iodirect::gpu_sim::GpuIoRuntime>(*store_holder,
                                                                  128);
      slab = store_holder->alloc(kN, kElem);
    }

    runtime->start();
    backend = iodirect::gpu_sim::GpuIoRuntime::resolve_backend(backend);

    std::cout << "disclaimer: " << iodirect::gpu_sim::simulation_disclaimer()
              << "\n";
    std::cout << "io_backend: "
              << iodirect::gpu_sim::io_backend_name(runtime->io_backend())
              << "\n";
    std::cout << "device_backend: "
              << iodirect::gpu_sim::device_backend_name(backend) << "\n";
    std::cout << "primitives: sq_enqueue / sq_submit(coalesce) / cq_poll\n";
    std::cout << "sqe_bytes=" << iodirect::gpu_sim::kSqeBytes
              << " cqe_bytes=" << iodirect::gpu_sim::kCqeBytes << "\n";

    std::vector<uint8_t> seed(kElem, 0), got(kElem, 0);
    seed[0] = 0xA5;
    runtime->device_put(slab, 0, 1, seed.data(), backend);
    runtime->wait_cq(1);
    runtime->device_get(slab, 0, 1, got.data(), backend);
    runtime->wait_cq(1);
    if (got[0] != 0xA5) {
      std::cerr << "roundtrip mismatch\n";
      return 1;
    }
    std::cout << "device put/get -> CQ ok\n";

    // Batch: many SQEs, one sq_submit (coalesced doorbell).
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
    runtime->device_submit(batch.data(), batch.size(), backend);
    runtime->wait_cq(static_cast<uint32_t>(batch.size()));
    for (size_t i = 0; i < batch.size(); ++i) {
      runtime->device_get(slab, 10 + i, 1, got.data(), backend);
      runtime->wait_cq(1);
      if (got[0] != static_cast<uint8_t>(0x10 + i)) {
        std::cerr << "batch mismatch at " << i << "\n";
        return 1;
      }
    }
    std::cout << "batch 8 SQEs / 1 sq_submit -> CQ ok\n";

    const auto& st = runtime->stats();
    std::cout << "stats sqes=" << st.sqes_submitted
              << " cqes=" << st.cqes_completed
              << " submit_calls=" << st.doorbell_rings
              << " coalesce_rings=" << st.coalesce_rings
              << " bytes=" << st.bytes_moved << "\n";

    if (use_local) {
      runtime->local_backend()->free(slab);
    } else {
      store_holder->free(slab);
    }
    runtime->stop();
    std::cout << "gpu_sim_demo OK\n";
    return 0;
  } catch (const std::exception& e) {
    std::cerr << "error: " << e.what() << "\n";
    return 1;
  }
}
