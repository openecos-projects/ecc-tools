// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of the License at:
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
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "Logger.hpp"

namespace ircx::pattern {
// Probe only the first content marker. Gzip (0x1f 0x8b) and IRCX_CAPTAB both fail
// the initial 'P' check without scanning binary payloads for a newline.
inline bool isLegacyPatternGridFile(const std::string& path)
{
  std::ifstream in(path, std::ios::binary);
  while (in >> std::ws) {
    const auto first = in.get();
    if (first != '#')
      return first == 'P' && (in.peek() == ' ' || in.peek() == '\t');
    in.ignore(std::numeric_limits<std::streamsize>::max(), '\n');
  }
  return false;
}

struct GridCaps
{
  double ground = 0, left = 0, right = 0, ground_low = 0, ground_high = 0;
  bool width_clamped = false, gap_clamped = false;
};
inline GridCaps mix(GridCaps a, GridCaps b, double t)
{
  return {a.ground + (b.ground - a.ground) * t, a.left + (b.left - a.left) * t, a.right + (b.right - a.right) * t,
          a.ground_low + (b.ground_low - a.ground_low) * t, a.ground_high + (b.ground_high - a.ground_high) * t};
}
class PatternGrid
{
  struct Grid
  {
    std::map<std::pair<double, double>, GridCaps> data;
    std::vector<double> left, right;
  };
  std::map<std::string, std::map<double, Grid>> groups_;
  std::set<std::string> layers_;
  double max_gap_um_ = 0.0;

  static std::string key(const std::string& m, const std::string& b, const std::string& u) { return m + "|" + b + "|" + (u.empty() ? "-" : u); }
  static auto bracket(const std::vector<double>& axis, double x, bool absent)
  {
    std::size_t first = absent ? 1 : 0;
    if (absent && x < 0)
      return std::tuple<double, double, double>{axis.front(), axis.front(), 0.};
    // read() validates at least one absent and one present sample per axis.
    if (x <= axis[first])
      return std::tuple<double, double, double>{axis[first], axis[first], 0.};
    if (x >= axis.back())
      return std::tuple<double, double, double>{axis.back(), axis.back(), 0.};
    auto hi = std::lower_bound(axis.begin() + first, axis.end(), x);
    auto lo = hi - 1;
    return std::tuple<double, double, double>{*lo, *hi, (x - *lo) / (*hi - *lo)};
  }
  static GridCaps spatial(const Grid& g, double l, double r)
  {
    auto [l0, l1, tl] = bracket(g.left, l, true);
    auto [r0, r1, tr] = bracket(g.right, r, true);
    return mix(mix(g.data.at({l0, r0}), g.data.at({l1, r0}), tl), mix(g.data.at({l0, r1}), g.data.at({l1, r1}), tl), tr);
  }

