#pragma once

#include "iodirect/engine/tiering/types.hpp"

#include <string>
#include <vector>

namespace iodirect {
namespace engine {
namespace tiering {

// Keys for the *full* chunks of `tokens`; hash chains over every earlier token
// so equal keys imply an equal token prefix.
inline std::vector<ObjectKey> make_chunk_keys(const std::vector<uint32_t>& tokens,
                                              uint32_t chunk_tokens,
                                              uint32_t model_id,
                                              const std::string& cache_salt) {
  std::vector<ObjectKey> keys;
  const size_t n_full = tokens.size() / chunk_tokens;
  uint64_t h = prefix_hash_seed(model_id);
  size_t t = 0;
  for (size_t c = 0; c < n_full; ++c) {
    for (uint32_t i = 0; i < chunk_tokens; ++i, ++t) {
      h = prefix_hash_extend(h, tokens[t]);
    }
    ObjectKey k;
    k.hash = h;
    k.chunk_tokens = chunk_tokens;
    k.model_id = model_id;
    k.cache_salt = cache_salt;
    keys.push_back(std::move(k));
  }
  return keys;
}

}  // namespace tiering
}  // namespace engine
}  // namespace iodirect
