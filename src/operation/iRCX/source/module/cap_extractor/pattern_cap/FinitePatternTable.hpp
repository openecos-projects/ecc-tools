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
#include <array>
#include <cmath>
#include <cstddef>
#include <fstream>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <shared_mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "GeometricCouplingScale.hpp"
#include "PatternCapacitanceTable.hpp"

namespace ircx::pattern_cap {

class FinitePatternLibrary
{
  using Wire = std::pair<double, double>;
  struct Section
  {
    std::string master, lower, upper, other;
    double width = 0.0;
    Wire finite{};
    std::vector<Wire> left, right;
  };
  struct Etch
  {
    std::vector<double> widths, gaps, values;
  };
  struct Layer
  {
    std::string name;
    double width = 0.0, wmin = 0.0, smin = 0.0, bottom = 0.0, top = 0.0;
    std::vector<Etch> etch;
  };
  static constexpr std::size_t kMaxFeatures = 22;
  static constexpr std::size_t kMaxCaps = 10;
  static constexpr std::size_t kNeighbors = 64;
  struct Sample
  {
    std::array<double, kMaxFeatures> x{};
    std::array<double, kMaxCaps> c{}, logc{};
  };
  using GroupKey = std::array<std::size_t, 6>;

  double window_ = 0.0;
  bool separated_crossing_ = false;
  bool normalized_ = false;
  bool curvature_ = true;
  bool kernel_coordinate_ = true;
  std::vector<Layer> layers_;
  std::map<GroupKey, std::vector<Sample>> groups_;
  struct CacheShard
  {
    mutable std::shared_mutex mutex;
    std::unordered_map<std::string, TableQueryResult> values;
  };
  mutable std::array<CacheShard, 256> cache_;

