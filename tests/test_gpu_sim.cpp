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

    std::vector<uint8_t> in(32, 0x44), out(32, 0);
    rt.device_put(slab, 2, 1, in.data(),
                 iodirect::gpu_sim::DeviceBackend::CpuEmulator);
    rt.wait_cq(1);
    client.get(slab, 2, 1, out.data());
    expect(out[0] == 0x44, "sim put visible");

    client.put(slab, 3, 1, in.data());
    out.assign(32, 0);
    rt.device_get(slab, 3, 1, out.data(),
                 iodirect::gpu_sim::DeviceBackend::CpuEmulator);
    rt.wait_cq(1);
    expect(out[0] == 0x44, "sim get");

    // Direct queue API: enqueue + doorbell + poll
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
    iodirect::gpu_sim::ring_doorbell(rt.queue());
    rt.wait_cq(1);
    client.get(slab, 4, 1, out.data());
    expect(out[0] == 0x77, "manual doorbell path");

    expect(rt.stats().cqes_completed >= 3, "stats cqes");
    client.free(slab);
    rt.stop();
  } catch (const std::exception& e) {
    std::cerr << "exception: " << e.what() << "\n";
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
