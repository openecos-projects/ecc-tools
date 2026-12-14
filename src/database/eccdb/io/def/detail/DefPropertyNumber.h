// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <charconv>
#include <cmath>
#include <limits>
#include <locale>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>

namespace eccdb::def_detail {

inline bool parsePropertyNumber(std::string_view text, double& value)
{
#if defined(__APPLE__)
  // The macOS 13.0 deployment target lacks floating-point charconv.
  std::istringstream input{std::string(text)};
  input.imbue(std::locale::classic());
  return (input >> std::noskipws >> value) && input.eof();
#else
  const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
  return result.ec == std::errc{} && result.ptr == text.data() + text.size();
#endif
}

inline std::string formatPropertyNumber(double value)
{
  if (!std::isfinite(value)) throw std::runtime_error("invalid DEF property number");
#if defined(__APPLE__)
  // Stop at the first precision that recovers the original value, so simple
  // properties such as 1.1 do not acquire a long tail of rounding digits.
  std::ostringstream output;
  output.imbue(std::locale::classic());
  for (int digits = 6; digits <= std::numeric_limits<double>::max_digits10; ++digits) {
    output.str({});
    output.precision(digits);
    output << value;
    double parsed = 0;
    const auto text = output.str();
    if (parsePropertyNumber(text, parsed) && parsed == value) return text;
  }
#else
  char buffer[64];
  const auto result = std::to_chars(buffer, buffer + sizeof(buffer), value, std::chars_format::general);
  if (result.ec == std::errc{}) return {buffer, result.ptr};
#endif
  throw std::runtime_error("failed to format DEF property number");
}

}  // namespace eccdb::def_detail
