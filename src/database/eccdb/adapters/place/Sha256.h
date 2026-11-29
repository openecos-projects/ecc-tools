// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <array>
#include <bit>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace eccdb {

class Sha256
{
 public:
  void update(std::span<const std::byte> bytes)
  {
    for (const auto byte : bytes)
      append(std::to_integer<uint8_t>(byte));
  }

  void update(std::string_view bytes) { update(std::as_bytes(std::span(bytes))); }

  std::string finish()
  {
    const uint64_t bits = _size * 8;
    append(0x80);
    while (_size % 64 != 56)
      append(0);
    for (int shift = 56; shift >= 0; shift -= 8)
      append(static_cast<uint8_t>(bits >> shift));
    std::string result;
    for (auto word : _state)
      for (int shift = 28; shift >= 0; shift -= 4)
        result += "0123456789abcdef"[(word >> shift) & 15];
    return result;
  }

 private:
  void append(uint8_t value)
  {
    _block[_size++ % 64] = value;
    if (_size % 64 == 0)
      compress();
  }

  void compress()
  {
    constexpr std::array<uint32_t, 64> constants{
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be,
        0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa,
        0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85,
        0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3,
        0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f,
        0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
    std::array<uint32_t, 64> words{};
    for (std::size_t i = 0; i < 64; ++i) {
      if (i < 16) {
        for (std::size_t j = 0; j < 4; ++j)
          words[i] = (words[i] << 8) | _block[i * 4 + j];
      } else {
        const auto x = words[i - 15], y = words[i - 2];
        words[i] = words[i - 16] + (std::rotr(x, 7) ^ std::rotr(x, 18) ^ (x >> 3)) + words[i - 7]
                   + (std::rotr(y, 17) ^ std::rotr(y, 19) ^ (y >> 10));
      }
    }
    auto [a, b, c, d, e, f, g, h] = _state;
    for (std::size_t i = 0; i < 64; ++i) {
      const auto first = h + (std::rotr(e, 6) ^ std::rotr(e, 11) ^ std::rotr(e, 25)) + ((e & f) ^ (~e & g)) + constants[i] + words[i];
      const auto second = (std::rotr(a, 2) ^ std::rotr(a, 13) ^ std::rotr(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
      h = g;
      g = f;
      f = e;
      e = d + first;
      d = c;
      c = b;
      b = a;
      a = first + second;
    }
    const std::array<uint32_t, 8> working{a, b, c, d, e, f, g, h};
    for (std::size_t i = 0; i < working.size(); ++i)
      _state[i] += working[i];
  }

  std::array<uint32_t, 8> _state{0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
  std::array<uint8_t, 64> _block{};
  uint64_t _size = 0;
};

}  // namespace eccdb
