// End-to-end vLLM-like engine demo on the IO Direct gpu_sim path.
// Page mgmt: vAttention-inspired virtual contiguous + lazy physical map.
// Prefill/decode KV IO via LocalSlab QueuePair. No GPU weights / Tutti/snvme.

#include "iodirect/engine/engine.hpp"
#include "iodirect/engine/tiering/mock_l2_adapter.hpp"
#include "iodirect/engine/tiering/slab_l2_adapters.hpp"
#include "iodirect/gpu_sim.hpp"
#include "iodirect/store.hpp"

#include <cstdint>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

namespace {

void print_banner() {
  std::cout
      << "============================================================\n"
      << " IO Direct — engine demo (vAttention-like pages + SIM KV IO)\n"
      << "============================================================\n"
      << iodirect::gpu_sim::simulation_disclaimer() << "\n\n"
      << "Pages: KvPageManager  alloc_reqid / step / free_reqid\n"
      << "  virtual contiguous span + lazy physical BlockPool map\n"
      << "  (host stub — NOT CUDA VMM; see docs/vattention-lessons.md)\n"
      << "IO:    KvIoConnector → gpu_sim QueuePair → LocalSlab\n"
      << "Compute: FakeModel (virt-contiguous touch; fake logits)\n"
      << "Tier:   KvTierManager -> L2Adapter (LMCache L2AdapterInterface-like;\n"
      << "        mock | local | iodirectd) with tier_chunk_tokens != block_size\n\n";
}

void print_timeline(const iodirect::engine::EngineResult& r) {
  std::cout << "---- timeline (engine ↔ pages ↔ IO) ----\n";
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
  uint32_t prompt_len = 80;
  uint32_t max_new = 4;
  std::string tier_kind = "local";  // none | mock | local | iodirectd
  uint32_t tier_chunk_tokens = 0;   // 0 => 2 * block_size
  std::string unix_path;
  std::string tcp_host;
  uint16_t tcp_port = 0;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "--prompt-len" && i + 1 < argc) {
      prompt_len = static_cast<uint32_t>(std::stoul(argv[++i]));
    } else if (a == "--max-new" && i + 1 < argc) {
      max_new = static_cast<uint32_t>(std::stoul(argv[++i]));
    } else if (a == "--tier" && i + 1 < argc) {
      tier_kind = argv[++i];
    } else if (a == "--tier-chunk-tokens" && i + 1 < argc) {
      tier_chunk_tokens = static_cast<uint32_t>(std::stoul(argv[++i]));
    } else if (a == "--unix" && i + 1 < argc) {
      unix_path = argv[++i];
    } else if (a == "--tcp" && i + 1 < argc) {
      const std::string hp = argv[++i];
      const auto c = hp.rfind(':');
      tcp_host = hp.substr(0, c);
      tcp_port = static_cast<uint16_t>(std::stoul(hp.substr(c + 1)));
    } else if (a == "--help" || a == "-h") {
      std::cout << "Usage: engine_demo [--prompt-len N] [--max-new N]\n"
                   "  [--tier none|mock|local|iodirectd] [--tier-chunk-tokens N]\n"
                   "  [--unix PATH | --tcp HOST:PORT]   (for --tier iodirectd)\n";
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
  cfg.max_batch = 4;
  cfg.max_seq_tokens = 256;
  cfg.deferred_reclaim = true;

  std::vector<uint32_t> prompt(prompt_len);
  for (uint32_t i = 0; i < prompt_len; ++i) prompt[i] = (i * 3u + 1u) % 100u;

  std::cout << "config: block_size=" << cfg.block_size
            << " block_bytes=" << iodirect::engine::block_bytes(cfg)
            << " max_batch=" << cfg.max_batch
            << " max_seq_tokens=" << cfg.max_seq_tokens
            << " prompt_len=" << prompt_len << " max_new=" << max_new << "\n\n";

  // --- Optional L2 tier ---------------------------------------------------
  namespace tier = iodirect::engine::tiering;
  tier::TieringConfig tcfg;
  tcfg.tier_chunk_tokens = tier_chunk_tokens;
  const uint32_t chunk_tokens = tcfg.resolved_chunk_tokens(cfg.block_size);
  tier::SlotL2Config l2cfg;
  l2cfg.slot_bytes = static_cast<uint64_t>(chunk_tokens / cfg.block_size) *
                     iodirect::engine::block_bytes(cfg);
  l2cfg.capacity_slots = 256;

  std::unique_ptr<iodirect::Store> remote;
  std::shared_ptr<tier::SlotL2Adapter> l2;
  if (tier_kind == "mock") {
    l2.reset(new tier::MockL2Adapter(l2cfg));
  } else if (tier_kind == "local") {
    l2.reset(new tier::LocalSlabL2Adapter(l2cfg));
  } else if (tier_kind == "iodirectd") {
    try {
      if (!unix_path.empty()) {
        remote.reset(new iodirect::Store(iodirect::Store::connect_unix(unix_path)));
      } else if (tcp_port != 0) {
        remote.reset(new iodirect::Store(
            iodirect::Store::connect_tcp(tcp_host, tcp_port)));
      } else {
        std::cerr << "--tier iodirectd needs --unix PATH or --tcp HOST:PORT\n";
        return 2;
      }
      l2.reset(new tier::IodirectStoreL2Adapter(*remote, l2cfg));
    } catch (const std::exception& e) {
      std::cerr << "iodirectd connect failed: " << e.what() << "\n";
      return 2;
    }
  } else if (tier_kind != "none") {
    std::cerr << "unknown --tier " << tier_kind << "\n";
    return 2;
  }
  if (l2) {
    std::cout << "tier: " << l2->backend_name() << "  tier_chunk_tokens="
              << chunk_tokens << " (block_size=" << cfg.block_size
              << ", pages/chunk=" << chunk_tokens / cfg.block_size
              << ", chunk_bytes=" << l2cfg.slot_bytes << ")\n\n";
  }

  iodirect::engine::Engine engine(cfg, l2, tcfg);
  const auto result = engine.run(prompt, max_new);

  // Second request, same prompt: deferred reclaim reuse + L2 prefix hit.
  const auto result2 = engine.run(prompt, max_new);

  // Third request: shares the first tier chunk, diverges afterwards.
  std::vector<uint32_t> prompt3 = prompt;
  for (uint32_t i = chunk_tokens; i < prompt3.size(); ++i) {
    prompt3[i] = (prompt3[i] + 57u) % 100u;
  }
  const auto result3 = engine.run(prompt3, max_new);

  print_timeline(l2 ? result2 : result);

  std::cout << "\n---- summary (req1) ----\n";
  std::cout << "req_id=" << result.req_id
            << " virt_pages=" << result.virt_pages_span
            << " phys_mapped=" << result.blocks_used
            << " map_calls=" << result.map_calls
            << " deferred_reuse_hits=" << result.deferred_reuse_hits << "\n";
  std::cout << "io_ops=" << result.io_ops
            << " store_bytes=" << result.io_store_bytes
            << " load_bytes=" << result.io_load_bytes << "\n";
  std::cout << "output_tokens:";
  for (uint32_t t : result.output_tokens) std::cout << " " << t;
  std::cout << "\n";

  std::cout << "\n---- summary (req2, deferred reclaim) ----\n";
  std::cout << "req_id=" << result2.req_id
            << " map_calls=" << result2.map_calls
            << " deferred_reuse_hits=" << result2.deferred_reuse_hits
            << " (expect reuse_hits>=1, fewer new maps)\n";

  if (l2) {
    auto line = [](const char* name, const iodirect::engine::EngineResult& r) {
      std::cout << name << ": tier_hit_chunks=" << r.tier_hit_chunks
                << " restored=" << r.tier_restored_chunks
                << " reused_tokens=" << r.tier_reused_tokens
                << " computed_tokens=" << r.tier_computed_tokens
                << " stored_chunks=" << r.tier_stored_chunks
                << " verify_failures=" << r.tier_verify_failures << "\n";
    };
    std::cout << "\n---- KV tiering (prefix cache over L2) ----\n";
    line("req1 (cold)         ", result);
    line("req2 (same prompt)  ", result2);
    line("req3 (shared prefix)", result3);
    std::cout << "req2 tokens == req1 tokens: "
              << (result2.output_tokens == result.output_tokens ? "yes" : "NO")
              << "\n";
    const auto u = l2->get_usage();
    const auto ss = l2->stats();
    std::cout << "L2 usage: " << u.total_bytes_used << "/"
              << u.total_capacity_bytes << " bytes, objects="
              << l2->stored_key_count() << " locked=" << l2->locked_key_count()
              << " dup_skips=" << ss.duplicate_skips
              << " capacity_skips=" << ss.capacity_skips << "\n";
  }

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