 public:
  PatternGrid() = default;
  explicit PatternGrid(const std::string& path)
  {
    std::ifstream in(path);
    if (!in)
      RCXLOG.error(ircx::Loc::current(), "cannot open pattern grid: " + path);
    read(in);
  }
  void read(std::istream& in)
  {
    std::map<std::string, std::map<double, Grid>> parsed_groups;
    std::set<std::string> parsed_layers;
    double parsed_max_gap = 0.0;
    Grid* current = nullptr;
    for (std::string line; std::getline(in, line);) {
      const auto first = line.find_first_not_of(" \t\r\n");
      if (first == std::string::npos || line[first] == '#')
        continue;
      line = line.substr(first, line.find_last_not_of(" \t\r\n") - first + 1);
      std::istringstream row(line);
      if (line[0] == 'P') {
        std::string p, m, b, u;
        double w = 0;
        if (!(row >> p >> m >> b >> u >> w) || p != "P" || w <= 0 || !std::isfinite(w))
          RCXLOG.error(ircx::Loc::current(), "invalid grid header");
        row >> std::ws;
        if (!row.eof())
          RCXLOG.error(ircx::Loc::current(), "extra grid header fields");
        auto& widths = parsed_groups[key(m, b, u)];
        if (widths.count(w))
          RCXLOG.error(ircx::Loc::current(), "duplicate grid header");
        parsed_layers.insert(m);
        if (b != "SUBSTRATE" && b != "-") parsed_layers.insert(b);
        if (u != "SUBSTRATE" && u != "-") parsed_layers.insert(u);
        current = &widths[w];
      } else {
        double l = 0, r = 0;
        GridCaps c;
        if (!current || !(row >> l >> r >> c.ground >> c.left >> c.right))
          RCXLOG.error(ircx::Loc::current(), "invalid grid row");
        c.ground_low = c.ground_high = c.ground / 2;
        row >> std::ws;
        if (!row.eof()) {
          if (!(row >> c.ground_low >> c.ground_high))
            RCXLOG.error(ircx::Loc::current(), "invalid directional ground components");
          if (!std::isfinite(c.ground_low) || !std::isfinite(c.ground_high) || c.ground_low < 0 || c.ground_high < 0
              || std::abs(c.ground_low + c.ground_high - c.ground) > 1e-9 * std::max(1., c.ground))
            RCXLOG.error(ircx::Loc::current(), "directional ground components do not sum to ground");
        }
        row >> std::ws;
        if (!row.eof())
          RCXLOG.error(ircx::Loc::current(), "extra grid row fields");
        for (double x : {l, r, c.ground, c.left, c.right})
          if (!std::isfinite(x))
            RCXLOG.error(ircx::Loc::current(), "nonfinite grid row");
        if (c.ground < 0 || c.left < 0 || c.right < 0 || (l < 0 && l != -1) || (r < 0 && r != -1) || (l < 0 && c.left != 0) || (r < 0 && c.right != 0))
          RCXLOG.error(ircx::Loc::current(), "invalid grid capacitance or absent-side encoding");
        if (!current->data.emplace(std::make_pair(l, r), c).second)
          RCXLOG.error(ircx::Loc::current(), "duplicate grid row");
      }
    }
    if (parsed_groups.empty())
      RCXLOG.error(ircx::Loc::current(), "empty grid");
    for (auto& [name, widths] : parsed_groups)
      for (auto& [width, g] : widths) {
        std::set<double> l, r;
        for (const auto& [coordinate, value] : g.data) {
          l.insert(coordinate.first);
          r.insert(coordinate.second);
        }
        if (l.size() < 2 || r.size() < 2 || *l.begin() != -1 || *r.begin() != -1 || g.data.size() != l.size() * r.size())
          RCXLOG.error(ircx::Loc::current(), "incomplete Cartesian grid");
        g.left.assign(l.begin(), l.end());
        g.right.assign(r.begin(), r.end());
        parsed_max_gap = std::max({parsed_max_gap, g.left.back(), g.right.back()});
      }
    groups_ = std::move(parsed_groups);
    layers_ = std::move(parsed_layers);
    max_gap_um_ = parsed_max_gap;
  }

  bool hasMaster(const std::string& name) const
  {
    const auto prefix = name + "|";
    const auto group = groups_.lower_bound(prefix);
    return group != groups_.end() && group->first.starts_with(prefix);
  }

  bool hasLayer(const std::string& name) const { return layers_.contains(name); }

  double maxGapUm() const { return max_gap_um_ > 0.0 ? max_gap_um_ : 16.0; }

  GridCaps query(const std::string& m, const std::string& b, const std::string& u, double w, double l, double r) const
  {
    std::string error;
    auto result = queryChecked(m, b, u, w, l, r, error);
    if (!result)
      RCXLOG.error(ircx::Loc::current(), error);
    return *result;
  }
  std::optional<GridCaps> queryChecked(const std::string& m, const std::string& b, const std::string& u, double w, double l, double r, std::string& error) const
  {
    error.clear();
    if (!std::isfinite(w) || !std::isfinite(l) || !std::isfinite(r) || w <= 0) {
      error = "invalid pattern grid coordinate";
      return std::nullopt;
    }
    const auto group = groups_.find(key(m, b, u));
    if (group == groups_.end()) {
      error = "missing pattern grid context: " + key(m, b, u);
      return std::nullopt;
    }
    const auto& widths = group->second;
    auto high = widths.lower_bound(w), low = high;
    if (high == widths.end()) {
      high = std::prev(widths.end());
      low = high;
    } else if (high != widths.begin() && high->first != w) {
      low = std::prev(high);
    }
    const double t = low == high ? 0. : (w - low->first) / (high->first - low->first);
    auto caps = mix(spatial(low->second, l, r), spatial(high->second, l, r), t);
    auto outside = [](double value, double lo, double hi) {
      const double tolerance = 1e-9 * std::max({1., std::abs(value), std::abs(lo), std::abs(hi)});
      return value < lo - tolerance || value > hi + tolerance;
    };
    caps.width_clamped = outside(w, widths.begin()->first, widths.rbegin()->first);
    for (const auto* grid : {&low->second, &high->second}) {
      caps.gap_clamped |= (l >= 0 && outside(l, grid->left[1], grid->left.back()));
      caps.gap_clamped |= (r >= 0 && outside(r, grid->right[1], grid->right.back()));
    }
    return caps;
  }
};
}  // namespace ircx::pattern
