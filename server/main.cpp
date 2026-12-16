#include "net.hpp"
#include "session.hpp"
#include "slab_store.hpp"

#include <atomic>
#include <csignal>
#include <cstdlib>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#if !defined(_WIN32)
#include <unistd.h>
#endif

namespace {

std::atomic<bool> g_stop{false};

void on_signal(int) { g_stop.store(true); }

void usage(const char* argv0) {
  std::cerr
      << "Usage: " << argv0
      << " [--tcp PORT] [--unix PATH] [--max-bytes N]\n"
#if defined(_WIN32)
      << "  Windows default: --tcp 9701 (unix sockets unavailable)\n";
#else
      << "  Default: --unix /tmp/iodirect.sock\n";
#endif
}

}  // namespace

int main(int argc, char** argv) {
  iodirect::net_global_init();

  std::string unix_path = "/tmp/iodirect.sock";
  uint16_t tcp_port = 9701;
  uint64_t max_bytes = 512ull << 20;
#if defined(_WIN32)
  bool use_unix = false;
#else
  bool use_unix = true;
  tcp_port = 0;
#endif

  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "--unix" && i + 1 < argc) {
      unix_path = argv[++i];
      use_unix = true;
      tcp_port = 0;
    } else if (a == "--tcp" && i + 1 < argc) {
      tcp_port = static_cast<uint16_t>(std::stoi(argv[++i]));
      use_unix = false;
    } else if (a == "--max-bytes" && i + 1 < argc) {
      max_bytes = std::stoull(argv[++i]);
    } else if (a == "-h" || a == "--help") {
      usage(argv[0]);
      return 0;
    } else {
      usage(argv[0]);
      return 2;
    }
  }

  std::signal(SIGINT, on_signal);
#if !defined(_WIN32)
  std::signal(SIGTERM, on_signal);
#endif

  iodirect::SlabStore store(max_bytes);
  iodirect::socket_t listen_fd = iodirect::kInvalidSocket;
  try {
    if (use_unix) {
      listen_fd = iodirect::listen_unix(unix_path);
      std::cout << "iodirectd listening on unix:" << unix_path
                << " max_bytes=" << max_bytes << std::endl;
    } else {
      listen_fd = iodirect::listen_tcp(tcp_port);
      std::cout << "iodirectd listening on tcp:0.0.0.0:" << tcp_port
                << " max_bytes=" << max_bytes << std::endl;
    }
  } catch (const std::exception& e) {
    std::cerr << "listen failed: " << e.what() << std::endl;
    return 1;
  }

  std::vector<std::thread> workers;
  while (!g_stop.load()) {
    if (!iodirect::wait_readable(listen_fd, 200)) continue;
    try {
      auto conn = iodirect::accept_conn(listen_fd);
      workers.emplace_back([c = std::move(conn), &store]() mutable {
        try {
          iodirect::serve_session(std::move(c), store);
        } catch (const std::exception& e) {
          std::cerr << "session error: " << e.what() << std::endl;
        }
      });
    } catch (const std::exception& e) {
      if (!g_stop.load()) {
        std::cerr << "accept error: " << e.what() << std::endl;
      }
    }
  }

  iodirect::close_socket(listen_fd);
#if !defined(_WIN32)
  if (use_unix) ::unlink(unix_path.c_str());
#endif
  for (auto& t : workers) {
    if (t.joinable()) t.join();
  }
  std::cout << "iodirectd stopped" << std::endl;
  return 0;
}
