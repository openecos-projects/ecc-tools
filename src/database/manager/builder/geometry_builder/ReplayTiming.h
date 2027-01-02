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
inline bool isReplayDisabled() noexcept
{
  const auto* value = std::getenv("ECC_DISABLE_REPLAY");
  if (!value || !*value)
    return false;
  std::string_view sv(value);
  auto is_space = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
  while (!sv.empty() && is_space(sv.front()))
    sv.remove_prefix(1);
  while (!sv.empty() && is_space(sv.back()))
    sv.remove_suffix(1);
  if (sv.empty())
    return false;
  auto eq_icase = [&](std::string_view target) {
    if (sv.size() != target.size())
      return false;
    for (size_t i = 0; i < sv.size(); ++i) {
      char a = sv[i];
      if (a >= 'A' && a <= 'Z')
        a = static_cast<char>(a - 'A' + 'a');
      if (a != target[i])
        return false;
    }
    return true;
  };
  return eq_icase("1") || eq_icase("true") || eq_icase("yes") || eq_icase("on");
}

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
