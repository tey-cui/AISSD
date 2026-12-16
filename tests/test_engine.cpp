#include "iodirect/engine/engine.hpp"
#include "iodirect/engine/kv_page_manager.hpp"

#include <cstdlib>
#include <iostream>
#include <vector>

namespace {

int failures = 0;

void check(bool cond, const char* msg) {
  if (!cond) {
    std::cerr << "FAIL: " << msg << "\n";
    ++failures;
  }
}

}  // namespace

int main() {
  iodirect::engine::ModelConfig cfg;
  cfg.block_size = 8;
  cfg.max_blocks = 32;
  cfg.vocab_size = 64;
  cfg.max_batch = 4;
  cfg.max_seq_tokens = 64;
  cfg.deferred_reclaim = true;

  iodirect::engine::Engine engine(cfg);
  const std::vector<uint32_t> prompt = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
  const auto r = engine.run(prompt, /*max_new_tokens=*/3);

  check(r.output_tokens.size() == 3, "expected 3 decode tokens");
  check(r.blocks_used >= 2, "expected >=2 KV pages for 10+ tokens");
  check(r.virt_pages_span == r.blocks_used, "virt span == mapped phys count");
  check(r.map_calls >= 2, "expected lazy physical maps");
  check(r.io_ops >= 2, "expected store+load IO ops");
  check(r.io_store_bytes > 0 && r.io_load_bytes > 0, "expected IO bytes");

  bool saw_store = false;
  bool saw_load = false;
  bool saw_prefill = false;
  bool saw_decode = false;
  bool saw_map = false;
  bool saw_step = false;
  for (const auto& ev : r.timeline) {
    if (ev.phase == iodirect::engine::Phase::IoStore) saw_store = true;
    if (ev.phase == iodirect::engine::Phase::IoLoad) saw_load = true;
    if (ev.phase == iodirect::engine::Phase::Prefill) saw_prefill = true;
    if (ev.phase == iodirect::engine::Phase::Decode) saw_decode = true;
    if (ev.detail.find("lazy physical") != std::string::npos) saw_map = true;
    if (ev.detail.find("virtual contiguous") != std::string::npos) saw_step = true;
  }
  check(saw_store && saw_load && saw_prefill && saw_decode,
        "timeline missing prefill/decode/io phases");
  check(saw_map && saw_step, "timeline missing vAttention-like map/step");

  // Deferred reclaim: second run on same engine should reuse mapped slot.
  const uint32_t hits_before = r.deferred_reuse_hits;
  const auto r_reuse = engine.run(prompt, 3);
  check(r_reuse.deferred_reuse_hits > hits_before,
        "expected deferred_reuse_hits after second request");
  check(r_reuse.output_tokens == r.output_tokens,
        "deferred-retained pages leaked stale KV into the next request");

  // Determinism: fresh engines with same prompt → same tokens (seq_id starts at 1).
  iodirect::engine::Engine engine2(cfg);
  const auto r2 = engine2.run(prompt, 3);
  check(r.output_tokens == r2.output_tokens, "decode tokens not deterministic");

  // Unit: step failure when virtual capacity exceeded.
  {
    iodirect::engine::ModelConfig tiny = cfg;
    tiny.max_seq_tokens = 8;  // 1 page at block_size=8
    tiny.max_blocks = 8;
    iodirect::engine::KvPageManager pm(tiny);
    const uint32_t id = pm.alloc_reqid();
    check(pm.step(id, 8), "step should succeed at capacity");
    check(!pm.step(id, 9), "step should fail past virtual max");
    pm.free_reqid(id, false);
  }

  if (failures) {
    std::cerr << failures << " failure(s)\n";
    return 1;
  }
  std::cout << "test_engine OK\n";
  return 0;
}
