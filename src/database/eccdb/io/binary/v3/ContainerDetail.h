// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <bit>
#include <memory>
#include <span>
#include <vector>

#include "binary/v3/BinaryV3Schema.h"

struct XXH3_state_s;

namespace eccdb::binary_v3::detail {

static_assert(std::endian::native == std::endian::little, "Binary v3 requires a little-endian host");

[[nodiscard]] constexpr uint64_t align8(uint64_t value) { return (value + 7) & ~uint64_t{7}; }

template <typename T> std::span<const char> bytes(std::span<const T> values)
{
  return {reinterpret_cast<const char*>(values.data()), values.size_bytes()};
}

template <typename T> std::span<const char> bytes(const T& value)
{
  return bytes(std::span{&value, 1});
}

struct ContentHash { uint64_t low64, high64; };

class Fingerprint
{
 public:
  Fingerprint();
  void update(std::span<const char> data);
  [[nodiscard]] ContentHash digest() const;

 private:
  static void freeState(XXH3_state_s* state);
  std::unique_ptr<XXH3_state_s, decltype(&freeState)> _state;
};

[[nodiscard]] uint32_t crc(std::span<const char> data);
[[nodiscard]] bool known(uint32_t type) noexcept;
[[nodiscard]] std::vector<char> compress(BinaryCodec codec, std::span<const char> raw);
[[nodiscard]] std::vector<char> decompress(const BinaryV3ChunkEntry& entry, std::vector<char> data);

}  // namespace eccdb::binary_v3::detail
