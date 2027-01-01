#pragma once

#include <bit>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace ecc::replay {
// Fixed-width little-endian fields for native routing digests only. Geometry
// keys use the canonical JSON overload below, shared with replay consumers.
class ShapeHash
{
 public:
  void addInt(int64_t value) { addUint(static_cast<uint64_t>(value)); }
  void addUint(uint64_t value)
  {
    for (int i = 0; i < 8; ++i) {
      addByte(static_cast<uint8_t>(value));
      value >>= 8;
    }
  }
  void addBool(bool value) { addByte(value); }
  void addDouble(double value) { addUint(std::bit_cast<uint64_t>(value == 0.0 ? 0.0 : value)); }
  void addString(std::string_view value)
  {
    addUint(value.size());
    for (unsigned char byte : value)
      addByte(byte);
  }
  uint64_t finish() const { return _hash; }

 private:
  void addByte(uint8_t byte) { _hash = (_hash ^ byte) * 1099511628211ULL; }
  uint64_t _hash = 14695981039346656037ULL;
};

class ShapeKeys
{
 public:
  void reserve(size_t count) { _counts.reserve(count); }

  // FNV-1a over the canonical JSON. The ordinal preserves coincident shapes.
  std::string next(std::string prefix, std::string_view canonical)
  {
    uint64_t hash = 14695981039346656037ULL;
    for (unsigned char byte : canonical) {
      hash ^= byte;
      hash *= 1099511628211ULL;
    }
    return next(std::move(prefix), hash);
  }

  std::string next(std::string prefix, uint64_t hash) { return format(prefix, hash, _counts[hash]++); }

  static std::string format(std::string_view prefix, uint64_t hash, uint32_t ordinal)
  {
    std::string key;
    key.reserve(prefix.size() + 16 + 1 + 10);  // hex, colon, uint32_t ordinal
    key.append(prefix);
    key.resize(prefix.size() + 16);
    for (int i = 15; i >= 0; --i) {
      key[prefix.size() + i] = "0123456789abcdef"[hash & 15];
      hash >>= 4;
    }
    key.append(":").append(std::to_string(ordinal));
    return key;
  }

 private:
  std::unordered_map<uint64_t, size_t> _counts;
};
}  // namespace ecc::replay
