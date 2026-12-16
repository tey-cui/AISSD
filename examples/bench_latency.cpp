#include "iodirect/error.hpp"
#include "iodirect/portal.hpp"
#include "iodirect/store.hpp"
#include "time.hpp"

#include <algorithm>
#include <cstdint>
#include <iomanip>
#include <iostream>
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

}  // namespace

int main(int argc, char** argv) {
  std::string path = "/tmp/iodirect.sock";
  std::string host;
  uint16_t port = 0;
  int iters = 1000;
  uint32_t elem_size = 512;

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
    }
  }

  try {
    iodirect::Store store = host.empty()
                                ? iodirect::Store::connect_unix(path)
                                : iodirect::Store::connect_tcp(host, port);

    auto slab = store.alloc(4096, elem_size);
    std::vector<uint8_t> buf(elem_size, 0x5a);

    // Warmup
    for (int i = 0; i < 50; ++i) {
      store.put(slab, 0, 1, buf.data());
      store.get(slab, 0, 1, buf.data());
    }

    std::vector<uint64_t> put_ns;
    std::vector<uint64_t> get_ns;
    std::vector<uint64_t> ping_ns;
    put_ns.reserve(iters);
    get_ns.reserve(iters);
    ping_ns.reserve(iters);

    for (int i = 0; i < iters; ++i) {
      uint64_t t0 = iodirect::mono_ns();
      store.put(slab, static_cast<uint64_t>(i % 1024), 1, buf.data());
      put_ns.push_back(iodirect::mono_ns() - t0);

      t0 = iodirect::mono_ns();
      store.get(slab, static_cast<uint64_t>(i % 1024), 1, buf.data());
      get_ns.push_back(iodirect::mono_ns() - t0);

      t0 = iodirect::mono_ns();
      (void)store.ping();
      ping_ns.push_back(iodirect::mono_ns() - t0);
    }

    // Portal path: first miss then hits
    iodirect::Portal portal(store, 64, 16);
    std::vector<uint64_t> portal_miss;
    std::vector<uint64_t> portal_hit;
    for (int i = 0; i < 64; ++i) {
      uint64_t t0 = iodirect::mono_ns();
      portal.load(slab, static_cast<uint64_t>(i * 16), buf.data());
      portal_miss.push_back(iodirect::mono_ns() - t0);
    }
    for (int i = 0; i < iters; ++i) {
      uint64_t t0 = iodirect::mono_ns();
      portal.load(slab, static_cast<uint64_t>((i % 64) * 16), buf.data());
      portal_hit.push_back(iodirect::mono_ns() - t0);
    }

    // Prefetch batch: one RPC for many lines
    iodirect::Portal portal2(store, 128, 16);
    std::vector<uint64_t> prefetch_ns;
    for (int r = 0; r < 20; ++r) {
      portal2.invalidate();
      uint64_t t0 = iodirect::mono_ns();
      portal2.prefetch(slab, 0, 16 * 32);  // 32 lines
      prefetch_ns.push_back(iodirect::mono_ns() - t0);
    }
    portal.sync_batched();
    store.free(slab);

    auto report = [](const char* name, std::vector<uint64_t>& v) {
      const double avg =
          std::accumulate(v.begin(), v.end(), 0.0) / static_cast<double>(v.size());
      std::cout << std::left << std::setw(14) << name << " n=" << v.size()
                << " avg_ns=" << static_cast<uint64_t>(avg)
                << " p50_ns=" << static_cast<uint64_t>(percentile(v, 50))
                << " p99_ns=" << static_cast<uint64_t>(percentile(v, 99))
                << "\n";
    };

    std::cout << "transport=" << (host.empty() ? "unix" : "tcp")
              << " elem_size=" << elem_size << " iters=" << iters << "\n";
    std::cout << "portal_backend=" << iodirect::Portal::backend_name() << "\n";
    report("put", put_ns);
    report("get", get_ns);
    report("ping", ping_ns);
    report("portal_miss", portal_miss);
    report("portal_hit", portal_hit);
    report("prefetch32", prefetch_ns);
    return 0;
  } catch (const std::exception& e) {
    std::cerr << "bench failed: " << e.what() << "\n";
    return 1;
  }
}
