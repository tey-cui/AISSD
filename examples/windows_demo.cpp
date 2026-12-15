// Windows-first audience demo of the Tutti/BaM-like simulated GPU IO path.
// Default: in-process LocalSlab (no server, no WSL, no NVMe/kernel).
// Optional: --tcp 127.0.0.1:9701 against iodirectd --tcp 9701.

#include "iodirect/error.hpp"
#include "iodirect/gpu_sim.hpp"
#include "iodirect/store.hpp"

#include <cstdint>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

namespace {

void print_banner() {
  std::cout
      << "============================================================\n"
      << " IO Direct — Windows demo (SIMULATED GPU-initiated IO)\n"
      << "============================================================\n"
      << iodirect::gpu_sim::simulation_disclaimer() << "\n\n"
      << "What you will see (BaM/Tutti control-plane shape):\n"
      << "  1) device threads: sq_enqueue (64B SQE)\n"
      << "  2) device:         sq_submit  (coalesced fake doorbell)\n"
      << "  3) host simulator: drain SQ → LocalSlab memcpy → post CQE\n"
      << "  4) device:         cq_poll / wait_cq (phase + CID)\n\n";
}

}  // namespace

int main(int argc, char** argv) {
  bool use_tcp = false;
  std::string host = "127.0.0.1";
  uint16_t port = 9701;

  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "--tcp" && i + 1 < argc) {
      use_tcp = true;
      const std::string hp = argv[++i];
      const auto colon = hp.find(':');
      if (colon == std::string::npos) {
        std::cerr << "expected --tcp host:port\n";
        return 2;
      }
      host = hp.substr(0, colon);
      port = static_cast<uint16_t>(std::stoi(hp.substr(colon + 1)));
    } else if (a == "--local") {
      use_tcp = false;
    } else if (a == "-h" || a == "--help") {
      std::cerr << "Usage: " << argv[0] << " [--local | --tcp HOST:PORT]\n"
                << "  Default: --local (recommended on Windows)\n";
      return 0;
    }
  }

  print_banner();

  try {
    constexpr uint32_t kElem = 64;
    constexpr uint64_t kN = 128;

    std::unique_ptr<iodirect::Store> store;
    std::unique_ptr<iodirect::gpu_sim::GpuIoRuntime> rt;
    iodirect::SlabHandle slab{};

    if (use_tcp) {
      store = std::make_unique<iodirect::Store>(
          iodirect::Store::connect_tcp(host, port));
      rt = std::make_unique<iodirect::gpu_sim::GpuIoRuntime>(*store);
      slab = store->alloc(kN, kElem);
      std::cout << "io_backend: store-rpc tcp://" << host << ":" << port << "\n";
    } else {
      rt = iodirect::gpu_sim::GpuIoRuntime::create_local();
      slab = rt->local_backend()->alloc(kN, kElem);
      std::cout << "io_backend: "
                << iodirect::gpu_sim::io_backend_name(rt->io_backend()) << "\n";
      std::cout << "inline_drain: " << (rt->inline_drain() ? "yes" : "no")
                << "\n";
    }

    rt->start();
    std::cout << "device_backend: "
              << iodirect::gpu_sim::device_backend_name(
                     iodirect::gpu_sim::DeviceBackend::CpuEmulator)
              << "\n";
    std::cout << "queue depth=" << rt->queue()->depth
              << " sqe=" << iodirect::gpu_sim::kSqeBytes << "B"
              << " cqe=" << iodirect::gpu_sim::kCqeBytes << "B\n\n";

    std::vector<uint8_t> pattern(kElem, 0), got(kElem, 0);
    pattern[0] = 0xC0;
    pattern[1] = 0xDE;

    std::cout << "[step] device_put  → sq_enqueue + sq_submit + wait_cq\n";
    rt->device_put(slab, 0, 1, pattern.data());
    const uint32_t n1 = rt->wait_cq(1);
    std::cout << "       completions=" << n1 << " OK\n";

    std::cout << "[step] device_get  → verify payload via CQ path\n";
    rt->device_get(slab, 0, 1, got.data());
    rt->wait_cq(1);
    if (got[0] != 0xC0 || got[1] != 0xDE) {
      std::cerr << "payload mismatch\n";
      return 1;
    }
    std::cout << "       data matches 0xC0DE OK\n";

    std::cout << "[step] batch submit 8 SQEs, one coalesced doorbell\n";
    std::vector<iodirect::gpu_sim::Sqe> batch(8);
    std::vector<std::vector<uint8_t>> bufs(8, std::vector<uint8_t>(kElem, 0));
    for (size_t i = 0; i < batch.size(); ++i) {
      bufs[i][0] = static_cast<uint8_t>(i + 1);
      batch[i].opcode =
          static_cast<uint32_t>(iodirect::gpu_sim::SqOpcode::Put);
      batch[i].slab_id = slab.slab_id;
      batch[i].offset_elems = 10 + i;
      batch[i].n_elems = 1;
      batch[i].elem_size = kElem;
      batch[i].buf_iova =
          static_cast<uint64_t>(reinterpret_cast<uintptr_t>(bufs[i].data()));
    }
    rt->device_submit(batch.data(), batch.size());
    rt->wait_cq(static_cast<uint32_t>(batch.size()));
    std::cout << "       batch CQ OK\n\n";

    const auto& st = rt->stats();
    std::cout << "stats: sqes=" << st.sqes_submitted
              << " cqes=" << st.cqes_completed
              << " submit_calls=" << st.doorbell_rings
              << " coalesce_rings=" << st.coalesce_rings
              << " bytes=" << st.bytes_moved << "\n";
    std::cout << "\nDemo complete. This was SIMULATED (no NVMe/kernel).\n";
    std::cout << "windows_demo OK\n";

    if (use_tcp) {
      store->free(slab);
    } else {
      rt->local_backend()->free(slab);
    }
    rt->stop();
    return 0;
  } catch (const std::exception& e) {
    std::cerr << "error: " << e.what() << "\n";
    return 1;
  }
}
