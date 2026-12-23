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
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

namespace ircx::pattern_cap {

struct FallbackGridCaps
{
  double ground = 0.0;
  double left = 0.0;
  double right = 0.0;
  double ground_low = 0.0;
  double ground_high = 0.0;
  double lower = 0.0;
  double upper = 0.0;
};

inline FallbackGridCaps mixFallbackGridCaps(FallbackGridCaps a, FallbackGridCaps b, double t)
{
  return {a.ground + (b.ground - a.ground) * t,
          a.left + (b.left - a.left) * t,
          a.right + (b.right - a.right) * t,
          a.ground_low + (b.ground_low - a.ground_low) * t,
          a.ground_high + (b.ground_high - a.ground_high) * t,
          a.lower + (b.lower - a.lower) * t,
          a.upper + (b.upper - a.upper) * t};
}

class FallbackPatternGrid
{
  struct Grid
  {
    std::map<std::pair<double, double>, FallbackGridCaps> data;
    std::vector<double> left, right;
  };
  std::map<std::string, std::map<double, Grid>> groups_;
  bool separated_crossing_ = false;

  static std::string makeKey(const std::string& m, const std::string& b, const std::string& u)
  {
    return m + "|" + b + "|" + (u.empty() ? "-" : u);
  }

  static auto bracket(const std::vector<double>& axis, double x, bool absent)
  {
    const std::size_t first = absent ? 1 : 0;
    if (absent && x < 0.0) return std::tuple<double, double, double>{axis.front(), axis.front(), 0.0};
    if (first >= axis.size()) throw std::runtime_error("no present-side samples");
    if (x <= axis[first]) return std::tuple<double, double, double>{axis[first], axis[first], 0.0};
    if (x >= axis.back()) return std::tuple<double, double, double>{axis.back(), axis.back(), 0.0};
    auto hi = std::lower_bound(axis.begin() + static_cast<std::ptrdiff_t>(first), axis.end(), x);
    auto lo = hi - 1;
    return std::tuple<double, double, double>{*lo, *hi, (x - *lo) / (*hi - *lo)};
  }

  static FallbackGridCaps spatial(const Grid& g, double l, double r)
  {
    auto [l0, l1, tl] = bracket(g.left, l, true);
    auto [r0, r1, tr] = bracket(g.right, r, true);
    return mixFallbackGridCaps(mixFallbackGridCaps(g.data.at({l0, r0}), g.data.at({l1, r0}), tl),
                               mixFallbackGridCaps(g.data.at({l0, r1}), g.data.at({l1, r1}), tl), tr);
  }

 public:
  bool separatedCrossing() const { return separated_crossing_; }
  FallbackPatternGrid() = default;
  explicit FallbackPatternGrid(const std::string& path)
  {
    std::ifstream in(path);
    if (!in) throw std::runtime_error("cannot open pattern grid: " + path);
    read(in);
  }

  void read(std::istream& in)
  {
    groups_.clear();
    separated_crossing_ = false;
    bool lower_context = false;
    bool upper_context = false;
    Grid* current = nullptr;
    for (std::string line; std::getline(in, line);) {
      if (line.empty() || line[0] == '#') continue;
      if (line == "IRCX_PATTERN_GRID_V2") {
        if (separated_crossing_ || !groups_.empty()) throw std::runtime_error("misplaced grid format header");
        separated_crossing_ = true;
        continue;
      }
      std::istringstream row(line);
      if (line[0] == 'P') {
        std::string p, m, b, u;
        double w = 0.0;
        if (!(row >> p >> m >> b >> u >> w) || w <= 0.0 || !std::isfinite(w)) {
          throw std::runtime_error("invalid grid header");
        }
        lower_context = (b != "SUBSTRATE");
        upper_context = (u != "-");
        auto& widths = groups_[makeKey(m, b, u)];
        if (widths.count(w)) throw std::runtime_error("duplicate grid header");
        current = &widths[w];
      } else {
        double l = 0.0, r = 0.0;
        FallbackGridCaps c;
        if (!current || !(row >> l >> r >> c.ground >> c.left >> c.right)) {
          throw std::runtime_error("invalid grid row");
        }
        c.ground_low = c.ground_high = c.ground * 0.5;
        row >> std::ws;
        if (separated_crossing_) {
          if (!(row >> c.lower >> c.upper) || !std::isfinite(c.lower) || !std::isfinite(c.upper) ||
              c.lower < 0.0 || c.upper < 0.0 || (!lower_context && c.lower != 0.0) ||
              (!upper_context && c.upper != 0.0)) {
            throw std::runtime_error("invalid separate grid crossing coefficients");
          }
        } else if (!row.eof()) {
          if (!(row >> c.ground_low >> c.ground_high)) {
            throw std::runtime_error("invalid directional ground components");
          }
          if (!std::isfinite(c.ground_low) || !std::isfinite(c.ground_high) || c.ground_low < 0.0 ||
              c.ground_high < 0.0 || std::abs(c.ground_low + c.ground_high - c.ground) > 1e-9 * std::max(1.0, c.ground)) {
            throw std::runtime_error("directional ground components do not sum to ground");
          }
        }
        row >> std::ws;
        if (!row.eof()) throw std::runtime_error("trailing grid coefficients");
        for (double x : {l, r, c.ground, c.left, c.right}) {
          if (!std::isfinite(x)) throw std::runtime_error("nonfinite grid row");
        }
        if (c.ground < 0.0 || c.left < 0.0 || c.right < 0.0 || (l < 0.0 && l != -1.0) || (r < 0.0 && r != -1.0) ||
            (l < 0.0 && c.left != 0.0) || (r < 0.0 && c.right != 0.0)) {
          throw std::runtime_error("invalid grid capacitance or absent-side encoding");
        }
        if (!current->data.emplace(std::make_pair(l, r), c).second) {
          throw std::runtime_error("duplicate grid row");
        }
      }
    }
    if (groups_.empty()) throw std::runtime_error("empty grid");
    for (auto& [name, widths] : groups_) {
      for (auto& [width, g] : widths) {
        std::set<double> l, r;
        for (const auto& [coordinate, value] : g.data) {
          l.insert(coordinate.first);
          r.insert(coordinate.second);
        }
        if (l.size() < 2 || r.size() < 2 || *l.begin() != -1.0 || *r.begin() != -1.0 ||
            g.data.size() != l.size() * r.size()) {
          throw std::runtime_error("incomplete Cartesian grid");
        }
        g.left.assign(l.begin(), l.end());
        g.right.assign(r.begin(), r.end());
      }
    }
  }

  FallbackGridCaps query(const std::string& m, const std::string& b, const std::string& u, double w, double l,
                         double r) const
  {
    const auto& widths = groups_.at(makeKey(m, b, u));
    std::vector<double> axis;
    axis.reserve(widths.size());
    for (const auto& [width, g] : widths) axis.push_back(width);
    auto [w0, w1, t] = bracket(axis, w, false);
    return mixFallbackGridCaps(spatial(widths.at(w0), l, r), spatial(widths.at(w1), l, r), t);
  }
};

}  // namespace ircx::pattern_cap
