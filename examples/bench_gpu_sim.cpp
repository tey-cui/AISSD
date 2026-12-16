#include "iodirect/error.hpp"
#include "iodirect/gpu_sim.hpp"
#include "iodirect/store.hpp"
#include "time.hpp"

#include <algorithm>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <memory>
#include <numeric>
#include <string>
#include <vector>

namespace {

double percentile(std::vector<uint64_t> v, double p) {
  if (v.empty()) return 0;
  std::sort(v.begin(), v.end());
  const double idx = (p / 100.0) * (v.size() - 1);
  const size_t lo = static_cast<size_t>(idx);
  const size_t hi = std::min(lo + 1, v.size() - 1);
  const double frac = idx - lo;
  return v[lo] * (1.0 - frac) + v[hi] * frac;
}

void report(const char* name, std::vector<uint64_t>& v) {
  const double avg =
      std::accumulate(v.begin(), v.end(), 0.0) / static_cast<double>(v.size());
  std::cout << std::left << std::setw(22) << name << " n=" << v.size()
            << " avg_ns=" << static_cast<uint64_t>(avg)
            << " p50_ns=" << static_cast<uint64_t>(percentile(v, 50))
            << " p99_ns=" << static_cast<uint64_t>(percentile(v, 99)) << "\n";
}

}  // namespace

int main(int argc, char** argv) {
  std::string path = "/tmp/iodirect.sock";
  std::string host;
  uint16_t port = 0;
  int iters = 500;
  uint32_t elem_size = 512;
  bool use_local = false;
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
    } else if (a == "--iters" && i + 1 < argc) {
      iters = std::stoi(argv[++i]);
    } else if (a == "--elem-size" && i + 1 < argc) {
      elem_size = static_cast<uint32_t>(std::stoul(argv[++i]));
    } else if (a == "--local") {
      use_local = true;
    } else if (a == "--cuda") {
      backend = iodirect::gpu_sim::DeviceBackend::Cuda;
    }
  }

  try {
    std::unique_ptr<iodirect::Store> store_holder;
    std::unique_ptr<iodirect::gpu_sim::GpuIoRuntime> runtime;
    iodirect::SlabHandle slab{};

    if (use_local) {
      auto local = std::make_unique<iodirect::gpu_sim::LocalSlabIoBackend>();
      auto* local_raw = local.get();
      runtime =
          std::make_unique<iodirect::gpu_sim::GpuIoRuntime>(std::move(local));
      slab = local_raw->alloc(4096, elem_size);
    } else {
      store_holder = std::make_unique<iodirect::Store>(
          host.empty() ? iodirect::Store::connect_unix(path)
                       : iodirect::Store::connect_tcp(host, port));
      runtime =
          std::make_unique<iodirect::gpu_sim::GpuIoRuntime>(*store_holder);
      slab = store_holder->alloc(4096, elem_size);
    }

    std::vector<uint8_t> buf(elem_size, 0x3c);
    runtime->start();
    backend = iodirect::gpu_sim::GpuIoRuntime::resolve_backend(backend);

    std::cout << iodirect::gpu_sim::simulation_disclaimer() << "\n";
    std::cout << "io_backend="
              << iodirect::gpu_sim::io_backend_name(runtime->io_backend())
              << " device=" << iodirect::gpu_sim::device_backend_name(backend)
              << " elem_size=" << elem_size << " iters=" << iters << "\n";

    for (int i = 0; i < 32; ++i) {
      runtime->device_put(slab, 0, 1, buf.data(), backend);
      runtime->wait_cq(1);
    }

    std::vector<uint64_t> submit_to_cq;
    std::vector<uint64_t> batch8_to_cq;
    submit_to_cq.reserve(iters);

    for (int i = 0; i < iters; ++i) {
      const uint64_t t0 = iodirect::mono_ns();
      runtime->device_put(slab, static_cast<uint64_t>(i % 1024), 1, buf.data(),
                         backend);
      runtime->wait_cq(1);
      submit_to_cq.push_back(iodirect::mono_ns() - t0);
    }

    std::vector<iodirect::gpu_sim::Sqe> batch(8);
    std::vector<std::vector<uint8_t>> bufs(8,
                                           std::vector<uint8_t>(elem_size, 0x11));
    for (int r = 0; r < iters / 8; ++r) {
      for (size_t i = 0; i < batch.size(); ++i) {
        batch[i].opcode =
            static_cast<uint32_t>(iodirect::gpu_sim::SqOpcode::Put);
        batch[i].slab_id = slab.slab_id;
        batch[i].offset_elems = static_cast<uint64_t>((r * 8 + i) % 1024);
        batch[i].n_elems = 1;
        batch[i].elem_size = elem_size;
        batch[i].buf_iova = static_cast<uint64_t>(
            reinterpret_cast<uintptr_t>(bufs[i].data()));
      }
      const uint64_t t0 = iodirect::mono_ns();
      runtime->device_submit(batch.data(), batch.size(), backend);
      runtime->wait_cq(static_cast<uint32_t>(batch.size()));
      batch8_to_cq.push_back(iodirect::mono_ns() - t0);
    }

    report("device_put+wait_cq", submit_to_cq);
    report("batch8_submit+cq", batch8_to_cq);
    const auto& st = runtime->stats();
    std::cout << "totals sqes=" << st.sqes_submitted
              << " cqes=" << st.cqes_completed
              << " submit_calls=" << st.doorbell_rings
              << " coalesce_rings=" << st.coalesce_rings << "\n";

    if (use_local) {
      runtime->local_backend()->free(slab);
    } else {
      store_holder->free(slab);
    }
    runtime->stop();
    return 0;
  } catch (const std::exception& e) {
    std::cerr << "bench_gpu_sim failed: " << e.what() << "\n";
    return 1;
  }
}
