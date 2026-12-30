#pragma once

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <string_view>

namespace ecc::replay {
inline std::string_view captureOffsetSetting() noexcept
{
  const auto* setting = std::getenv("ECC_REPLAY_OFFSET_NS");
  return setting ? std::string_view(setting) : std::string_view{};
}

inline int64_t captureOffset(std::string_view setting) noexcept
{
  if (setting.empty())
    return 0;
  int64_t offset = 0;
  const auto* end = setting.data() + setting.size();
  const auto result = std::from_chars(setting.data(), end, offset);
  if (result.ec != std::errc{} || result.ptr != end || offset < 0) {
    std::fputs("Invalid replay offset, using zero\n", stderr);
    return 0;
  }
  return offset;
}

inline int64_t captureElapsed(std::chrono::steady_clock::time_point started, int64_t offset) noexcept
{
  const auto duration = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started).count();
  const auto nonnegative = std::max<int64_t>(0, duration);
  const auto limit = std::numeric_limits<int64_t>::max();
  return offset > limit - nonnegative ? limit : offset + nonnegative;
}
}  // namespace ecc::replay
