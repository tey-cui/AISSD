#include "iodirect/cuda_stub.hpp"
#include "iodirect/error.hpp"
#include "iodirect/portal.hpp"
#include "iodirect/store.hpp"

#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

int main(int argc, char** argv) {
  std::string path = "/tmp/iodirect.sock";
  std::string host;
  uint16_t port = 0;

  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "--unix" && i + 1 < argc) {
      path = argv[++i];
    } else if (a == "--tcp" && i + 1 < argc) {
      // host:port
      const std::string hp = argv[++i];
      const auto colon = hp.find(':');
      if (colon == std::string::npos) {
        std::cerr << "expected --tcp host:port\n";
        return 2;
      }
      host = hp.substr(0, colon);
      port = static_cast<uint16_t>(std::stoi(hp.substr(colon + 1)));
    } else if (a == "-h" || a == "--help") {
      std::cerr << "Usage: " << argv[0]
                << " [--unix PATH | --tcp HOST:PORT]\n";
      return 0;
    }
  }

  try {
    iodirect::Store store = host.empty()
                                ? iodirect::Store::connect_unix(path)
                                : iodirect::Store::connect_tcp(host, port);

    constexpr uint32_t kElem = 64;
    constexpr uint64_t kN = 1024;
    auto slab = store.alloc(kN, kElem);
    std::cout << "alloc slab_id=" << slab.slab_id
              << " bytes=" << slab.capacity_bytes() << "\n";

    std::vector<uint8_t> pattern(kElem);
    for (uint32_t i = 0; i < kElem; ++i) pattern[i] = static_cast<uint8_t>(i);

    iodirect::Portal portal(store, /*cache_lines=*/16, /*line_elems=*/32);
    for (uint64_t i = 0; i < 128; ++i) {
      pattern[0] = static_cast<uint8_t>(i & 0xff);
      portal.store(slab, i, pattern.data());
    }
    portal.sync();

    std::vector<uint8_t> got(kElem);
    for (uint64_t i = 0; i < 128; ++i) {
      portal.load(slab, i, got.data());
      if (got[0] != static_cast<uint8_t>(i & 0xff)) {
        std::cerr << "mismatch at elem " << i << "\n";
        return 1;
      }
    }

    // Direct store path (bypass portal)
    pattern[0] = 0xAB;
    store.put(slab, 200, 1, pattern.data());
    store.get(slab, 200, 1, got.data());
    if (got[0] != 0xAB) {
      std::cerr << "direct get/put mismatch\n";
      return 1;
    }

    const auto [rtt, hint] = store.ping();
    std::cout << "ping rtt_ns=" << rtt << " server_hint_ns=" << hint << "\n";
    std::cout << "portal backend=" << iodirect::Portal::backend_name() << "\n";
    std::cout << "portal hits=" << portal.stats().hits
              << " misses=" << portal.stats().misses
              << " flushes=" << portal.stats().flushes << "\n";
    std::cout << "cuda_stub_available="
              << (iodirect::cuda_stub::device_available() ? "yes" : "no")
              << "\n";

    // v1 batch + prefetch
    iodirect::Store::Transfer xf[2] = {{slab, 50, 1}, {slab, 51, 1}};
    std::vector<uint8_t> bin(kElem * 2, 0x11), bout(kElem * 2, 0);
    store.put_batch(xf, 2, bin.data());
    store.get_batch(xf, 2, bout.data());
    if (bout[0] != 0x11) {
      std::cerr << "batch mismatch\n";
      return 1;
    }
    portal.invalidate();
    portal.prefetch(slab, 0, 64);
    portal.load(slab, 0, got.data());

    store.free(slab);
    std::cout << "smoke_demo OK\n";
    return 0;
  } catch (const iodirect::Error& e) {
    std::cerr << "error: " << e.what() << "\n";
    return 1;
  } catch (const std::exception& e) {
    std::cerr << "fatal: " << e.what() << "\n";
    return 1;
  }
}