  static std::string word(std::istream& in)
  {
    std::string s;
    if (!(in >> s)) throw std::runtime_error("truncated finite capacitance table");
    return s;
  }
  static double number(std::istream& in)
  {
    double v = 0.0;
    if (!(in >> v) || !std::isfinite(v)) throw std::runtime_error("invalid finite table number");
    return v;
  }
  static std::size_t count(std::istream& in, std::size_t low, std::size_t high)
  {
    long long v = 0;
    if (!(in >> v) || v < static_cast<long long>(low) || v > static_cast<long long>(high)) {
      throw std::runtime_error("invalid finite table dimension");
    }
    return static_cast<std::size_t>(v);
  }
  static std::vector<double> numbers(std::istream& in, std::size_t size)
  {
    std::vector<double> v(size);
    for (auto& x : v) x = number(in);
    return v;
  }
  static void increasing(const std::vector<double>& v)
  {
    for (std::size_t i = 1; i < v.size(); ++i) {
      if (v[i] <= v[i - 1]) throw std::runtime_error("invalid etch axis");
    }
  }
  std::size_t layerIndex(const std::string& name) const
  {
    for (std::size_t i = 0; i < layers_.size(); ++i) {
      if (layers_[i].name == name) return i;
    }
    throw std::runtime_error("unknown layer in finite capacitance table: " + name);
  }
  static bool decode(const std::string& key, Section& s)
  {
    std::istringstream in(key);
    double scale = 0.0, width = 0.0;
    int nl = 0, nr = 0;
    if (!(in >> s.master >> s.lower >> s.upper >> scale >> width >> nl >> nr) || !std::isfinite(scale) ||
        scale <= 0.0 || !std::isfinite(width) || width <= 0.0 || nl < 0 || nl > 3 || nr < 0 || nr > 3) {
      return false;
    }
    s.width = width / scale;
    for (int side = 0; side < 2; ++side) {
      auto& wires = (side == 0) ? s.left : s.right;
      double edge = (side == 0 ? -0.5 : 0.5) * s.width;
      const int n = (side == 0) ? nl : nr;
      for (int j = 0; j < n; ++j) {
        double a = 0.0, b = 0.0;
        if (!(in >> a >> b) || !std::isfinite(a) || !std::isfinite(b)) return false;
        a /= scale;
        b /= scale;
        if (a >= b || (side == 0 ? b >= edge : a <= edge)) return false;
        wires.emplace_back(a, b);
        edge = (side == 0) ? a : b;
      }
    }
    std::string bar;
    double unit = 0.0, a = 0.0, b = 0.0;
    if (!(in >> bar >> s.other >> unit >> a >> b) || bar != "|" || !std::isfinite(unit) || unit <= 0.0 ||
        !std::isfinite(a) || !std::isfinite(b) || a >= b) {
      return false;
    }
    s.finite = {a / unit, b / unit};
    in >> std::ws;
    return in.eof();
  }
  bool inDomain(const Section& s, std::size_t m) const
  {
    if (s.lower != "SUBSTRATE" && layerIndex(s.lower) >= m) throw std::runtime_error("invalid lower context");
    if (s.upper != "-" && layerIndex(s.upper) <= m) throw std::runtime_error("invalid upper context");
    const auto v = layerIndex(s.other);
    if (std::max(m, v) - std::min(m, v) != 1 || (s.lower != "SUBSTRATE" && layerIndex(s.lower) >= std::min(m, v)) ||
        (s.upper != "-" && layerIndex(s.upper) <= std::max(m, v))) {
      return false;
    }
    const auto& vl = layers_[v];
    const double vw = s.finite.second - s.finite.first;
    if (vw < 0.5 * std::min(vl.width, vl.wmin) - 1e-9 || vw > std::max(8.0, 4.0 * vl.width) + 1e-9 ||
        std::max({0.0, s.finite.first - s.width * 0.5, -s.width * 0.5 - s.finite.second}) > window_ + 1e-9) {
      return false;
    }
    const auto& l = layers_[m];
    const double low = 0.5 * std::min(l.width, l.wmin);
    const double high = std::max(8.0, 4.0 * l.width);
    const double tol = 1e-9;
    auto widthOK = [&](double w) { return w >= low - tol && w <= high + tol; };
    if (!widthOK(s.width)) return false;
    for (int side = 0; side < 2; ++side) {
      double edge = s.width * 0.5;
      for (const auto& [a, b] : (side == 0 ? s.left : s.right)) {
        const double near = (side == 0) ? -b : a;
        const double far = (side == 0) ? -a : b;
        if (!widthOK(b - a) || near - edge < 0.25 * l.smin - tol || near - s.width * 0.5 > window_ + tol) {
          return false;
        }
        edge = far;
      }
    }
    return true;
  }
  struct Bracket
  {
    std::size_t lo, hi;
    double t;
  };
  static Bracket bracket(const std::vector<double>& axis, double x)
  {
    const auto it = std::lower_bound(axis.begin(), axis.end(), x);
    const auto hi = (it == axis.end()) ? axis.size() - 1 : static_cast<std::size_t>(it - axis.begin());
    const auto lo = (hi == 0 || x >= axis.back()) ? hi : hi - 1;
    return {lo, hi, lo == hi ? 0.0 : (x - axis[lo]) / (axis[hi] - axis[lo])};
  }
  static double shift(const Etch& e, double w, double g)
  {
    const auto a = bracket(e.widths, w);
    const auto b = bracket(e.gaps, g);
    auto at = [&](std::size_t i, std::size_t j) { return e.values[i * e.gaps.size() + j]; };
    return (1.0 - a.t) * ((1.0 - b.t) * at(a.lo, b.lo) + b.t * at(a.lo, b.hi)) +
           a.t * ((1.0 - b.t) * at(a.hi, b.lo) + b.t * at(a.hi, b.hi));
  }
  bool applyEtch(Section& s, const Layer& layer) const
  {
    std::vector<Wire> wires{{-s.width * 0.5, s.width * 0.5}};
    wires.insert(wires.end(), s.left.begin(), s.left.end());
    wires.insert(wires.end(), s.right.begin(), s.right.end());
    std::vector<std::size_t> order(wires.size());
    for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::sort(order.begin(), order.end(), [&](auto a, auto b) { return wires[a].first < wires[b].first; });
    for (const auto& e : layer.etch) {
      auto updated = wires;
      for (std::size_t k = 0; k < order.size(); ++k) {
        const auto i = order[k];
        const auto [a, b] = wires[i];
        const double left = k ? a - wires[order[k - 1]].second : std::numeric_limits<double>::infinity();
        const double right = (k + 1 < order.size()) ? wires[order[k + 1]].first - b : std::numeric_limits<double>::infinity();
        const double lo = a + shift(e, b - a, left);
        const double hi = b - shift(e, b - a, right);
        if (!std::isfinite(lo) || !std::isfinite(hi) || lo >= hi) return false;
        updated[i] = {lo, hi};
      }
      for (std::size_t k = 1; k < order.size(); ++k) {
        if (updated[order[k - 1]].second >= updated[order[k]].first) return false;
      }
      wires = std::move(updated);
    }
    const auto [a, b] = wires[0];
    const double center = (a + b) * 0.5;
    s.width = b - a;
    std::size_t i = 1;
    for (auto* side : {&s.left, &s.right}) {
      for (auto& wire : *side) {
        wire = {wires[i].first - center, wires[i].second - center};
        ++i;
      }
    }
    auto [fa, fb] = s.finite;
    for (const auto& e : layers_[layerIndex(s.other)].etch) {
      const double d = shift(e, fb - fa, std::numeric_limits<double>::infinity());
      fa += d;
      fb -= d;
      if (!std::isfinite(fa) || !std::isfinite(fb) || fa >= fb) return false;
    }
    s.finite = {fa - center, fb - center};
    return true;
  }

