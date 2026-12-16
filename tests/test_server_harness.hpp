#pragma once

// In-process iodirectd for tests: Unix socket on POSIX, TCP loopback on Windows.

#include "iodirect/store.hpp"
#include "net.hpp"
#include "session.hpp"
#include "slab_store.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <string>
#include <thread>

#if !defined(_WIN32)
#include <unistd.h>
#endif

namespace iodirect {
namespace test {

class ServerHarness {
 public:
  explicit ServerHarness(uint16_t port) : port_(port), store_(64ull << 20) {
#if defined(_WIN32)
    listen_fd_ = iodirect::listen_tcp(port_);
#else
    sock_ = "/tmp/iodirect-tier-test-" +
            std::to_string(
                std::chrono::steady_clock::now().time_since_epoch().count()) +
            ".sock";
    listen_fd_ = iodirect::listen_unix(sock_);
#endif
    thread_ = std::thread([this] {
      while (!done_.load()) {
        if (!iodirect::wait_readable(listen_fd_, 100)) continue;
        try {
          auto conn = iodirect::accept_conn(listen_fd_);
          iodirect::serve_session(std::move(conn), store_);
        } catch (...) {
        }
      }
    });
  }
  ~ServerHarness() {
    done_.store(true);
    thread_.join();
    iodirect::close_socket(listen_fd_);
#if !defined(_WIN32)
    ::unlink(sock_.c_str());
#endif
  }
  iodirect::Store connect() {
#if defined(_WIN32)
    return iodirect::Store::connect_tcp("127.0.0.1", port_);
#else
    return iodirect::Store::connect_unix(sock_);
#endif
  }
  uint64_t server_used_bytes() const { return store_.used_bytes(); }

 private:
  uint16_t port_;
  iodirect::SlabStore store_;
  iodirect::socket_t listen_fd_{};
  std::string sock_;
  std::atomic<bool> done_{false};
  std::thread thread_;
};


}  // namespace test
}  // namespace iodirect
