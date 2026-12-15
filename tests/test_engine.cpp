#include "iodirect/engine/engine.hpp"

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

  iodirect::engine::Engine engine(cfg);
  const std::vector<uint32_t> prompt = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
  const auto r = engine.run(prompt, /*max_new_tokens=*/3);

  check(r.output_tokens.size() == 3, "expected 3 decode tokens");
  check(r.blocks_used >= 2, "expected >=2 KV pages for 10+ tokens");
  check(r.io_ops >= 2, "expected store+load IO ops");
  check(r.io_store_bytes > 0 && r.io_load_bytes > 0, "expected IO bytes");

  bool saw_store = false;
  bool saw_load = false;
  bool saw_prefill = false;
  bool saw_decode = false;
  for (const auto& ev : r.timeline) {
    if (ev.phase == iodirect::engine::Phase::IoStore) saw_store = true;
    if (ev.phase == iodirect::engine::Phase::IoLoad) saw_load = true;
    if (ev.phase == iodirect::engine::Phase::Prefill) saw_prefill = true;
    if (ev.phase == iodirect::engine::Phase::Decode) saw_decode = true;
  }
  check(saw_store && saw_load && saw_prefill && saw_decode,
        "timeline missing prefill/decode/io phases");

  // Determinism: same prompt → same tokens.
  iodirect::engine::Engine engine2(cfg);
  const auto r2 = engine2.run(prompt, 3);
  check(r.output_tokens == r2.output_tokens, "decode tokens not deterministic");

  if (failures) {
    std::cerr << failures << " failure(s)\n";
    return 1;
  }
  std::cout << "test_engine OK\n";
  return 0;
}
