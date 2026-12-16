#include "iodirect/error.hpp"
#include "iodirect/portal.hpp"
#include "iodirect/protocol.hpp"
#include "iodirect/store.hpp"
#include "net.hpp"
#include "session.hpp"
#include "slab_store.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#if !defined(_WIN32)
#include <unistd.h>
#endif

namespace {

int failures = 0;

void expect(bool cond, const char* msg) {
  if (!cond) {
    std::cerr << "FAIL: " << msg << "\n";
    ++failures;
  }
}

}  // namespace

int main() {
#if defined(_WIN32)
  // Prefer TCP on Windows (no AF_UNIX).
  const uint16_t port = 19701;
  iodirect::SlabStore store(64ull << 20);
  iodirect::socket_t listen_fd = iodirect::listen_tcp(port);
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
    auto client = iodirect::Store::connect_tcp("127.0.0.1", port);
#else
  const std::string sock =
      "/tmp/iodirect-test-" +
      std::to_string(
          std::chrono::steady_clock::now().time_since_epoch().count()) +
      ".sock";

  iodirect::SlabStore store(64ull << 20);
  iodirect::socket_t listen_fd = iodirect::listen_unix(sock);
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
    auto client = iodirect::Store::connect_unix(sock);
#endif
    auto slab = client.alloc(256, 32);
    expect(slab.valid(), "alloc valid");

    std::vector<uint8_t> in(32, 0), out(32, 0);
    for (int i = 0; i < 32; ++i) in[i] = static_cast<uint8_t>(i + 1);
    client.put(slab, 3, 1, in.data());
    client.get(slab, 3, 1, out.data());
    expect(out == in, "get/put roundtrip");

    iodirect::Portal portal(client, 8, 8);
    in[0] = 0x42;
    portal.store(slab, 10, in.data());
    portal.sync();
    portal.invalidate();
    portal.load(slab, 10, out.data());
    expect(out[0] == 0x42, "portal persist");

    portal.reset_stats();
    portal.load(slab, 10, out.data());
    portal.load(slab, 11, out.data());
    expect(portal.stats().hits >= 1, "portal hit");

    iodirect::Store::Transfer xf[2];
    xf[0] = {slab, 20, 1};
    xf[1] = {slab, 21, 1};
    std::vector<uint8_t> batch_in(64, 0x7e), batch_out(64, 0);
    client.put_batch(xf, 2, batch_in.data());
    client.get_batch(xf, 2, batch_out.data());
    expect(batch_out[0] == 0x7e && batch_out[32] == 0x7e, "batch roundtrip");

    portal.invalidate();
    portal.prefetch(slab, 0, 64);
    portal.reset_stats();
    portal.load(slab, 0, out.data());
    expect(portal.stats().hits >= 1, "prefetch hit");

    client.free(slab);
    expect(true, "free ok");
  } catch (const std::exception& e) {
    std::cerr << "exception: " << e.what() << "\n";
    ++failures;
  }

  done.store(true);
  server.join();
  iodirect::close_socket(listen_fd);
#if !defined(_WIN32)
  ::unlink(sock.c_str());
#endif

  if (failures == 0) {
    std::cout << "test_protocol OK\n";
    return 0;
  }
  std::cerr << failures << " failure(s)\n";
  return 1;
}