  GroupKey groupKey(const Section& s, std::size_t m) const
  {
    return {m, s.lower == "SUBSTRATE" ? 0 : layerIndex(s.lower) + 1, s.upper == "-" ? 0 : layerIndex(s.upper) + 1,
            s.left.size(), s.right.size(), layerIndex(s.other)};
  }
  static Section reflect(const Section& s)
  {
    auto r = s;
    r.left.clear();
    r.right.clear();
    r.finite = {-s.finite.second, -s.finite.first};
    for (auto [a, b] : s.right) r.left.emplace_back(-b, -a);
    for (auto [a, b] : s.left) r.right.emplace_back(-b, -a);
    return r;
  }
  std::vector<double> reflectCaps(const std::vector<double>& c, std::size_t nl) const
  {
    const auto end = c.end() - (separated_crossing_ ? 3 : 1);
    std::vector<double> r{c[0]};
    r.insert(r.end(), c.begin() + static_cast<std::ptrdiff_t>(1 + nl), end);
    r.insert(r.end(), c.begin() + 1, c.begin() + static_cast<std::ptrdiff_t>(1 + nl));
    r.insert(r.end(), end, c.end());
    return r;
  }
  std::array<double, kMaxFeatures> encode(const Section& s, std::size_t m) const
  {
    const auto& l = layers_[m];
    std::array<double, kMaxFeatures> x{};
    std::size_t i = 0;
    x[i++] = std::log(s.width / l.width);
    for (int side = 0; side < 2; ++side) {
      double edge = s.width * 0.5;
      std::size_t rank = 0;
      for (auto [a, b] : (side == 0 ? s.left : s.right)) {
        const double near = (side == 0) ? -b : a;
        const double far = (side == 0) ? -a : b;
        x[i++] = 0.5 * std::log((b - a) / l.width);
        x[i++] = std::log1p((near - edge) / l.smin) / static_cast<double>(rank + 1);
        x[i++] = 0.5 * std::log1p((near - s.width * 0.5) / l.smin) / static_cast<double>(rank + 1);
        edge = far;
        ++rank;
      }
    }
    const auto& v = layers_[layerIndex(s.other)];
    const double separation = std::max(v.bottom - l.top, l.bottom - v.top);
    x[i++] = 0.5 * std::log((s.finite.second - s.finite.first) / v.width);
    x[i++] = std::asinh((s.finite.first + s.finite.second) * 0.5 / separation);
    if (kernel_coordinate_) x[i++] = std::log(couplingScale(s, m));
    for (double val : x) {
      if (!std::isfinite(val)) throw std::runtime_error("nonfinite table coordinate");
    }
    return x;
  }
  void add(const Section& section, const std::vector<double>& c)
  {
    const auto m = layerIndex(section.master);
    if (!inDomain(section, m)) throw std::runtime_error("table sample outside declared domain");
    auto s = section;
    if (!applyEtch(s, layers_[m])) throw std::runtime_error("invalid etched table sample");
    Sample sample;
    sample.x = encode(s, m);
    for (std::size_t j = 0; j < c.size(); ++j) sample.c[j] = c[j];
    if (normalized_) sample.c[c.size() - 1] /= couplingScale(s, m);
    groups_[groupKey(s, m)].push_back(sample);
  }
  double couplingScale(const Section& s, std::size_t m) const
  {
    const auto& a = layers_[m];
    const auto& b = layers_[layerIndex(s.other)];
    return geometricCouplingScale(s.width, s.finite.second - s.finite.first,
                                  (s.finite.first + s.finite.second) * 0.5,
                                  std::max(b.bottom - a.top, a.bottom - b.top));
  }
  std::vector<double> interpolate(const std::vector<Sample>& samples, const std::array<double, kMaxFeatures>& x,
                                  std::size_t nf, std::size_t nc) const
  {
    thread_local std::vector<std::pair<double, std::size_t>> distances;
    distances.clear();
    if (distances.capacity() < samples.size()) distances.reserve(samples.size());
    for (std::size_t i = 0; i < samples.size(); ++i) {
      double d = 0.0;
      for (std::size_t j = 0; j < nf; ++j) {
        const auto v = x[j] - samples[i].x[j];
        d += v * v;
      }
      distances.emplace_back(d, i);
    }
    const auto k = std::min(kNeighbors, distances.size());
    std::partial_sort(distances.begin(), distances.begin() + static_cast<std::ptrdiff_t>(k), distances.end());
    if (distances[0].first < 1e-24) {
      const auto& c = samples[distances[0].second].c;
      return {c.begin(), c.begin() + static_cast<std::ptrdiff_t>(nc)};
    }
    constexpr auto nmax = kMaxFeatures + 7;
    std::array<std::array<double, nmax + kMaxCaps>, nmax> a{};
    std::array<double, kMaxCaps> lower, upper;
    lower.fill(std::numeric_limits<double>::infinity());
    upper.fill(-std::numeric_limits<double>::infinity());
    std::array<double, kNeighbors> w{};
    double sum = 0.0;
    for (std::size_t i = 0; i < k; ++i) {
      w[i] = std::pow(distances[0].first / distances[i].first, 1.5);
      sum += w[i];
    }
    const auto n = nf + 1 + (curvature_ ? 6 : 0);
    for (std::size_t i = 0; i < k; ++i) {
      const auto& s = samples[distances[i].second];
      std::array<double, nmax> row{};
      row[0] = 1.0;
      for (std::size_t j = 0; j < nf; ++j) row[j + 1] = s.x[j] - x[j];
      if (curvature_) {
        const std::array<std::size_t, 3> primary{0, nf - (kernel_coordinate_ ? 3 : 2), nf - 1};
        auto pos = nf + 1;
        for (std::size_t j = 0; j < 3; ++j) {
          for (std::size_t q = j; q < 3; ++q) {
            row[pos++] = row[primary[j] + 1] * row[primary[q] + 1];
          }
        }
      }
      const auto weight = w[i] / sum;
      for (std::size_t j = 0; j < n; ++j) {
        for (std::size_t q = 0; q < n; ++q) a[j][q] += weight * row[j] * row[q];
        for (std::size_t q = 0; q < nc; ++q) a[j][n + q] += weight * row[j] * s.logc[q];
      }
      for (std::size_t q = 0; q < nc; ++q) {
        lower[q] = std::min(lower[q], s.logc[q]);
        upper[q] = std::max(upper[q], s.logc[q]);
      }
    }
    for (std::size_t j = 0; j < n; ++j) a[j][j] += j ? 1e-4 : 1e-12;
    for (std::size_t col = 0; col < n; ++col) {
      auto pivot = col;
      for (std::size_t j = col + 1; j < n; ++j) {
        if (std::abs(a[j][col]) > std::abs(a[pivot][col])) pivot = j;
      }
      if (!std::isfinite(a[pivot][col]) || std::abs(a[pivot][col]) < 1e-20) {
        throw std::runtime_error("singular finite table interpolation");
      }
      std::swap(a[col], a[pivot]);
      const auto v = a[col][col];
      for (std::size_t q = col; q < n + nc; ++q) a[col][q] /= v;
      for (std::size_t j = 0; j < n; ++j) {
        if (j != col) {
          const auto factor = a[j][col];
          for (std::size_t q = col; q < n + nc; ++q) a[j][q] -= factor * a[col][q];
        }
      }
    }
    std::vector<double> result(nc);
    for (std::size_t q = 0; q < nc; ++q) {
      result[q] = std::exp(std::clamp(a[0][n + q], lower[q], upper[q]));
      if (!std::isfinite(result[q])) throw std::runtime_error("nonfinite interpolated finite capacitance");
    }
    return result;
  }
  TableQueryResult evaluate(const std::string& key) const
  {
    Section s;
    if (!decode(key, s)) return {TableStatus::geometry_fallback, {}};
    const auto m = layerIndex(s.master);
    if (!inDomain(s, m)) return {TableStatus::domain_fallback, {}};
    if (!applyEtch(s, layers_[m])) return {TableStatus::geometry_fallback, {}};
    auto x = encode(s, m);
    const auto xr = encode(reflect(s), m);
    const bool flip = s.left.size() > s.right.size() || (s.left.size() == s.right.size() && xr < x);
    if (flip) {
      s = reflect(s);
      x = xr;
    }
    const auto it = groups_.find(groupKey(s, m));
    if (it == groups_.end()) return {TableStatus::domain_fallback, {}};
    const auto n = s.left.size() + s.right.size();
    auto caps = interpolate(it->second, x, 3 + static_cast<std::size_t>(kernel_coordinate_) + 3 * n,
                            2 + n + (separated_crossing_ ? 2 : 0));
    if (normalized_) caps.back() *= couplingScale(s, m);
    if (flip) caps = reflectCaps(caps, s.left.size());
    if (separated_crossing_) {
      if (s.lower == "SUBSTRATE") caps[1 + n] = 1.0;
      if (s.upper == "-") caps[2 + n] = 1.0;
    }
    return {TableStatus::ok, std::move(caps)};
  }

