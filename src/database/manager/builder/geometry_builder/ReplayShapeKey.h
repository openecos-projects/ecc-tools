#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <string_view>

namespace ecc::replay {
// FNV-1a over the canonical JSON. The ordinal preserves coincident shapes.
class ShapeKeys
{
 public:
  std::string next(std::string prefix, std::string_view canonical)
  {
    uint64_t hash = 14695981039346656037ULL;
    for (unsigned char byte : canonical) {
      hash ^= byte;
      hash *= 1099511628211ULL;
    }
    const auto ordinal = _counts[hash]++;
    char hex[16];
    for (int i = 15; i >= 0; --i) {
      hex[i] = "0123456789abcdef"[hash & 15];
      hash >>= 4;
    }
    return prefix.append(hex, sizeof(hex)) + ":" + std::to_string(ordinal);
  }

 private:
  std::map<uint64_t, size_t> _counts;
};
}  // namespace ecc::replay
