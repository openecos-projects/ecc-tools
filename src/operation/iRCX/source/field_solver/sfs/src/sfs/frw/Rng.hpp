#pragma once

#include <cstdint>
#include <stdexcept>

namespace sfs::frw {

class Rng {
 public:
  explicit Rng(std::uint64_t base_seed = 20261207ULL, std::uint64_t stream_id = 0ULL) {
    std::uint64_t z = base_seed ^ (stream_id * 0x9E3779B97F4A7C15ULL);
    for (int i = 0; i < 4; ++i) {
      _s[i] = splitmix64(z);
    }
  }

  std::uint64_t next_u64() {
    const std::uint64_t result = rotl(_s[1] * 5ULL, 7) * 9ULL;
    const std::uint64_t t = _s[1] << 17;
    _s[2] ^= _s[0];
    _s[3] ^= _s[1];
    _s[1] ^= _s[2];
    _s[0] ^= _s[3];
    _s[2] ^= t;
    _s[3] = rotl(_s[3], 45);
    return result;
  }

  double uniform01() {
    return static_cast<double>(next_u64() >> 11) * (1.0 / 9007199254740992.0);
  }

  double uniform(double lo, double hi) {
    return lo + (hi - lo) * uniform01();
  }

 private:
  static constexpr std::uint64_t rotl(std::uint64_t x, int k) {
    return (x << k) | (x >> (64 - k));
  }
    
  static constexpr std::uint64_t splitmix64(std::uint64_t& x) {
    std::uint64_t z = (x += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
  }

  std::uint64_t _s[4]{};
};

}  // namespace sfs::frw