  void configureMode(std::string_view mode)
  {
    if (mode.empty() || mode == "kernel_coordinate") {
      normalized_ = false;
      curvature_ = true;
      kernel_coordinate_ = true;
    } else if (mode == "raw_curvature") {
      normalized_ = false;
      curvature_ = true;
      kernel_coordinate_ = false;
    } else if (mode == "normalized_curvature") {
      normalized_ = true;
      curvature_ = true;
      kernel_coordinate_ = false;
    } else if (mode == "legacy_raw") {
      normalized_ = false;
      curvature_ = false;
      kernel_coordinate_ = false;
    } else if (mode == "legacy_normalized") {
      normalized_ = true;
      curvature_ = false;
      kernel_coordinate_ = false;
    } else {
      throw std::runtime_error("invalid finite interpolation mode: " + std::string(mode));
    }
  }

  void loadStream(std::istream& in)
  {
    const auto format = word(in);
    separated_crossing_ = (format == "IRCX_FINITE_TABLE_V2");
    if (!separated_crossing_ && format != "IRCX_FINITE_TABLE_V1") {
      throw std::runtime_error("invalid finite capacitance table format");
    }
    window_ = number(in);
    if (window_ <= 0.0) throw std::runtime_error("invalid finite pattern window");
    const auto nl = count(in, 1, 128);
    for (std::size_t i = 0; i < nl; ++i) {
      Layer l;
      l.name = word(in);
      l.width = number(in);
      l.wmin = number(in);
      l.smin = number(in);
      l.bottom = number(in);
      l.top = number(in);
      if (l.width <= 0.0 || l.wmin <= 0.0 || l.smin <= 0.0 || l.top <= l.bottom) {
        throw std::runtime_error("invalid process geometry");
      }
      for (const auto& previous : layers_) {
        if (l.name == previous.name) throw std::runtime_error("duplicate process layer");
      }
      const auto nt = count(in, 0, 32);
      for (std::size_t j = 0; j < nt; ++j) {
        const auto nw = count(in, 1, 1024);
        const auto ns = count(in, 1, 1024);
        Etch e;
        e.widths = numbers(in, nw);
        e.gaps = numbers(in, ns);
        e.values = numbers(in, nw * ns);
        increasing(e.widths);
        increasing(e.gaps);
        l.etch.push_back(std::move(e));
      }
      layers_.push_back(std::move(l));
    }
    const auto rows = count(in, 1, 10000000);
    std::string line;
    std::getline(in, line);
    std::set<std::string> keys;
    for (std::size_t i = 0; i < rows; ++i) {
      if (!std::getline(in, line) || line.size() > 10000) {
        throw std::runtime_error("truncated or invalid finite table row");
      }
      const auto tab = line.find('\t');
      if (tab == std::string::npos) throw std::runtime_error("finite table row needs tab separator");
      const auto key = line.substr(0, tab);
      Section s;
      if (!decode(key, s) || !keys.insert(key).second) {
        throw std::runtime_error("invalid or duplicate finite table key");
      }
      const auto n = s.left.size() + s.right.size();
      std::istringstream values(line.substr(tab + 1));
      auto c = numbers(values, 2 + n + (separated_crossing_ ? 2 : 0));
      values >> std::ws;
      if (!values.eof()) throw std::runtime_error("trailing finite table coefficients");
      for (double v : c) {
        if (v < 0.0) throw std::runtime_error("negative finite table coefficient");
      }
      for (std::size_t j = 0; j + 1 < c.size(); ++j) {
        if (c[j] > 1.0) throw std::runtime_error("correction ratio exceeds one");
      }
      if (separated_crossing_ && ((s.lower == "SUBSTRATE" && c[1 + n] != 1.0) || (s.upper == "-" && c[2 + n] != 1.0))) {
        throw std::runtime_error("nonunit correction for absent crossing conductor");
      }
      add(s, c);
      add(reflect(s), reflectCaps(c, s.left.size()));
    }
    if (word(in) != "END") throw std::runtime_error("missing finite table terminator");
    in >> std::ws;
    if (!in.eof()) throw std::runtime_error("trailing finite table data");
    for (auto& [key, samples] : groups_) {
      std::sort(samples.begin(), samples.end(), [](const auto& a, const auto& b) { return a.x < b.x; });
      std::vector<Sample> unique;
      unique.reserve(samples.size());
      for (std::size_t i = 0; i < samples.size();) {
        auto s = samples[i];
        auto end = i + 1;
        while (end < samples.size() && samples[end].x == s.x) {
          for (std::size_t j = 0; j < kMaxCaps; ++j) s.c[j] += samples[end].c[j];
          ++end;
        }
        for (std::size_t j = 0; j < kMaxCaps; ++j) {
          s.c[j] /= static_cast<double>(end - i);
          s.logc[j] = std::log(std::max(s.c[j], 1e-18));
        }
        unique.push_back(s);
        i = end;
      }
      samples = std::move(unique);
    }
  }

