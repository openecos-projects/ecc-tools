// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#pragma once

#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace ircx::pattern_cap {

// Dimensionless geometry normalizer: positive double integral of
// 1 / [pi * (h^2 + (x - y)^2)] over two wire widths.
inline double geometricCouplingScale(double wa, double wb, double offset, double h)
{
  if (!std::isfinite(wa) || !std::isfinite(wb) || !std::isfinite(offset) || !std::isfinite(h) ||
      wa <= 0.0 || wb <= 0.0 || h <= 0.0) {
    throw std::invalid_argument("invalid finite coupling geometry");
  }
  const long double a = std::min(wa, wb) / static_cast<long double>(h);
  const long double b = std::max(wa, wb) / static_cast<long double>(h);
  const long double d = std::abs(static_cast<long double>(offset) / static_cast<long double>(h));
  const long double pi = std::acos(-1.0L);
  auto primitive = [](long double t) { return t * std::atan(t) - 0.5L * std::log1p(t * t); };
  const long double f1 = primitive(d + (a + b) / 2.0L);
  const long double f2 = primitive(d + (b - a) / 2.0L);
  const long double f3 = primitive(d + (a - b) / 2.0L);
  const long double f4 = primitive(d - (a + b) / 2.0L);
  long double value = (f1 - f2 - f3 + f4) / pi;
  const long double magnitude = (std::abs(f1) + std::abs(f2) + std::abs(f3) + std::abs(f4)) / pi;
  if (value <= 1e-8L * magnitude) {
    constexpr long double x[] = {0.18343464249564980494L, 0.52553240991632898582L,
                                 0.79666647741362673959L, 0.96028985649753623168L};
    constexpr long double w[] = {0.36268378337836198297L, 0.31370664587788728734L,
                                 0.22238103445337447054L, 0.10122853629037625915L};
    value = 0.0L;
    for (int i = 0; i < 4; ++i) {
      for (int sign : {-1, 1}) {
        const long double c = d - sign * x[i] * a / 2.0L;
        value += w[i] * std::atan2(b, 1.0L + (c - b / 2.0L) * (c + b / 2.0L));
      }
    }
    value *= a / (2.0L * pi);
  }
  const double result = static_cast<double>(value);
  if (!std::isfinite(result) || result <= 0.0) {
    throw std::runtime_error("finite coupling scale outside numerical range");
  }
  return result;
}

inline double groundWeight(bool consistent, int occupied_sides, int same_sides)
{
  if (consistent || occupied_sides == 0) return 1.0;
  return 1.0 - 0.5 * static_cast<double>(same_sides) / static_cast<double>(occupied_sides);
}

}  // namespace ircx::pattern_cap
