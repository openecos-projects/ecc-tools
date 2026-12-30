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
#include <fstream>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace ircx::pattern_cap {

struct CrossLayerTable
{
  std::map<std::string, std::vector<std::pair<double, double>>> rows;
  bool loaded = false;

  CrossLayerTable() = default;

  explicit CrossLayerTable(const std::string& path)
  {
    if (path.empty()) return;
    std::ifstream in(path);
    if (!in) throw std::runtime_error("cannot open cross-layer coupling table: " + path);
    loadStream(in);
  }

  explicit CrossLayerTable(std::istream& in) { loadStream(in); }

  void loadStream(std::istream& in)
  {
    rows.clear();
    std::string line;
    while (std::getline(in, line)) {
      if (line.empty() || line[0] == '#') continue;
      std::istringstream row(line);
      std::string a, b;
      double g = 0.0, c = 0.0;
      if (!(row >> a >> b >> g >> c)) continue;
      rows[a + "-" + b].emplace_back(g, c);
    }
    for (auto& kv : rows) std::sort(kv.second.begin(), kv.second.end());
    loaded = true;
  }

  double query(const std::string& key, double gap) const
  {
    const auto it = rows.find(key);
    if (it == rows.end() || it->second.empty()) return 0.0;
    const auto& v = it->second;
    if (gap <= v.front().first) return v.front().second;
    if (gap >= v.back().first) return v.back().second;
    for (std::size_t i = 1; i < v.size(); ++i) {
      if (gap <= v[i].first) {
        const double w = (gap - v[i - 1].first) / (v[i].first - v[i - 1].first);
        return v[i - 1].second * (1.0 - w) + v[i].second * w;
      }
    }
    return v.back().second;
  }
};

struct RetentionCurve
{
  std::vector<double> cov;
  std::vector<double> ret;
  std::vector<double> corridor_cov;
  std::vector<double> corridor_tra;

  RetentionCurve() = default;

  explicit RetentionCurve(const std::string& path)
  {
    if (path.empty()) return;
    std::ifstream in(path);
    if (!in) {
      throw std::runtime_error("cannot open retention curve file: " + path);
    }
    std::string txt((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (!loadFromJsonText(txt)) {
      throw std::runtime_error("invalid or empty retention curve JSON: " + path);
    }
  }

  static bool parsePointArray(const std::string& txt, const std::string& key,
                              std::vector<std::pair<double, double>>& pts)
  {
    pts.clear();
    const auto pos = txt.find(key);
    if (pos == std::string::npos) return false;
    std::size_t i = txt.find('[', pos);
    if (i == std::string::npos) return false;
    ++i;
    while (i < txt.size()) {
      const auto lb = txt.find('[', i);
      if (lb == std::string::npos) break;
      const auto rb = txt.find(']', lb);
      if (rb == std::string::npos) break;
      const auto comma = txt.find(',', lb);
      if (comma != std::string::npos && comma < rb) {
        const double c = std::stod(txt.substr(lb + 1, comma - lb - 1));
        const double r = std::stod(txt.substr(comma + 1, rb - comma - 1));
        pts.emplace_back(c, r);
      }
      i = rb + 1;
      const auto next_close = txt.find(']', i);
      const auto next_open = txt.find('[', i);
      if (next_open == std::string::npos || (next_close != std::string::npos && next_close < next_open)) break;
    }
    return !pts.empty();
  }

  bool loadFromJsonText(const std::string& txt)
  {
    cov.clear();
    ret.clear();
    corridor_cov.clear();
    corridor_tra.clear();

    std::vector<std::pair<double, double>> pts;
    if (!parsePointArray(txt, "\"points\"", pts)) return false;
    std::sort(pts.begin(), pts.end());
    cov.push_back(0.0);
    ret.push_back(pts.front().second);
    for (const auto& kv : pts) {
      cov.push_back(kv.first);
      ret.push_back(kv.second);
    }
    if (cov.back() < 1.0) {
      cov.push_back(1.0);
      ret.push_back(1.0);
    }

    std::vector<std::pair<double, double>> cpts;
    if (parsePointArray(txt, "\"corridor_transmission\"", cpts)) {
      std::sort(cpts.begin(), cpts.end());
      if (cpts.front().first > 0.0) {
        corridor_cov.push_back(0.0);
        corridor_tra.push_back(1.0);
      }
      for (const auto& kv : cpts) {
        corridor_cov.push_back(kv.first);
        corridor_tra.push_back(std::clamp(kv.second, 0.0, 1.0));
      }
      if (corridor_cov.back() < 1.0) {
        corridor_cov.push_back(1.0);
        corridor_tra.push_back(0.0);
      }
    }
    return true;
  }

  static double interpPiecewise(const std::vector<double>& xs, const std::vector<double>& ys, double x,
                                double empty_val)
  {
    const int n = static_cast<int>(xs.size());
    if (n == 0) return empty_val;
    if (x <= xs[0]) return ys[0];
    if (x >= xs[n - 1]) return ys[n - 1];
    for (int i = 1; i < n; ++i) {
      if (x <= xs[i]) {
        const double t = (x - xs[i - 1]) / (xs[i] - xs[i - 1]);
        return ys[i - 1] * (1.0 - t) + ys[i] * t;
      }
    }
    return ys[n - 1];
  }

  double eval(double coverage) const { return interpPiecewise(cov, ret, coverage, 1.0); }

  // Analytical electrostatic wire-grating screening fallback T(c) = (1 - c) / (1 + 3.5*c)
  // used only when a library retention.json predates FDM2D-solved corridor_transmission.
  static double analyticalCorridorTransmission(double coverage)
  {
    const double c = std::clamp(coverage, 0.0, 1.0);
    return (1.0 - c) / (1.0 + 3.5 * c);
  }

  double evalCorridorTransmission(double coverage) const
  {
    if (!corridor_cov.empty()) {
      return interpPiecewise(corridor_cov, corridor_tra, coverage, 1.0);
    }
    return analyticalCorridorTransmission(coverage);
  }
};

// Pure-physics retention helper for exact crossing layer:
//   SUBSTRATE (below_lid == 0) always has unit retention (1.0);
//   non-substrate metal layers evaluate retention against exact coverage on below_lid.
inline double evaluateExactLayerRetention(int32_t cross_lid, double exact_layer_coverage,
                                          const RetentionCurve& curve)
{
  if (cross_lid <= 0) {
    return 1.0;
  }
  return curve.eval(exact_layer_coverage);
}

inline double corridorTransmission(double coverage)
{
  return RetentionCurve::analyticalCorridorTransmission(coverage);
}

}  // namespace ircx::pattern_cap