 public:
  bool separatedCrossing() const { return separated_crossing_; }

  std::vector<std::pair<std::string, double>> adjacent(const std::string& master, const std::string& lower,
                                                       const std::string& upper) const
  {
    const auto m = layerIndex(master);
    std::vector<std::pair<std::string, double>> result;
    const int lo = (lower == "SUBSTRATE") ? -1 : static_cast<int>(layerIndex(lower));
    const int hi = (upper.empty() || upper == "-") ? static_cast<int>(layers_.size()) : static_cast<int>(layerIndex(upper));
    for (int n : {static_cast<int>(m) - 1, static_cast<int>(m) + 1}) {
      if (n > lo && n < hi && n >= 0 && n < static_cast<int>(layers_.size())) {
        const auto& other = layers_[static_cast<std::size_t>(n)];
        const auto& l = layers_[m];
        result.emplace_back(other.name, std::max(other.bottom - l.top, l.bottom - other.top));
      }
    }
    return result;
  }

  explicit FinitePatternLibrary(const std::string& path, std::string_view interpolation_mode = "kernel_coordinate")
  {
    configureMode(interpolation_mode);
    std::ifstream in(path);
    if (!in) throw std::runtime_error("cannot read finite capacitance table: " + path);
    loadStream(in);
  }

  explicit FinitePatternLibrary(std::istream& in, std::string_view interpolation_mode = "kernel_coordinate")
  {
    configureMode(interpolation_mode);
    loadStream(in);
  }

  TableQueryResult query(const std::string& key) const
  {
    auto& shard = cache_[std::hash<std::string>{}(key) % cache_.size()];
    {
      std::shared_lock lock(shard.mutex);
      auto it = shard.values.find(key);
      if (it != shard.values.end()) return it->second;
    }
    auto result = evaluate(key);
    {
      std::unique_lock lock(shard.mutex);
      if (shard.values.size() < 32768) shard.values.emplace(key, result);
    }
    return result;
  }
};

}  // namespace ircx::pattern_cap
