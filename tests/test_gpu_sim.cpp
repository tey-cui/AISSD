#include "iodirect/error.hpp"
#include "iodirect/gpu_sim.hpp"
#include "iodirect/store.hpp"
#include "net.hpp"
#include "session.hpp"
#include "slab_store.hpp"

#include <sys/select.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace {
int failures = 0;
void expect(bool c, const char* m) {
  if (!c) {
    std::cerr << "FAIL: " << m << "\n";
    ++failures;
  }
}
}  // namespace

int main() {
  // --- Local in-process path (no server) ---
  try {
    auto local = std::make_unique<iodirect::gpu_sim::LocalSlabIoBackend>();
    auto* local_raw = local.get();
    iodirect::gpu_sim::GpuIoRuntime rt(std::move(local), 64);
    auto slab = local_raw->alloc(128, 32);
    rt.start();

    std::vector<uint8_t> in(32, 0x44), out(32, 0);
    rt.device_put(slab, 2, 1, in.data());
    rt.wait_cq(1);
    rt.device_get(slab, 2, 1, out.data());
    rt.wait_cq(1);
    expect(out[0] == 0x44, "local sim roundtrip");

    expect(sizeof(iodirect::gpu_sim::Sqe) == 64, "sqe 64B");
    expect(sizeof(iodirect::gpu_sim::Cqe) == 16, "cqe 16B");

    // Manual enqueue + coalesced submit
    iodirect::gpu_sim::Sqe sqe{};
    sqe.opcode = static_cast<uint32_t>(iodirect::gpu_sim::SqOpcode::Put);
    sqe.slab_id = slab.slab_id;
    sqe.offset_elems = 4;
    sqe.n_elems = 1;
    sqe.elem_size = 32;
    in[0] = 0x77;
    sqe.buf_iova =
        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(in.data()));
    expect(iodirect::gpu_sim::sq_enqueue(rt.queue(), sqe, nullptr), "enqueue");
    expect(iodirect::gpu_sim::sq_submit(rt.queue()) >
               0,
           "sq_submit advanced");
    rt.wait_cq(1);
    rt.device_get(slab, 4, 1, out.data());
    rt.wait_cq(1);
    expect(out[0] == 0x77, "manual coalesce path");
    expect(rt.stats().cqes_completed >= 3, "stats cqes");

    local_raw->free(slab);
    rt.stop();
  } catch (const std::exception& e) {
    std::cerr << "local exception: " << e.what() << "\n";
    ++failures;
  }

  // --- Store RPC path ---
  const std::string sock =
      "/tmp/iodirect-gpusim-" +
      std::to_string(
          std::chrono::steady_clock::now().time_since_epoch().count()) +
      ".sock";

  iodirect::SlabStore store(32ull << 20);
  int listen_fd = iodirect::listen_unix(sock);
  std::atomic<bool> done{false};
  std::thread server([&] {
    while (!done.load()) {
      fd_set rfds;
      FD_ZERO(&rfds);
      FD_SET(listen_fd, &rfds);
      timeval tv{0, 100000};
      if (::select(listen_fd + 1, &rfds, nullptr, nullptr, &tv) <= 0) continue;
      try {
        auto conn = iodirect::accept_conn(listen_fd);
        iodirect::serve_session(std::move(conn), store);
      } catch (...) {
      }
    }
  });

  try {
    auto client = iodirect::Store::connect_unix(sock);
    auto slab = client.alloc(128, 32);
    iodirect::gpu_sim::GpuIoRuntime rt(client, 64);
    rt.start();
    std::vector<uint8_t> in(32, 0x55), out(32, 0);
    rt.device_put(slab, 1, 1, in.data());
    rt.wait_cq(1);
    client.get(slab, 1, 1, out.data());
    expect(out[0] == 0x55, "store-rpc sim put");
    client.free(slab);
    rt.stop();
  } catch (const std::exception& e) {
    std::cerr << "rpc exception: " << e.what() << "\n";
    ++failures;
  }

  done.store(true);
  server.join();
  ::close(listen_fd);
  ::unlink(sock.c_str());

  if (failures == 0) {
    std::cout << "test_gpu_sim OK\n";
    return 0;
  }
  std::cerr << failures << " failure(s)\n";
  return 1;
}
