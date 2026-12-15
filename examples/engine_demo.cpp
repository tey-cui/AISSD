// End-to-end vLLM-like engine demo on the IO Direct gpu_sim path.
// Prefill stores KV via LocalSlab QueuePair; decode loads KV the same way.
// No GPU weights, no Tutti/snvme — stub compute + simulated SQ/CQ.

#include "iodirect/engine/engine.hpp"
#include "iodirect/gpu_sim.hpp"

#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

namespace {

void print_banner() {
  std::cout
      << "============================================================\n"
      << " IO Direct — vLLM-like engine demo (SIMULATED KV IO)\n"
      << "============================================================\n"
      << iodirect::gpu_sim::simulation_disclaimer() << "\n\n"
      << "IO connector: KvIoConnector → gpu_sim QueuePair → LocalSlab\n"
      << "  load_kv_blocks / store_kv_blocks  (not Portal RPC)\n"
      << "Compute: FakeModel (no weights; deterministic fake logits)\n\n";
}

void print_timeline(const iodirect::engine::EngineResult& r) {
  std::cout << "---- timeline (engine ↔ IO) ----\n";
  uint32_t i = 0;
  for (const auto& ev : r.timeline) {
    std::cout << "[" << i++ << "] " << iodirect::engine::phase_name(ev.phase);
    if (ev.t_ns > 0) {
      std::cout << "  " << ev.t_ns << " ns";
    }
    std::cout << "\n    " << ev.detail << "\n";
  }
}

}  // namespace

int main(int argc, char** argv) {
  uint32_t prompt_len = 24;
  uint32_t max_new = 4;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "--prompt-len" && i + 1 < argc) {
      prompt_len = static_cast<uint32_t>(std::stoul(argv[++i]));
    } else if (a == "--max-new" && i + 1 < argc) {
      max_new = static_cast<uint32_t>(std::stoul(argv[++i]));
    } else if (a == "--help" || a == "-h") {
      std::cout << "Usage: engine_demo [--prompt-len N] [--max-new N]\n";
      return 0;
    }
  }

  print_banner();

  iodirect::engine::ModelConfig cfg;
  cfg.num_layers = 2;
  cfg.num_kv_heads = 4;
  cfg.head_dim = 8;
  cfg.block_size = 16;
  cfg.max_blocks = 64;
  cfg.vocab_size = 128;

  std::vector<uint32_t> prompt(prompt_len);
  for (uint32_t i = 0; i < prompt_len; ++i) prompt[i] = (i * 3u + 1u) % 100u;

  std::cout << "config: block_size=" << cfg.block_size
            << " block_bytes=" << iodirect::engine::block_bytes(cfg)
            << " prompt_len=" << prompt_len << " max_new=" << max_new << "\n\n";

  iodirect::engine::Engine engine(cfg);
  const auto result = engine.run(prompt, max_new);

  print_timeline(result);

  std::cout << "\n---- summary ----\n";
  std::cout << "blocks_used=" << result.blocks_used
            << " io_ops=" << result.io_ops
            << " store_bytes=" << result.io_store_bytes
            << " load_bytes=" << result.io_load_bytes << "\n";
  std::cout << "output_tokens:";
  for (uint32_t t : result.output_tokens) std::cout << " " << t;
  std::cout << "\n";

  const auto& st = engine.connector().runtime().stats();
  std::cout << "gpu_sim stats: sqes=" << st.sqes_submitted
            << " cqes=" << st.cqes_completed
            << " doorbells=" << st.doorbell_rings
            << " bytes_moved=" << st.bytes_moved << "\n";
  std::cout << "io_backend="
            << iodirect::gpu_sim::io_backend_name(
                   engine.connector().runtime().io_backend())
            << "\n";
  return 0;
}
