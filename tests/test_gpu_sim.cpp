#include "iodirect/error.hpp"
#include "iodirect/gpu_sim.hpp"
#include "iodirect/store.hpp"
#include "net.hpp"
#include "session.hpp"
#include "slab_store.hpp"

#include <atomic>
#include <chrono>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#if !defined(_WIN32)
#include <unistd.h>
#endif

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
  // --- Local in-process path (primary Windows story) ---
  try {
    auto rt = iodirect::gpu_sim::GpuIoRuntime::create_local();
    auto* local = rt->local_backend();
    auto slab = local->alloc(128, 32);
    rt->start();
    expect(rt->inline_drain(), "inline drain default");
    expect(sizeof(iodirect::gpu_sim::Sqe) == 64, "sqe 64B");
    expect(sizeof(iodirect::gpu_sim::Cqe) == 16, "cqe 16B");

    std::vector<uint8_t> in(32, 0x44), out(32, 0);
    rt->device_put(slab, 2, 1, in.data());
    rt->wait_cq(1);
    rt->device_get(slab, 2, 1, out.data());
    rt->wait_cq(1);
    expect(out[0] == 0x44, "local sim roundtrip");

    // Batch + coalesce
    std::vector<iodirect::gpu_sim::Sqe> batch(4);
    std::vector<std::vector<uint8_t>> bufs(4, std::vector<uint8_t>(32, 0x1));
    for (size_t i = 0; i < batch.size(); ++i) {
      bufs[i][0] = static_cast<uint8_t>(0x10 + i);
      batch[i].opcode =
          static_cast<uint32_t>(iodirect::gpu_sim::SqOpcode::Put);
      batch[i].slab_id = slab.slab_id;
      batch[i].offset_elems = 10 + i;
      batch[i].n_elems = 1;
      batch[i].elem_size = 32;
      batch[i].buf_iova =
          static_cast<uint64_t>(reinterpret_cast<uintptr_t>(bufs[i].data()));
    }
    rt->device_submit(batch.data(), batch.size());
    rt->wait_cq(static_cast<uint32_t>(batch.size()));
    expect(rt->stats().doorbell_rings >= 1, "submit counted");
    expect(rt->stats().coalesce_rings >= 1, "coalesce counted");

    local->free(slab);
    rt->stop();
  } catch (const std::exception& e) {
    std::cerr << "local exception: " << e.what() << "\n";
    ++failures;
  }

  // --- Store RPC path ---
#if defined(_WIN32)
  const uint16_t port = 19702;
  iodirect::SlabStore store(32ull << 20);
  iodirect::socket_t listen_fd = iodirect::listen_tcp(port);
#else
  const std::string sock =
      "/tmp/iodirect-gpusim-" +
      std::to_string(
          std::chrono::steady_clock::now().time_since_epoch().count()) +
      ".sock";
  iodirect::SlabStore store(32ull << 20);
  iodirect::socket_t listen_fd = iodirect::listen_unix(sock);
#endif

  std::atomic<bool> done{false};
  std::thread server([&] {
    while (!done.load()) {
      if (!iodirect::wait_readable(listen_fd, 100)) continue;
      try {
        auto conn = iodirect::accept_conn(listen_fd);
        iodirect::serve_session(std::move(conn), store);
      } catch (...) {
      }
    }
  });

  try {
#if defined(_WIN32)
    auto client = iodirect::Store::connect_tcp("127.0.0.1", port);
#else
    auto client = iodirect::Store::connect_unix(sock);
#endif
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
  iodirect::close_socket(listen_fd);
#if !defined(_WIN32)
  ::unlink(sock.c_str());
#endif

  if (failures == 0) {
    std::cout << "test_gpu_sim OK\n";
    return 0;
  }
  std::cerr << failures << " failure(s)\n";
  return 1;
}
