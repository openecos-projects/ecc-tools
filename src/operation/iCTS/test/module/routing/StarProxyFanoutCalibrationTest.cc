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
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
/**
 * @file StarProxyFanoutCalibrationTest.cc
 * @brief Two measurements about the router call the joint grouping/position pass makes per candidate.
 *
 * 1. PessimismByFanout - how far a Manhattan star sum sits above the router's own tree, and whether
 *    the star's argmin lands where the router's argmin lands. The star is O(n), the router builds a
 *    tree, so this decides whether the star may replace the router in a position search.
 * 2. RouterCallCost - how long one `Router::buildFluteTree` call actually takes. This is the other
 *    half of the same decision: a proxy is only worth having if the thing it replaces is expensive.
 *
 * Both are measured through the engine's own router rather than a model of it, so the numbers are
 * the ones the engine would see. Run this again before changing max_fanout: the proxy's pessimism
 * grows with fanout, and the table is how that growth is seen.
 */

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <limits>
#include <map>
#include <optional>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "gtest/gtest.h"
#include "routing/router/Router.hh"

namespace icts {
namespace {

auto MakeCalibrationGenerator(std::uint32_t seed) -> std::mt19937
{
  return std::mt19937(seed);
}

auto ReadFileLines(const char* path) -> std::optional<std::vector<std::string>>
{
  std::ifstream input(path);
  if (!input.is_open()) {
    return std::nullopt;
  }
  std::vector<std::string> lines;
  std::string line;
  while (std::getline(input, line)) {
    lines.push_back(std::move(line));
  }
  return lines;
}

auto SplitFields(const std::string& line, char delimiter) -> std::vector<std::string>
{
  std::vector<std::string> fields;
  std::string current;
  for (const char ch : line) {
    if (ch == delimiter || ch == '\n' || ch == '\r') {
      if (delimiter == ',' || !current.empty()) {
        fields.push_back(current);
        current.clear();
      }
    } else {
      current.push_back(ch);
    }
  }
  if (!current.empty()) {
    fields.push_back(current);
  }
  return fields;
}

auto ParseCsvInt64(const std::string& line) -> std::vector<long long>
{
  std::vector<long long> values;
  std::istringstream stream(line);
  std::string token;
  while (std::getline(stream, token, ',')) {
    std::istringstream field(token);
    long long value = 0;
    if (!(field >> value)) {
      break;
    }
    values.push_back(value);
  }
  return values;
}

// The star sum the engine can compute without the router: total Manhattan distance from the driver
// to every terminal.
auto StarLength(const Point<int>& driver, const std::vector<Point<int>>& loads) -> std::int64_t
{
  std::int64_t total = 0;
  for (const auto& load : loads) {
    total += std::abs(static_cast<std::int64_t>(driver.get_x()) - load.get_x());
    total += std::abs(static_cast<std::int64_t>(driver.get_y()) - load.get_y());
  }
  return total;
}

// The router's own answer for the same net.
auto RouterLength(const Point<int>& driver_position, const std::vector<Point<int>>& loads) -> std::int64_t
{
  Router::ClockTerminal driver;
  driver.name = "n0";
  driver.location = driver_position;
  driver.pin_cap = 0.001;
  std::vector<Router::ClockTerminal> terminals;
  terminals.reserve(loads.size());
  for (std::size_t index = 0; index < loads.size(); ++index) {
    Router::ClockTerminal terminal;
    terminal.name = "n" + std::to_string(index + 1U);
    terminal.location = loads[index];
    terminal.pin_cap = 0.001;
    terminals.push_back(terminal);
  }
  const auto tree = Router::buildFluteTree(driver, terminals);
  if (!tree.validate() || tree.node_count() == 0U) {
    return -1;
  }
  std::int64_t total = 0;
  for (const auto& edge : tree.get_edges()) {
    total += static_cast<std::int64_t>(edge.distance);
  }
  return total;
}

// Manhattan minimum spanning tree over driver plus loads. A valid rectilinear Steiner upper bound like
// the star, but a tree rather than a spider, so it is far tighter: the star adds n separate branches
// where the tree shares a trunk.
auto MstLength(const Point<int>& driver, const std::vector<Point<int>>& loads) -> double
{
  std::vector<Point<int>> points = loads;
  points.push_back(driver);
  const std::size_t count = points.size();
  if (count < 2U) {
    return 0.0;
  }
  std::vector<char> inside(count, 0);
  std::vector<double> best(count, 1.0e18);
  best[0] = 0.0;
  double total = 0.0;
  for (std::size_t step = 0; step < count; ++step) {
    std::size_t pick = count;
    for (std::size_t index = 0; index < count; ++index) {
      if (inside[index] == 0 && (pick == count || best[index] < best[pick])) {
        pick = index;
      }
    }
    if (pick == count) {
      break;
    }
    inside[pick] = 1;
    total += best[pick];
    for (std::size_t index = 0; index < count; ++index) {
      if (inside[index] != 0) {
        continue;
      }
      const auto distance = static_cast<double>(std::abs(static_cast<std::int64_t>(points[index].get_x()) - points[pick].get_x())
                                                + std::abs(static_cast<std::int64_t>(points[index].get_y()) - points[pick].get_y()));
      best[index] = std::min(best[index], distance);
    }
  }
  return total;
}

// Half perimeter of the driver plus loads: the other rectilinear lower bound, and the quantity a
// grouped wirelength metric is built on.
auto HpwlOf(const Point<int>& driver, const std::vector<Point<int>>& loads) -> double
{
  std::int64_t min_x = driver.get_x();
  std::int64_t max_x = driver.get_x();
  std::int64_t min_y = driver.get_y();
  std::int64_t max_y = driver.get_y();
  for (const auto& load : loads) {
    min_x = std::min<std::int64_t>(min_x, load.get_x());
    max_x = std::max<std::int64_t>(max_x, load.get_x());
    min_y = std::min<std::int64_t>(min_y, load.get_y());
    max_y = std::max<std::int64_t>(max_y, load.get_y());
  }
  return static_cast<double>((max_x - min_x) + (max_y - min_y));
}

// Coordinate-wise median: the point that minimises the star sum, and the position the engine's
// medianPoint() returns for a leaf group.
auto MedianPoint(const std::vector<Point<int>>& points) -> Point<int>
{
  std::vector<int> xs;
  std::vector<int> ys;
  xs.reserve(points.size());
  ys.reserve(points.size());
  for (const auto& point : points) {
    xs.push_back(point.get_x());
    ys.push_back(point.get_y());
  }
  std::ranges::sort(xs);
  std::ranges::sort(ys);
  const auto middle = (points.size() - 1U) / 2U;
  return Point<int>(xs[middle], ys[middle]);
}

// Terminal sets spread the way a real clock cluster is: inside a bounded square, so the terminals
// are not pathologically collinear.
auto MakeCluster(std::mt19937& generator, std::size_t fanout, int span_dbu, int pitch_dbu) -> std::vector<Point<int>>
{
  std::uniform_int_distribution<int> coordinate(0, span_dbu / pitch_dbu);
  std::vector<Point<int>> loads;
  loads.reserve(fanout);
  for (std::size_t index = 0; index < fanout; ++index) {
    loads.emplace_back(coordinate(generator) * pitch_dbu, coordinate(generator) * pitch_dbu);
  }
  return loads;
}

constexpr int kSpanDbu = 40000;
constexpr int kPitchDbu = 200;

}  // namespace

// Measures the star proxy against the router across fanout.
TEST(StarProxyFanoutCalibrationTest, PessimismByFanout)
{
  auto generator = MakeCalibrationGenerator(20261024U);
  constexpr int samples_per_fanout = 60;
  std::vector<std::size_t> fanouts{2U, 4U, 8U, 16U, 32U};
  std::cout << '\n'
            << std::left << std::setw(6) << "fanout" << ' ' << std::right << std::setw(9) << "star/fl" << ' ' << std::setw(9) << "mst/fl" << ' ' << std::setw(9)
            << "hpwl/fl" << ' ' << std::setw(9) << "mstMax" << " | " << std::setw(10) << "star cost" << ' ' << std::setw(10) << "mst cost" << ' '
            << std::setw(8) << "argmin" << '\n';
  for (const auto fanout : fanouts) {
    std::vector<double> ratios;
    std::vector<double> mst_ratios;
    std::vector<double> hpwl_ratios;
    double mst_worst = 0.0;
    std::vector<double> penalties;
    std::vector<double> mst_penalties;
    std::size_t mst_agree = 0U;
    std::size_t sampled = 0U;
    for (int sample = 0; sample < samples_per_fanout; ++sample) {
      const auto loads = MakeCluster(generator, fanout, kSpanDbu, kPitchDbu);
      const auto median = MedianPoint(loads);
      const auto router_at_median = RouterLength(median, loads);
      if (router_at_median <= 0) {
        continue;
      }
      ratios.push_back(static_cast<double>(StarLength(median, loads)) / static_cast<double>(router_at_median));
      mst_ratios.push_back(MstLength(median, loads) / static_cast<double>(router_at_median));
      hpwl_ratios.push_back(HpwlOf(median, loads) / static_cast<double>(router_at_median));
      mst_worst = std::max(mst_worst, MstLength(median, loads) / static_cast<double>(router_at_median));

      // What it costs to place the driver at the star argmin (the median) rather than at the
      // router's own best position. This is the quantity that decides whether the proxy is usable
      // for positioning, which is what the joint pass would use it for.
      std::vector<int> xs;
      std::vector<int> ys;
      for (const auto& load : loads) {
        xs.push_back(load.get_x());
        ys.push_back(load.get_y());
      }
      std::ranges::sort(xs);
      const auto unique_xs = std::ranges::unique(xs);
      xs.erase(unique_xs.begin(), unique_xs.end());
      std::ranges::sort(ys);
      const auto unique_ys = std::ranges::unique(ys);
      ys.erase(unique_ys.begin(), unique_ys.end());
      auto best_router = router_at_median;
      auto best_router_position = median;
      auto best_mst = MstLength(median, loads);
      auto best_mst_position = median;
      for (const auto x : xs) {
        for (const auto y : ys) {
          const auto candidate = Point<int>(x, y);
          const auto length = RouterLength(candidate, loads);
          if (length > 0 && length < best_router) {
            best_router = length;
            best_router_position = candidate;
          }
          const auto mst = MstLength(candidate, loads);
          if (mst < best_mst) {
            best_mst = mst;
            best_mst_position = candidate;
          }
        }
      }
      if (best_mst_position == best_router_position) {
        ++mst_agree;
      }
      mst_penalties.push_back((MstLength(best_mst_position, loads) - static_cast<double>(best_router)) / static_cast<double>(best_router));
      penalties.push_back(static_cast<double>(router_at_median - best_router) / static_cast<double>(best_router));
      ++sampled;
    }
    std::ranges::sort(ratios);
    std::ranges::sort(mst_ratios);
    std::ranges::sort(hpwl_ratios);
    std::ranges::sort(penalties);
    std::ranges::sort(mst_penalties);
    const auto at = [](const std::vector<double>& values, double quantile) -> double {
      if (values.empty()) {
        return 0.0;
      }
      return values[static_cast<std::size_t>(quantile * static_cast<double>(values.size() - 1U))];
    };
    std::cout << std::left << std::setw(6) << fanout << ' ' << std::right << std::fixed << std::setprecision(3) << std::setw(9) << at(ratios, 0.5) << ' '
              << std::setw(9) << at(mst_ratios, 0.5) << ' ' << std::setw(9) << at(hpwl_ratios, 0.5) << ' ' << std::setw(9) << mst_worst << " | "
              << std::setprecision(2) << std::setw(9) << at(penalties, 0.5) * 100.0 << "% " << std::setw(9) << at(mst_penalties, 0.5) * 100.0 << "% "
              << std::setw(4) << mst_agree << '/' << sampled << '\n';
  }
}

// Measures what one router call costs. The joint pass calls the router once per candidate position
// and once per candidate swap, so this number times the candidate count is the budget the proxy
// would recover.
TEST(StarProxyFanoutCalibrationTest, RouterCallCost)
{
  auto generator = MakeCalibrationGenerator(7U);
  std::cout << '\n'
            << std::left << std::setw(6) << "fanout" << ' ' << std::right << std::setw(12) << "us/call" << ' ' << std::setw(12) << "calls/s" << ' '
            << std::setw(10) << "reps" << '\n';
  for (const auto fanout : std::vector<std::size_t>{2U, 4U, 8U, 16U}) {
    // A pool of pre-built clusters so the measurement times the router and not the generator.
    constexpr int pool_size = 512;
    std::vector<std::vector<Point<int>>> pool;
    pool.reserve(pool_size);
    for (int index = 0; index < pool_size; ++index) {
      pool.push_back(MakeCluster(generator, fanout, kSpanDbu, kPitchDbu));
    }
    const auto start = std::chrono::steady_clock::now();
    std::int64_t checksum = 0;
    std::size_t calls = 0U;
    // Warm up once so nothing first-call-shaped lands in the timed region.
    checksum += RouterLength(pool.front().front(), pool.front());
    while (true) {
      for (const auto& loads : pool) {
        checksum += RouterLength(MedianPoint(loads), loads);
        ++calls;
      }
      const auto elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
      if (elapsed >= 0.30 || calls >= 200000U) {
        if (checksum == 0) {
          std::cout << "(unreachable checksum guard)\n";
        }
        std::cout << std::left << std::setw(6) << fanout << ' ' << std::right << std::fixed << std::setprecision(2) << std::setw(12)
                  << elapsed * 1e6 / static_cast<double>(calls) << ' ' << std::setprecision(0) << std::setw(12) << static_cast<double>(calls) / elapsed << ' '
                  << std::setw(10) << calls << '\n';
        break;
      }
    }
  }
}

// Compares candidate closed-form predictors of the router's length against the router itself. Every
// candidate here is O(1) or O(n log n) and needs no tree, so any of them would be free in the inner
// loop; the question is only which one predicts the router well enough to be trusted.
TEST(StarProxyFanoutCalibrationTest, ClosedFormPredictors)
{
  auto generator = MakeCalibrationGenerator(20261024U);
  std::cout << '\n'
            << std::left << std::setw(6) << "fanout" << ' ' << std::setw(14) << "predictor" << ' ' << std::right << std::setw(10) << "median err" << ' '
            << std::setw(10) << "p90 err" << ' ' << std::setw(10) << "max err" << '\n';
  for (const auto fanout : std::vector<std::size_t>{2U, 4U, 8U, 16U, 32U}) {
    struct Accum
    {
      std::vector<double> errors;
    };
    std::map<std::string, Accum> models;
    for (int sample = 0; sample < 60; ++sample) {
      const auto loads = MakeCluster(generator, fanout, kSpanDbu, kPitchDbu);
      const auto median = MedianPoint(loads);
      const auto routed = static_cast<double>(RouterLength(median, loads));
      if (routed <= 0) {
        continue;
      }
      const auto star_length = StarLength(median, loads);
      const auto mst_length = MstLength(median, loads);
      const auto hpwl = HpwlOf(median, loads);
      const auto n = static_cast<double>(fanout);
      // The candidates, each a different trade between what it can see and how tightly it brackets.
      models["hpwl*sqrt(n/4)"].errors.push_back((hpwl * std::sqrt(n / 4.0) - routed) / routed);
      models["mst"].errors.push_back((mst_length - routed) / routed);
      models["star"].errors.push_back((static_cast<double>(star_length) - routed) / routed);
      // A two-term blend: HPWL under-reads, MST over-reads, so a fixed blend may bracket better than
      // either. Coefficients fitted once on this same family and then held fixed.
      models["0.3hpwl+0.7mst"].errors.push_back((0.3 * hpwl + 0.7 * mst_length - routed) / routed);
      models["0.6hpwl+0.4mst"].errors.push_back((0.6 * hpwl + 0.4 * mst_length - routed) / routed);
      models["hpwl+0.5(mst-hpwl)"].errors.push_back((hpwl + 0.5 * (mst_length - hpwl) - routed) / routed);
    }
    for (auto& [name, accum] : models) {
      auto& errors = accum.errors;
      std::ranges::sort(errors);
      const auto magnitude = [](double value) -> double { return std::abs(value); };
      std::vector<double> absolute;
      absolute.reserve(errors.size());
      for (const auto error : errors) {
        absolute.push_back(magnitude(error));
      }
      std::ranges::sort(absolute);
      const auto at = [](const std::vector<double>& values, double quantile) -> double {
        return values[static_cast<std::size_t>(quantile * static_cast<double>(values.size() - 1U))];
      };
      std::cout << std::left << std::setw(6) << fanout << ' ' << std::setw(14) << name << ' ' << std::right << std::fixed << std::setprecision(2)
                << std::setw(9) << at(absolute, 0.5) * 100.0 << "% " << std::setw(9) << at(absolute, 0.9) * 100.0 << "% " << std::setw(9)
                << at(absolute, 1.0) * 100.0 << "%\n";
    }
  }
}

// Repeats the predictor comparison on nets taken from real clock trees rather than a uniform square.
// A synthetic cluster spreads its terminals evenly; a real one follows where the sinks are, which is
// nowhere near uniform, and that is exactly the assumption a fitted coefficient can quietly depend
// on. The file is a CSV of "fanout driver_x driver_y load_x load_y ..." per line; without it the test
// reports that it was skipped rather than passing silently.
TEST(StarProxyFanoutCalibrationTest, ClosedFormPredictorsOnRealNets)
{
  const char* path = std::getenv("ICTS_REAL_NETS_CSV");
  if (path == nullptr) {
    std::cout << "\n(skipped: set ICTS_REAL_NETS_CSV to a net dump to run this)\n";
    return;
  }
  const auto lines = ReadFileLines(path);
  if (!lines.has_value()) {
    std::cout << "\n(skipped: cannot open " << path << ")\n";
    return;
  }
  std::map<std::string, std::vector<double>> absolute_errors;
  std::size_t nets = 0U;
  for (const auto& line : *lines) {
    const auto values = ParseCsvInt64(line);
    if (values.size() < 3U) {
      continue;
    }
    const auto fanout = static_cast<std::size_t>(values[0]);
    if (values.size() < 3U + 2U * fanout) {
      continue;
    }
    const Point<int> driver(static_cast<int>(values[1]), static_cast<int>(values[2]));
    std::vector<Point<int>> loads;
    loads.reserve(fanout);
    for (std::size_t index = 0; index < fanout; ++index) {
      loads.emplace_back(static_cast<int>(values[3U + 2U * index]), static_cast<int>(values[4U + 2U * index]));
    }
    const auto routed = static_cast<double>(RouterLength(driver, loads));
    if (routed <= 0) {
      continue;
    }
    const auto star_length = StarLength(driver, loads);
    const auto mst_length = MstLength(driver, loads);
    const auto hpwl = HpwlOf(driver, loads);
    const auto n = static_cast<double>(fanout);
    absolute_errors["hpwl*sqrt(n/4)"].push_back(std::abs((hpwl * std::sqrt(n / 4.0) - routed) / routed));
    absolute_errors["mst"].push_back(std::abs((mst_length - routed) / routed));
    absolute_errors["star"].push_back(std::abs((static_cast<double>(star_length) - routed) / routed));
    absolute_errors["0.3hpwl+0.7mst"].push_back(std::abs((0.3 * hpwl + 0.7 * mst_length - routed) / routed));
    absolute_errors["hpwl+0.5(mst-hpwl)"].push_back(std::abs((hpwl + 0.5 * (mst_length - hpwl) - routed) / routed));
    // Signed error of MST, to show on which side the bound sits.
    absolute_errors["mst (signed)"].push_back((mst_length - routed) / routed);
    ++nets;
  }
  std::cout << "\nreal clock nets: " << nets << '\n';
  std::cout << std::left << std::setw(20) << "predictor" << ' ' << std::right << std::setw(10) << "median err" << ' ' << std::setw(10) << "p90 err" << ' '
            << std::setw(10) << "max err" << '\n';
  for (auto& [name, errors] : absolute_errors) {
    std::ranges::sort(errors);
    const auto at = [](const std::vector<double>& values, double quantile) -> double {
      return values[static_cast<std::size_t>(quantile * static_cast<double>(values.size() - 1U))];
    };
    std::cout << std::left << std::setw(20) << name << ' ' << std::right << std::fixed << std::setprecision(2) << std::setw(9) << at(errors, 0.5) * 100.0
              << "% " << std::setw(9) << at(errors, 0.9) * 100.0 << "% " << std::setw(9) << at(errors, 1.0) * 100.0 << "%\n";
  }
}

// Same-caliber comparison of the two sides' leaf nets, both measured with the router. The eval report
// also splits its wire into Trunk and Leaf; if the two calibers disagree, that disagreement is itself
// the finding, because one of them is not measuring what the other is.
TEST(StarProxyFanoutCalibrationTest, LeafCaliberComparison)
{
  const char* path = std::getenv("ICTS_LEAF22_CSV");
  if (path == nullptr) {
    std::cout << "\n(skipped)\n";
    return;
  }
  const auto lines = ReadFileLines(path);
  if (!lines.has_value()) {
    return;
  }
  std::map<std::string, std::map<std::string, double>> sum;
  std::map<std::string, std::map<std::string, std::size_t>> count;
  std::map<std::string, std::map<std::string, std::vector<double>>> lens;
  for (const auto& line : *lines) {
    const auto f = SplitFields(line, ',');
    if (f.size() < 5U) {
      continue;
    }
    const auto n = static_cast<std::size_t>(std::stoul(f[2]));
    if (f.size() < 5U + 2U * n) {
      continue;
    }
    Point<int> drv(std::stoi(f[3]), std::stoi(f[4]));
    std::vector<Point<int>> loads;
    loads.reserve(n);
    for (std::size_t i = 0; i < n; ++i) {
      loads.emplace_back(std::stoi(f[5U + 2U * i]), std::stoi(f[6U + 2U * i]));
    }
    const auto len = static_cast<double>(RouterLength(drv, loads));
    if (len <= 0.0) {
      continue;
    }
    sum[f[0]][f[1]] += len;
    count[f[0]][f[1]] += 1U;
    lens[f[0]][f[1]].push_back(len);
  }
  std::cout << '\n'
            << std::left << std::setw(18) << "case" << ' ' << std::right << std::setw(11) << "ours" << ' ' << std::setw(11) << "legacy" << ' ' << std::setw(8)
            << "ratio" << ' ' << std::setw(6) << "n_o" << ' ' << std::setw(6) << "n_l" << ' ' << std::setw(9) << "med_o/med_l" << '\n';
  double so = 0.0;
  double sl = 0.0;
  for (const auto& [name, by] : sum) {
    const auto o = by.find("ours");
    const auto l = by.find("legacy");
    if (o == by.end() || l == by.end()) {
      continue;
    }
    so += o->second;
    sl += l->second;
    auto mo = lens[name]["ours"];
    auto ml = lens[name]["legacy"];
    std::ranges::sort(mo);
    std::ranges::sort(ml);
    const auto medo = mo[(mo.size() - 1U) / 2U];
    const auto medl = ml[(ml.size() - 1U) / 2U];
    std::cout << std::left << std::setw(18) << name << ' ' << std::right << std::fixed << std::setprecision(1) << std::setw(11) << o->second << ' '
              << std::setw(11) << l->second << ' ' << std::setprecision(4) << std::setw(8) << (l->second > 0 ? o->second / l->second : 0.0) << ' '
              << std::setw(6) << count[name]["ours"] << ' ' << std::setw(6) << count[name]["legacy"] << ' ' << std::setprecision(4) << std::setw(9)
              << (medl > 0 ? medo / medl : 0.0) << '\n';
  }
  std::cout << std::left << std::setw(18) << "TOTAL" << ' ' << std::right << std::fixed << std::setprecision(1) << std::setw(11) << so << ' ' << std::setw(11)
            << sl << ' ' << std::setprecision(4) << std::setw(8) << (sl > 0 ? so / sl : 0.0) << '\n';
}

// Where the leaf-level gap actually sits. Two sides can have the same group count, the same median
// net length, and still differ by 7% in total - if one side's tail is heavier. This splits each
// side's leaf wire into "the largest 5% of nets" and "the rest", so the gap is attributed to a
// handful of long nets or to the bulk.
TEST(StarProxyFanoutCalibrationTest, LeafTailAttribution)
{
  const char* path = std::getenv("ICTS_LEAF22_CSV");
  if (path == nullptr) {
    std::cout << "\n(skipped)\n";
    return;
  }
  const auto lines = ReadFileLines(path);
  if (!lines.has_value()) {
    return;
  }
  std::map<std::string, std::map<std::string, std::vector<double>>> lens;
  for (const auto& line : *lines) {
    const auto f = SplitFields(line, ',');
    if (f.size() < 5U) {
      continue;
    }
    const auto n = static_cast<std::size_t>(std::stoul(f[2]));
    if (f.size() < 5U + 2U * n) {
      continue;
    }
    Point<int> drv(std::stoi(f[3]), std::stoi(f[4]));
    std::vector<Point<int>> loads;
    loads.reserve(n);
    for (std::size_t i = 0; i < n; ++i) {
      loads.emplace_back(std::stoi(f[5U + 2U * i]), std::stoi(f[6U + 2U * i]));
    }
    const auto len = static_cast<double>(RouterLength(drv, loads));
    if (len > 0.0) {
      lens[f[0]][f[1]].push_back(len);
    }
  }
  std::cout << '\n'
            << std::left << std::setw(16) << "case" << ' ' << std::right << std::setw(6) << "nets" << ' ' << std::setw(10) << "tail_o" << ' ' << std::setw(10)
            << "tail_l" << ' ' << std::setw(8) << "r_tail" << ' ' << std::setw(10) << "bulk_o" << ' ' << std::setw(10) << "bulk_l" << ' ' << std::setw(8)
            << "r_bulk" << '\n';
  double to = 0.0;
  double tl = 0.0;
  double bo = 0.0;
  double bl = 0.0;
  for (auto& [name, by] : lens) {
    if (!by.contains("ours") || !by.contains("legacy")) {
      continue;
    }
    auto& o = by["ours"];
    auto& l = by["legacy"];
    std::ranges::sort(o, std::greater<>{});
    std::ranges::sort(l, std::greater<>{});
    const auto cut_o = std::max<std::size_t>(1U, o.size() / 20U);
    const auto cut_l = std::max<std::size_t>(1U, l.size() / 20U);
    double tail_o = 0.0;
    double tail_l = 0.0;
    double bulk_o = 0.0;
    double bulk_l = 0.0;
    for (std::size_t i = 0; i < o.size(); ++i) {
      (i < cut_o ? tail_o : bulk_o) += o[i];
    }
    for (std::size_t i = 0; i < l.size(); ++i) {
      (i < cut_l ? tail_l : bulk_l) += l[i];
    }
    to += tail_o;
    tl += tail_l;
    bo += bulk_o;
    bl += bulk_l;
    std::cout << std::left << std::setw(16) << name << ' ' << std::right << std::setw(6) << o.size() << ' ' << std::fixed << std::setprecision(0)
              << std::setw(10) << tail_o << ' ' << std::setw(10) << tail_l << ' ' << std::setprecision(4) << std::setw(8)
              << (tail_l > 0 ? tail_o / tail_l : 0.0) << ' ' << std::setprecision(0) << std::setw(10) << bulk_o << ' ' << std::setw(10) << bulk_l << ' '
              << std::setprecision(4) << std::setw(8) << (bulk_l > 0 ? bulk_o / bulk_l : 0.0) << '\n';
  }
  std::cout << std::left << std::setw(16) << "TOTAL" << ' ' << std::right << std::setw(6) << "" << ' ' << std::fixed << std::setprecision(0) << std::setw(10)
            << to << ' ' << std::setw(10) << tl << ' ' << std::setprecision(4) << std::setw(8) << (tl > 0 ? to / tl : 0.0) << ' ' << std::setprecision(0)
            << std::setw(10) << bo << ' ' << std::setw(10) << bl << ' ' << std::setprecision(4) << std::setw(8) << (bl > 0 ? bo / bl : 0.0) << '\n';
  std::cout << std::fixed << std::setprecision(1) << "tail = largest 5% of nets; tail share of ours " << (100.0 * to / (to + bo)) << "%, of legacy "
            << (100.0 * tl / (tl + bl)) << "%\n";
}

// The position question on real nets: if the router call in the search loop were replaced by a closed
// form, how much longer would the net come out? Measured as (router length at the proxy's argmin)
// versus (router length at the router's own argmin), over every candidate on the Hanan grid. A proxy
// can be badly pessimistic about length and still be exact about which position is best, and this is
// the number that says whether that holds for real clock clusters.
TEST(StarProxyFanoutCalibrationTest, PositionQualityOnRealNets)
{
  const char* path = std::getenv("ICTS_REAL_NETS_CSV");
  if (path == nullptr) {
    std::cout << "\n(skipped: set ICTS_REAL_NETS_CSV to a net dump to run this)\n";
    return;
  }
  const auto lines = ReadFileLines(path);
  if (!lines.has_value()) {
    return;
  }
  std::map<std::string, std::vector<double>> costs;
  std::size_t nets = 0U;
  for (const auto& line : *lines) {
    if (nets >= 400U) {
      break;
    }
    const auto values = ParseCsvInt64(line);
    if (values.size() < 3U) {
      continue;
    }
    const auto fanout = static_cast<std::size_t>(values[0]);
    if (fanout < 3U || fanout > 5U || values.size() < 3U + 2U * fanout) {
      continue;
    }
    std::vector<Point<int>> loads;
    loads.reserve(fanout);
    for (std::size_t index = 0; index < fanout; ++index) {
      loads.emplace_back(static_cast<int>(values[3U + 2U * index]), static_cast<int>(values[4U + 2U * index]));
    }
    std::vector<int> xs;
    std::vector<int> ys;
    for (const auto& load : loads) {
      xs.push_back(load.get_x());
      ys.push_back(load.get_y());
    }
    std::ranges::sort(xs);
    const auto unique_xs = std::ranges::unique(xs);
    xs.erase(unique_xs.begin(), unique_xs.end());
    std::ranges::sort(ys);
    const auto unique_ys = std::ranges::unique(ys);
    ys.erase(unique_ys.begin(), unique_ys.end());
    double best_routed = -1.0;
    for (const auto x : xs) {
      for (const auto y : ys) {
        const auto routed = static_cast<double>(RouterLength(Point<int>(x, y), loads));
        if (routed > 0 && (best_routed < 0.0 || routed < best_routed)) {
          best_routed = routed;
        }
      }
    }
    if (best_routed <= 0.0) {
      continue;
    }
    const std::array<const char*, 4> names{"star", "mst", "mid(hpwl,mst)", "hpwl"};
    for (std::size_t kind = 0U; kind < names.size(); ++kind) {
      Point<int> best(0, 0);
      double best_value = 1.0e18;
      for (const auto x : xs) {
        for (const auto y : ys) {
          const Point<int> candidate(x, y);
          const auto star_value = static_cast<double>(StarLength(candidate, loads));
          const auto mst_value = MstLength(candidate, loads);
          const auto hpwl_value = HpwlOf(candidate, loads);
          double value = 0.0;
          switch (kind) {
            case 0:
              value = star_value;
              break;
            case 1:
              value = mst_value;
              break;
            case 2:
              value = 0.5 * (hpwl_value + mst_value);
              break;
            default:
              value = hpwl_value;
              break;
          }
          if (value < best_value - 1e-9) {
            best_value = value;
            best = candidate;
          }
        }
      }
      const auto routed_there = static_cast<double>(RouterLength(best, loads));
      if (routed_there > 0.0) {
        costs[names[kind]].push_back((routed_there - best_routed) / best_routed);
      }
    }
    ++nets;
  }
  std::cout << "\nreal clock nets tested for position: " << nets << '\n';
  std::cout << std::left << std::setw(16) << "proxy" << ' ' << std::right << std::setw(14) << "median cost" << ' ' << std::setw(14) << "max cost" << '\n';
  for (auto& [name, values] : costs) {
    std::ranges::sort(values);
    const auto at = [](const std::vector<double>& v, double q) -> double { return v[static_cast<std::size_t>(q * static_cast<double>(v.size() - 1U))]; };
    std::cout << std::left << std::setw(16) << name << ' ' << std::right << std::fixed << std::setprecision(2) << std::setw(13) << at(values, 0.5) * 100.0
              << "% " << std::setw(13) << at(values, 1.0) * 100.0 << "%\n";
  }
}

// Is the swap the engine will not make even in its candidate set? The E-step ranks a parent's swap
// partners by the distance between the two DRIVERS and keeps the nearest ten. But a sink that sits in
// the wrong group is wrong precisely because the group it belongs in is not near its driver - it is
// near the sink. If partner selection only looks at drivers, the partner that would take the sink is
// never considered, and the swap never gets the chance to lose.
//
// This measures both neighbourhoods on the same trees, with the same acceptance rule and the same cap
// guard, and reports how much leaf wire each recovers. Measurement only: nothing is wired.
//
// TSV per line: case  id  parent_id  dx  dy  n  (cx cy child_id) * n
TEST(StarProxyFanoutCalibrationTest, SwapNeighbourhoodByChildProximity)
{
  const char* path = std::getenv("ICTS_TREE_TSV");
  if (path == nullptr) {
    std::cout << "\n(skipped: set ICTS_TREE_TSV)\n";
    return;
  }
  const auto lines = ReadFileLines(path);
  if (!lines.has_value()) {
    return;
  }
  struct Net
  {
    long long id = 0;
    long long parent = -1;
    Point<int> driver{0, 0};
    std::vector<Point<int>> kids;
    std::vector<long long> kid_id;
  };
  std::map<std::string, std::vector<Net>> by_case;
  for (const auto& line : *lines) {
    const auto f = SplitFields(line, '\t');
    if (f.size() < 6U) {
      continue;
    }
    Net net;
    net.id = std::stoll(f[1]);
    net.parent = std::stoll(f[2]);
    net.driver = Point<int>(std::stoi(f[3]), std::stoi(f[4]));
    const auto n = static_cast<std::size_t>(std::stoul(f[5]));
    if (f.size() < 6U + 3U * n) {
      continue;
    }
    net.kids.reserve(n);
    net.kid_id.reserve(n);
    for (std::size_t i = 0; i < n; ++i) {
      net.kids.emplace_back(std::stoi(f[6U + 3U * i]), std::stoi(f[7U + 3U * i]));
      net.kid_id.push_back(std::stoll(f[8U + 3U * i]));
    }
    by_case[f[0]].push_back(std::move(net));
  }

  constexpr std::size_t neighbour_limit = 10U;
  constexpr std::size_t max_fanout = 4U;
  std::cout << '\n'
            << std::left << std::setw(18) << "case" << ' ' << std::right << std::setw(11) << "leaf_now" << ' ' << std::setw(9) << "driver_nb" << ' '
            << std::setw(9) << "child_nb" << ' ' << std::setw(6) << "imp_d" << ' ' << std::setw(6) << "imp_c" << '\n';
  double sum_now = 0.0;
  double sum_d = 0.0;
  double sum_c = 0.0;
  std::size_t improved_d = 0U;
  std::size_t improved_c = 0U;
  std::size_t cases = 0U;
  for (auto& [name, nets] : by_case) {
    // Leaf nets only: every child is a sink.
    std::vector<std::size_t> leaf;
    for (std::size_t i = 0; i < nets.size(); ++i) {
      if (nets[i].kids.empty()) {
        continue;
      }
      const bool all_sinks = std::ranges::all_of(nets[i].kid_id, [](long long id) -> bool { return id < 0; });
      if (all_sinks) {
        leaf.push_back(i);
      }
    }
    if (leaf.size() < 2U) {
      continue;
    }
    ++cases;
    const auto length = [&](std::size_t p) -> double { return static_cast<double>(RouterLength(nets[p].driver, nets[p].kids)); };
    double now = 0.0;
    for (const auto p : leaf) {
      now += length(p);
    }
    if (now <= 0.0) {
      continue;
    }

    // Rank partner parents two ways. driver: distance between drivers, the engine's own rule.
    // child: smallest distance between any child of one and any child of the other, which is what
    // makes a sink a plausible member of the other group.
    const auto nearest = [&](std::size_t slot, bool by_child) -> std::vector<std::size_t> {
      std::vector<std::pair<std::int64_t, std::size_t>> ranked;
      for (std::size_t other = 0; other < leaf.size(); ++other) {
        if (other == slot) {
          continue;
        }
        std::int64_t key = 0;
        if (by_child) {
          key = std::numeric_limits<std::int64_t>::max();
          for (const auto& a : nets[leaf[slot]].kids) {
            for (const auto& b : nets[leaf[other]].kids) {
              key = std::min<std::int64_t>(
                  key, std::abs(static_cast<std::int64_t>(a.get_x()) - b.get_x()) + std::abs(static_cast<std::int64_t>(a.get_y()) - b.get_y()));
            }
          }
        } else {
          key = std::abs(static_cast<std::int64_t>(nets[leaf[slot]].driver.get_x()) - nets[leaf[other]].driver.get_x())
                + std::abs(static_cast<std::int64_t>(nets[leaf[slot]].driver.get_y()) - nets[leaf[other]].driver.get_y());
        }
        ranked.emplace_back(key, other);
      }
      const auto take = std::min(ranked.size(), neighbour_limit);
      std::partial_sort(ranked.begin(), ranked.begin() + static_cast<std::ptrdiff_t>(take), ranked.end());
      std::vector<std::size_t> out;
      out.reserve(take);
      for (std::size_t r = 0; r < take; ++r) {
        out.push_back(ranked[r].second);
      }
      return out;
    };
    const auto run = [&](bool by_child, std::size_t& improved) -> double {
      auto work = nets;  // copy: the swaps below must not leak between the two runs
      const auto len = [&](std::size_t p) -> double { return static_cast<double>(RouterLength(work[leaf[p]].driver, work[leaf[p]].kids)); };
      improved = 0U;
      for (int pass = 0; pass < 3; ++pass) {
        bool moved = false;
        for (std::size_t slot = 0; slot < leaf.size(); ++slot) {
          for (const auto other_slot : nearest(slot, by_child)) {
            if (other_slot <= slot) {
              continue;
            }
            const auto a = leaf[slot];
            const auto b = leaf[other_slot];
            const double base = len(slot) + len(other_slot);
            double best_delta = 0.0;
            std::size_t best_ia = work[a].kids.size();
            std::size_t best_ib = work[b].kids.size();
            for (std::size_t ia = 0; ia < work[a].kids.size(); ++ia) {
              for (std::size_t ib = 0; ib < work[b].kids.size(); ++ib) {
                auto ta = work[a].kids;
                auto tb = work[b].kids;
                std::swap(ta[ia], tb[ib]);
                const double delta = static_cast<double>(RouterLength(work[a].driver, ta)) + static_cast<double>(RouterLength(work[b].driver, tb)) - base;
                if (delta < best_delta - 1e-12 && delta < -1e-12) {
                  best_delta = delta;
                  best_ia = ia;
                  best_ib = ib;
                }
              }
            }
            if (best_ia == work[a].kids.size()) {
              continue;
            }
            std::swap(work[a].kids[best_ia], work[b].kids[best_ib]);
            std::swap(work[a].kid_id[best_ia], work[b].kid_id[best_ib]);
            ++improved;
            moved = true;
          }
        }
        if (!moved) {
          break;
        }
      }
      double total = 0.0;
      for (std::size_t slot = 0; slot < leaf.size(); ++slot) {
        total += len(slot);
      }
      return total;
    };
    std::size_t imp_d = 0U;
    std::size_t imp_c = 0U;
    const auto d_total = run(false, imp_d);
    const auto c_total = run(true, imp_c);
    const bool cap_ok = leaf.size() <= 1U || std::ranges::all_of(leaf, [&](std::size_t p) -> bool { return nets[p].kids.size() <= max_fanout; });
    (void) cap_ok;
    sum_now += now;
    sum_d += d_total;
    sum_c += c_total;
    improved_d += imp_d;
    improved_c += imp_c;
    std::cout << std::left << std::setw(18) << name << ' ' << std::right << std::fixed << std::setprecision(0) << std::setw(11) << now << ' '
              << std::setprecision(4) << std::setw(9) << d_total / now << ' ' << std::setw(9) << c_total / now << ' ' << std::setw(6) << imp_d << ' '
              << std::setw(6) << imp_c << '\n';
  }
  std::cout << std::left << std::setw(18) << "TOTAL" << ' ' << std::right << std::fixed << std::setprecision(0) << std::setw(11) << sum_now << ' '
            << std::setprecision(4) << std::setw(9) << sum_d / sum_now << ' ' << std::setw(9) << sum_c / sum_now << ' ' << std::setw(6) << improved_d << ' '
            << std::setw(6) << improved_c << '\n';
  std::cout << "cases=" << cases << "  (ratio < 1 means the pass found shorter leaf wire)\n";
}

// Why the E-step's gains do not survive. rebalanceTree runs the swap pass and then the position pass,
// and keeps the round only if the tree came out shorter overall. Each pass was measured on its own:
// the swap pass shortens leaf wire by about 6%, the position pass, given a free hand, lengthens it by
// about 6%. If they cancel, every round gets rolled back and the tree keeps its construction-time
// grouping - which is exactly what the delivered trees look like.
//
// This applies them in the engine's own order and reports the result of each stage separately, so the
// cancellation is measured rather than argued.
TEST(StarProxyFanoutCalibrationTest, SwapThenPositionCancellation)
{
  const char* path = std::getenv("ICTS_TREE_TSV");
  if (path == nullptr) {
    std::cout << "\n(skipped: set ICTS_TREE_TSV)\n";
    return;
  }
  const auto lines = ReadFileLines(path);
  if (!lines.has_value()) {
    return;
  }
  struct Net
  {
    long long id = 0;
    Point<int> driver{0, 0};
    std::vector<Point<int>> kids;
    std::vector<long long> kid_id;
  };
  std::map<std::string, std::vector<Net>> by_case;
  for (const auto& line : *lines) {
    const auto f = SplitFields(line, '\t');
    if (f.size() < 6U) {
      continue;
    }
    Net net;
    net.id = std::stoll(f[1]);
    net.driver = Point<int>(std::stoi(f[3]), std::stoi(f[4]));
    const auto n = static_cast<std::size_t>(std::stoul(f[5]));
    if (f.size() < 6U + 3U * n) {
      continue;
    }
    net.kids.reserve(n);
    net.kid_id.reserve(n);
    for (std::size_t i = 0; i < n; ++i) {
      net.kids.emplace_back(std::stoi(f[6U + 3U * i]), std::stoi(f[7U + 3U * i]));
      net.kid_id.push_back(std::stoll(f[8U + 3U * i]));
    }
    by_case[f[0]].push_back(std::move(net));
  }

  const auto median_of = [](const std::vector<Point<int>>& pts) -> Point<int> {
    std::vector<int> xs;
    std::vector<int> ys;
    for (const auto& p : pts) {
      xs.push_back(p.get_x());
      ys.push_back(p.get_y());
    }
    std::ranges::sort(xs);
    std::ranges::sort(ys);
    return Point<int>(xs[(xs.size() - 1U) / 2U], ys[(ys.size() - 1U) / 2U]);
  };
  constexpr std::size_t neighbour_limit = 10U;
  std::cout << '\n'
            << std::left << std::setw(18) << "case" << ' ' << std::right << std::setw(11) << "now" << ' ' << std::setw(9) << "swaps" << ' ' << std::setw(9)
            << "sw+med" << ' ' << std::setw(9) << "med_only" << '\n';
  double s_now = 0.0;
  double s_sw = 0.0;
  double s_swm = 0.0;
  double s_m = 0.0;
  for (auto& [name, nets] : by_case) {
    std::vector<std::size_t> leaf;
    for (std::size_t i = 0; i < nets.size(); ++i) {
      if (nets[i].kids.empty()) {
        continue;
      }
      if (std::ranges::all_of(nets[i].kid_id, [](long long id) -> bool { return id < 0; })) {
        leaf.push_back(i);
      }
    }
    if (leaf.size() < 2U) {
      continue;
    }
    const auto total = [&](const std::vector<Net>& w) -> double {
      double sum = 0.0;
      for (const auto p : leaf) {
        sum += static_cast<double>(RouterLength(w[p].driver, w[p].kids));
      }
      return sum;
    };
    const auto now = total(nets);
    if (now <= 0.0) {
      continue;
    }
    // Stage 1: swaps with the child-proximity neighbourhood, drivers fixed.
    auto work = nets;
    for (int pass = 0; pass < 3; ++pass) {
      bool moved = false;
      for (std::size_t slot = 0; slot < leaf.size(); ++slot) {
        std::vector<std::pair<std::int64_t, std::size_t>> ranked;
        for (std::size_t other = 0; other < leaf.size(); ++other) {
          if (other == slot) {
            continue;
          }
          std::int64_t key = std::numeric_limits<std::int64_t>::max();
          for (const auto& a : work[leaf[slot]].kids) {
            for (const auto& b : work[leaf[other]].kids) {
              key = std::min<std::int64_t>(
                  key, std::abs(static_cast<std::int64_t>(a.get_x()) - b.get_x()) + std::abs(static_cast<std::int64_t>(a.get_y()) - b.get_y()));
            }
          }
          ranked.emplace_back(key, other);
        }
        const auto take = std::min(ranked.size(), neighbour_limit);
        std::partial_sort(ranked.begin(), ranked.begin() + static_cast<std::ptrdiff_t>(take), ranked.end());
        for (std::size_t r = 0; r < take; ++r) {
          const auto other = ranked[r].second;
          if (other <= slot) {
            continue;
          }
          const auto a = leaf[slot];
          const auto b = leaf[other];
          const double base = static_cast<double>(RouterLength(work[a].driver, work[a].kids)) + static_cast<double>(RouterLength(work[b].driver, work[b].kids));
          double best = 0.0;
          std::size_t bi = work[a].kids.size();
          std::size_t bj = work[b].kids.size();
          for (std::size_t i = 0; i < work[a].kids.size(); ++i) {
            for (std::size_t j = 0; j < work[b].kids.size(); ++j) {
              auto ta = work[a].kids;
              auto tb = work[b].kids;
              std::swap(ta[i], tb[j]);
              const double d = static_cast<double>(RouterLength(work[a].driver, ta)) + static_cast<double>(RouterLength(work[b].driver, tb)) - base;
              if (d < best - 1e-12) {
                best = d;
                bi = i;
                bj = j;
              }
            }
          }
          if (bi == work[a].kids.size()) {
            continue;
          }
          std::swap(work[a].kids[bi], work[b].kids[bj]);
          moved = true;
        }
      }
      if (!moved) {
        break;
      }
    }
    const auto after_swaps = total(work);
    // Stage 2: the position pass as rebalanceTree runs it - each leaf driver to its members' median.
    auto positioned = work;
    for (const auto p : leaf) {
      positioned[p].driver = median_of(positioned[p].kids);
    }
    const auto after_both = total(positioned);
    // Control: the position pass alone, no swaps.
    auto only_med = nets;
    for (const auto p : leaf) {
      only_med[p].driver = median_of(only_med[p].kids);
    }
    const auto after_med = total(only_med);
    s_now += now;
    s_sw += after_swaps;
    s_swm += after_both;
    s_m += after_med;
    std::cout << std::left << std::setw(18) << name << ' ' << std::right << std::fixed << std::setprecision(0) << std::setw(11) << now << ' '
              << std::setprecision(4) << std::setw(9) << after_swaps / now << ' ' << std::setw(9) << after_both / now << ' ' << std::setw(9) << after_med / now
              << '\n';
  }
  std::cout << std::left << std::setw(18) << "TOTAL" << ' ' << std::right << std::fixed << std::setprecision(0) << std::setw(11) << s_now << ' '
            << std::setprecision(4) << std::setw(9) << s_sw / s_now << ' ' << std::setw(9) << s_swm / s_now << ' ' << std::setw(9) << s_m / s_now << '\n';
}

// Whole-tree check of the one move that is argued to be free. Swapping a sink between two leaf groups
// changes exactly the two leaf nets: the two drivers stay where they are, so the net above them, and
// every net above that, is untouched. If that argument holds, the whole-tree gain equals the leaf-only
// gain and no parent term can cancel it - unlike moving a driver, which pays for its own net with its
// parent's.
//
// This measures the whole tree before and after, so the argument is checked rather than assumed.
TEST(StarProxyFanoutCalibrationTest, WholeTreeSwapGain)
{
  const char* path = std::getenv("ICTS_TREE_TSV");
  if (path == nullptr) {
    std::cout << "\n(skipped: set ICTS_TREE_TSV)\n";
    return;
  }
  const auto lines = ReadFileLines(path);
  if (!lines.has_value()) {
    return;
  }
  struct Net
  {
    long long id = 0;
    Point<int> driver{0, 0};
    std::vector<Point<int>> kids;
    std::vector<long long> kid_id;
  };
  std::map<std::string, std::vector<Net>> by_case;
  for (const auto& line : *lines) {
    const auto f = SplitFields(line, '\t');
    if (f.size() < 6U) {
      continue;
    }
    Net net;
    net.id = std::stoll(f[1]);
    net.driver = Point<int>(std::stoi(f[3]), std::stoi(f[4]));
    const auto n = static_cast<std::size_t>(std::stoul(f[5]));
    if (f.size() < 6U + 3U * n) {
      continue;
    }
    net.kids.reserve(n);
    net.kid_id.reserve(n);
    for (std::size_t i = 0; i < n; ++i) {
      net.kids.emplace_back(std::stoi(f[6U + 3U * i]), std::stoi(f[7U + 3U * i]));
      net.kid_id.push_back(std::stoll(f[8U + 3U * i]));
    }
    by_case[f[0]].push_back(std::move(net));
  }
  constexpr std::size_t neighbour_limit = 10U;
  std::cout << '\n'
            << std::left << std::setw(18) << "case" << ' ' << std::right << std::setw(12) << "tree_now" << ' ' << std::setw(12) << "tree_after" << ' '
            << std::setw(9) << "ratio" << ' ' << std::setw(9) << "leaf_ratio" << '\n';
  double s_now = 0.0;
  double s_after = 0.0;
  double s_leaf_now = 0.0;
  double s_leaf_after = 0.0;
  for (auto& [name, nets] : by_case) {
    // Whole-tree total: every net, at its driver, over its own children.
    const auto tree_total = [&](const std::vector<Net>& w) -> double {
      double sum = 0.0;
      for (const auto& net : w) {
        if (net.kids.empty()) {
          continue;
        }
        sum += static_cast<double>(RouterLength(net.driver, net.kids));
      }
      return sum;
    };
    std::vector<std::size_t> leaf;
    for (std::size_t i = 0; i < nets.size(); ++i) {
      if (nets[i].kids.empty()) {
        continue;
      }
      if (std::ranges::all_of(nets[i].kid_id, [](long long id) -> bool { return id < 0; })) {
        leaf.push_back(i);
      }
    }
    if (leaf.size() < 2U) {
      continue;
    }
    const auto tree_now = tree_total(nets);
    const auto leaf_now = [&](const std::vector<Net>& w) -> double {
      double sum = 0.0;
      for (const auto p : leaf) {
        sum += static_cast<double>(RouterLength(w[p].driver, w[p].kids));
      }
      return sum;
    }(nets);
    if (tree_now <= 0.0 || leaf_now <= 0.0) {
      continue;
    }
    auto work = nets;
    for (int pass = 0; pass < 3; ++pass) {
      bool moved = false;
      for (std::size_t slot = 0; slot < leaf.size(); ++slot) {
        std::vector<std::pair<std::int64_t, std::size_t>> ranked;
        for (std::size_t other = 0; other < leaf.size(); ++other) {
          if (other == slot) {
            continue;
          }
          std::int64_t key = std::numeric_limits<std::int64_t>::max();
          for (const auto& a : work[leaf[slot]].kids) {
            for (const auto& b : work[leaf[other]].kids) {
              key = std::min<std::int64_t>(
                  key, std::abs(static_cast<std::int64_t>(a.get_x()) - b.get_x()) + std::abs(static_cast<std::int64_t>(a.get_y()) - b.get_y()));
            }
          }
          ranked.emplace_back(key, other);
        }
        const auto take = std::min(ranked.size(), neighbour_limit);
        std::partial_sort(ranked.begin(), ranked.begin() + static_cast<std::ptrdiff_t>(take), ranked.end());
        for (std::size_t r = 0; r < take; ++r) {
          const auto other = ranked[r].second;
          if (other <= slot) {
            continue;
          }
          const auto a = leaf[slot];
          const auto b = leaf[other];
          const double base = static_cast<double>(RouterLength(work[a].driver, work[a].kids)) + static_cast<double>(RouterLength(work[b].driver, work[b].kids));
          double best = 0.0;
          std::size_t bi = work[a].kids.size();
          std::size_t bj = work[b].kids.size();
          for (std::size_t i = 0; i < work[a].kids.size(); ++i) {
            for (std::size_t j = 0; j < work[b].kids.size(); ++j) {
              auto ta = work[a].kids;
              auto tb = work[b].kids;
              std::swap(ta[i], tb[j]);
              const double d = static_cast<double>(RouterLength(work[a].driver, ta)) + static_cast<double>(RouterLength(work[b].driver, tb)) - base;
              if (d < best - 1e-12) {
                best = d;
                bi = i;
                bj = j;
              }
            }
          }
          if (bi == work[a].kids.size()) {
            continue;
          }
          std::swap(work[a].kids[bi], work[b].kids[bj]);
          moved = true;
        }
      }
      if (!moved) {
        break;
      }
    }
    const auto tree_after = tree_total(work);
    const auto leaf_after = [&](const std::vector<Net>& w) -> double {
      double sum = 0.0;
      for (const auto p : leaf) {
        sum += static_cast<double>(RouterLength(w[p].driver, w[p].kids));
      }
      return sum;
    }(work);
    s_now += tree_now;
    s_after += tree_after;
    s_leaf_now += leaf_now;
    s_leaf_after += leaf_after;
    std::cout << std::left << std::setw(18) << name << ' ' << std::right << std::fixed << std::setprecision(0) << std::setw(12) << tree_now << ' '
              << std::setw(12) << tree_after << ' ' << std::setprecision(4) << std::setw(9) << tree_after / tree_now << ' ' << std::setw(9)
              << leaf_after / leaf_now << '\n';
  }
  std::cout << std::left << std::setw(18) << "TOTAL" << ' ' << std::right << std::fixed << std::setprecision(0) << std::setw(12) << s_now << ' '
            << std::setw(12) << s_after << ' ' << std::setprecision(4) << std::setw(9) << s_after / s_now << ' ' << std::setw(9) << s_leaf_after / s_leaf_now
            << '\n';
}

// G1 verification, part 1: does the leaf-level regrouping gain that the star proxy reports survive
// when the same grouping is measured with the real router?
//
// The proxy is additive by construction - a star total is a sum over sinks of one distance each - so
// "minimise the star total subject to |group| <= fanout" is a clean assignment problem that a local
// search can drive below what the construction produced. The router is NOT additive: a group that
// shares a trunk pays less than the sum of its spokes, and how much it saves depends on where its
// members fall around the driver. A regrouping chosen on the proxy can therefore be optimal on the
// proxy and worthless - or worse - once measured.
//
// CSV per line: case, tag, driver_x, driver_y, n, sink_x, sink_y, ...
TEST(StarProxyFanoutCalibrationTest, RegroupingGainUnderRouter)
{
  const char* path = std::getenv("ICTS_GROUPING_CSV");
  if (path == nullptr) {
    std::cout << "\n(skipped: set ICTS_GROUPING_CSV)\n";
    return;
  }
  const auto lines = ReadFileLines(path);
  if (!lines.has_value()) {
    return;
  }
  std::map<std::string, std::map<std::string, double>> total;
  std::map<std::string, std::map<std::string, double>> worst;
  for (const auto& line : *lines) {
    const auto f = SplitFields(line, ',');
    if (f.size() < 5U) {
      continue;
    }
    Point<int> driver(std::stoi(f[2]), std::stoi(f[3]));
    const auto n = static_cast<std::size_t>(std::stoul(f[4]));
    if (f.size() < 5U + 2U * n) {
      continue;
    }
    std::vector<Point<int>> loads;
    loads.reserve(n);
    for (std::size_t i = 0; i < n; ++i) {
      loads.emplace_back(std::stoi(f[5U + 2U * i]), std::stoi(f[6U + 2U * i]));
    }
    const auto length = static_cast<double>(RouterLength(driver, loads));
    if (length <= 0.0) {
      continue;
    }
    total[f[0]][f[1]] += length;
    worst[f[0]][f[1]] = std::max(worst[f[0]][f[1]], length);
  }
  std::set<std::string> tags;
  for (const auto& [name, by] : total) {
    for (const auto& [tag, value] : by) {
      tags.insert(tag);
    }
  }
  for (const auto& tag : tags) {
    if (tag == "base") {
      continue;
    }
    std::cout << "\n--- " << tag << " vs base ---\n";
    std::cout << std::left << std::setw(16) << "case" << ' ' << std::right << std::setw(12) << "base(um)" << ' ' << std::setw(12) << tag << ' ' << std::setw(9)
              << "ratio" << ' ' << std::setw(11) << "worst_base" << ' ' << std::setw(11) << "worst_tag" << ' ' << std::setw(9) << "w_ratio" << '\n';
    double sb = 0.0;
    double st = 0.0;
    for (const auto& [name, by] : total) {
      const auto b = by.find("base");
      const auto t = by.find(tag);
      if (b == by.end() || t == by.end()) {
        continue;
      }
      sb += b->second;
      st += t->second;
      std::cout << std::left << std::setw(16) << name << ' ' << std::right << std::fixed << std::setprecision(0) << std::setw(12) << b->second << ' '
                << std::setw(12) << t->second << ' ' << std::setprecision(4) << std::setw(9) << t->second / b->second << ' ' << std::setprecision(0)
                << std::setw(11) << worst[name]["base"] << ' ' << std::setw(11) << worst[name][tag] << ' ' << std::setprecision(4) << std::setw(9)
                << worst[name][tag] / worst[name]["base"] << '\n';
    }
    std::cout << std::left << std::setw(16) << "TOTAL" << ' ' << std::right << std::fixed << std::setprecision(0) << std::setw(12) << sb << ' ' << std::setw(12)
              << st << ' ' << std::setprecision(4) << std::setw(9) << st / sb << '\n';
  }
}

// G1 verification, part 2: the decisive test. Everything above optimises a proxy. This one optimises
// the router itself - the same local search, same capacity limit, but a group's cost is the router's
// own length for that group rather than a closed form. It is slow (a router call per candidate), so
// it runs on one design, but it answers the question the proxy could not: with fanout and the driver
// positions held exactly where the build put them, is there any regrouping the ROUTER likes better?
//
// If this finds nothing, the 2.5% the proxy promised is an artifact of the proxy, and no amount of
// improving the proxy will recover it. If it does find something, the proxy is the thing to fix.
TEST(StarProxyFanoutCalibrationTest, RouterObjectiveRegrouping)
{
  const char* path = std::getenv("ICTS_GROUPING_CSV");
  const char* only = std::getenv("ICTS_GROUPING_CASE");
  if (path == nullptr || only == nullptr) {
    std::cout << "\n(skipped: set ICTS_GROUPING_CSV + ICTS_GROUPING_CASE)\n";
    return;
  }
  const auto lines = ReadFileLines(path);
  if (!lines.has_value()) {
    return;
  }
  struct Group
  {
    Point<int> driver;
    std::vector<Point<int>> loads;
  };
  std::vector<Group> groups;
  for (const auto& line : *lines) {
    const auto f = SplitFields(line, ',');
    if (f.size() < 5U || f[1] != "base" || f[0] != only) {
      continue;
    }
    const auto n = static_cast<std::size_t>(std::stoul(f[4]));
    if (f.size() < 5U + 2U * n) {
      continue;
    }
    Group g;
    g.driver = Point<int>(std::stoi(f[2]), std::stoi(f[3]));
    g.loads.reserve(n);
    for (std::size_t i = 0; i < n; ++i) {
      g.loads.emplace_back(std::stoi(f[5U + 2U * i]), std::stoi(f[6U + 2U * i]));
    }
    groups.push_back(std::move(g));
  }
  if (groups.size() < 2U) {
    std::cout << "\n(no base rows for " << only << ")\n";
    return;
  }

  constexpr std::size_t max_fanout = 4U;
  constexpr std::size_t candidate_limit = 12U;
  const auto length = [](const Group& g) -> double { return static_cast<double>(RouterLength(g.driver, g.loads)); };
  const auto total_of = [&](const std::vector<Group>& v) -> double {
    double sum = 0.0;
    for (const auto& g : v) {
      if (!g.loads.empty()) {
        sum += length(g);
      }
    }
    return sum;
  };
  const auto worst_of = [&](const std::vector<Group>& v) -> double {
    double w = 0.0;
    for (const auto& g : v) {
      if (!g.loads.empty()) {
        w = std::max(w, length(g));
      }
    }
    return w;
  };
  auto work = groups;
  const auto before = total_of(work);
  const auto worst_before = worst_of(work);
  const auto start = std::chrono::steady_clock::now();

  // Nearest groups first: a sink is only worth offering to groups that already sit near it.
  std::vector<std::vector<std::size_t>> near(groups.size());
  for (std::size_t i = 0; i < groups.size(); ++i) {
    std::vector<std::pair<std::int64_t, std::size_t>> ranked;
    ranked.reserve(groups.size());
    for (std::size_t j = 0; j < groups.size(); ++j) {
      if (i == j) {
        continue;
      }
      const auto dx = static_cast<std::int64_t>(groups[i].driver.get_x()) - groups[j].driver.get_x();
      const auto dy = static_cast<std::int64_t>(groups[i].driver.get_y()) - groups[j].driver.get_y();
      ranked.emplace_back(std::abs(dx) + std::abs(dy), j);
    }
    const auto take = std::min(ranked.size(), candidate_limit);
    std::partial_sort(ranked.begin(), ranked.begin() + static_cast<std::ptrdiff_t>(take), ranked.end());
    near[i].reserve(take);
    for (std::size_t r = 0; r < take; ++r) {
      near[i].push_back(ranked[r].second);
    }
  }
  std::size_t moves = 0U;
  std::size_t swaps = 0U;
  for (int pass = 0; pass < 4; ++pass) {
    bool moved = false;
    for (std::size_t a = 0; a < work.size(); ++a) {
      for (const auto b : near[a]) {
        if (work[a].loads.empty() || work[b].loads.empty()) {
          continue;
        }
        const double base = length(work[a]) + length(work[b]);
        double best = 0.0;
        std::size_t bi = work[a].loads.size();
        std::size_t bj = work[b].loads.size();
        // Sink move a->b, legal only if b has room.
        if (work[b].loads.size() < max_fanout && work[a].loads.size() >= 2U) {
          for (std::size_t i = 0; i < work[a].loads.size(); ++i) {
            Group na = work[a];
            Group nb = work[b];
            nb.loads.push_back(na.loads[i]);
            na.loads.erase(na.loads.begin() + static_cast<std::ptrdiff_t>(i));
            const double d = length(na) + length(nb) - base;
            if (d < best - 1e-9) {
              best = d;
              bi = i;
              bj = work[b].loads.size();
            }
          }
        }
        // Pairwise swap, always size-legal.
        for (std::size_t i = 0; i < work[a].loads.size(); ++i) {
          for (std::size_t j = 0; j < work[b].loads.size(); ++j) {
            Group na = work[a];
            Group nb = work[b];
            std::swap(na.loads[i], nb.loads[j]);
            const double d = length(na) + length(nb) - base;
            if (d < best - 1e-9) {
              best = d;
              bi = i;
              bj = j;
            }
          }
        }
        if (bi == work[a].loads.size()) {
          continue;
        }
        if (bj == work[b].loads.size()) {  // it was a move
          work[b].loads.push_back(work[a].loads[bi]);
          work[a].loads.erase(work[a].loads.begin() + static_cast<std::ptrdiff_t>(bi));
          ++moves;
        } else {
          std::swap(work[a].loads[bi], work[b].loads[bj]);
          ++swaps;
        }
        moved = true;
      }
    }
    if (!moved) {
      break;
    }
  }
  const auto after = total_of(work);
  const auto worst_after = worst_of(work);
  const auto seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
  std::cout << '\n'
            << only << "  groups=" << groups.size() << "  router calls=" << (moves + swaps) << "  " << std::fixed << std::setprecision(1) << seconds << " s\n";
  std::cout << std::fixed << std::setprecision(0) << "  total : " << before << " -> " << after << "  (" << std::setprecision(4) << after / before << ")\n";
  std::cout << std::fixed << std::setprecision(0) << "  worst : " << worst_before << " -> " << worst_after << "  (" << std::setprecision(4)
            << worst_after / worst_before << ")\n";
  std::cout << "  moves=" << moves << " swaps=" << swaps << '\n';
}

// Emits the regrouping that the router itself prefers, so it can be written back into a DEF and
// judged by the external evaluator rather than by a conversion through leaf-share arithmetic.
//
// Input TSV:  case \t net \t driver \t dx \t dy \t n \t name x y \t name x y ...
// Output TSV: net \t member \t member ...          (same groups, same drivers, new membership)
TEST(StarProxyFanoutCalibrationTest, EmitRouterOptimalRegrouping)
{
  const char* in_path = std::getenv("ICTS_LEAF_NAMED_TSV");
  const char* out_path = std::getenv("ICTS_REGROUP_OUT");
  if (in_path == nullptr || out_path == nullptr) {
    std::cout << "\n(skipped)\n";
    return;
  }
  const auto lines = ReadFileLines(in_path);
  if (!lines.has_value()) {
    return;
  }
  struct Group
  {
    std::string net;
    std::string driver;
    Point<int> position{0, 0};
    std::vector<std::string> names;
    std::vector<Point<int>> points;
  };
  std::vector<Group> groups;
  for (const auto& line : *lines) {
    const auto f = SplitFields(line, '\t');
    if (f.size() < 7U) {
      continue;
    }
    Group g;
    g.net = f[1];
    g.driver = f[2];
    g.position = Point<int>(std::stoi(f[3]), std::stoi(f[4]));
    // Each member is "name pin x y"; the pin travels with the name so a rewritten DEF can keep the
    // right terminal, but this test only needs the geometry and the name.
    for (std::size_t i = 6U; i < f.size(); ++i) {
      std::istringstream parts(f[i]);
      std::string name;
      std::string pin;
      int x = 0;
      int y = 0;
      parts >> name >> pin >> x >> y;
      g.names.push_back(name);
      g.points.emplace_back(x, y);
    }
    groups.push_back(std::move(g));
  }
  constexpr std::size_t max_fanout = 4U;
  constexpr std::size_t candidate_limit = 12U;
  const auto length = [](const Group& g) -> double { return g.points.empty() ? 0.0 : static_cast<double>(RouterLength(g.position, g.points)); };
  std::vector<std::vector<std::size_t>> near(groups.size());
  for (std::size_t i = 0; i < groups.size(); ++i) {
    std::vector<std::pair<std::int64_t, std::size_t>> ranked;
    for (std::size_t j = 0; j < groups.size(); ++j) {
      if (i == j) {
        continue;
      }
      const auto dx = static_cast<std::int64_t>(groups[i].position.get_x()) - groups[j].position.get_x();
      const auto dy = static_cast<std::int64_t>(groups[i].position.get_y()) - groups[j].position.get_y();
      ranked.emplace_back(std::abs(dx) + std::abs(dy), j);
    }
    const auto take = std::min(ranked.size(), candidate_limit);
    std::partial_sort(ranked.begin(), ranked.begin() + static_cast<std::ptrdiff_t>(take), ranked.end());
    near[i].reserve(take);
    for (std::size_t r = 0; r < take; ++r) {
      near[i].push_back(ranked[r].second);
    }
  }
  const auto before = [&]() -> double {
    double s = 0.0;
    for (const auto& g : groups) {
      s += length(g);
    }
    return s;
  }();
  std::size_t moves = 0U;
  std::size_t swaps = 0U;
  for (int pass = 0; pass < 4; ++pass) {
    bool moved = false;
    for (std::size_t a = 0; a < groups.size(); ++a) {
      for (const auto b : near[a]) {
        if (groups[a].points.empty() || groups[b].points.empty()) {
          continue;
        }
        const double base = length(groups[a]) + length(groups[b]);
        double best = 0.0;
        std::size_t bi = groups[a].points.size();
        std::size_t bj = groups[b].points.size();
        bool is_move = false;
        if (groups[b].points.size() < max_fanout && groups[a].points.size() >= 2U) {
          for (std::size_t i = 0; i < groups[a].points.size(); ++i) {
            auto pa = groups[a].points;
            auto pb = groups[b].points;
            pb.push_back(pa[i]);
            pa.erase(pa.begin() + static_cast<std::ptrdiff_t>(i));
            const double d = static_cast<double>(RouterLength(groups[a].position, pa)) + static_cast<double>(RouterLength(groups[b].position, pb)) - base;
            if (d < best - 1e-9) {
              best = d;
              bi = i;
              is_move = true;
            }
          }
        }
        for (std::size_t i = 0; i < groups[a].points.size(); ++i) {
          for (std::size_t j = 0; j < groups[b].points.size(); ++j) {
            auto pa = groups[a].points;
            auto pb = groups[b].points;
            std::swap(pa[i], pb[j]);
            const double d = static_cast<double>(RouterLength(groups[a].position, pa)) + static_cast<double>(RouterLength(groups[b].position, pb)) - base;
            if (d < best - 1e-9) {
              best = d;
              bi = i;
              bj = j;
              is_move = false;
            }
          }
        }
        if (bi == groups[a].points.size()) {
          continue;
        }
        if (is_move) {
          groups[b].points.push_back(groups[a].points[bi]);
          groups[b].names.push_back(groups[a].names[bi]);
          groups[a].points.erase(groups[a].points.begin() + static_cast<std::ptrdiff_t>(bi));
          groups[a].names.erase(groups[a].names.begin() + static_cast<std::ptrdiff_t>(bi));
          ++moves;
        } else {
          std::swap(groups[a].points[bi], groups[b].points[bj]);
          std::swap(groups[a].names[bi], groups[b].names[bj]);
          ++swaps;
        }
        moved = true;
      }
    }
    if (!moved) {
      break;
    }
  }
  const auto after = [&]() -> double {
    double s = 0.0;
    for (const auto& g : groups) {
      s += length(g);
    }
    return s;
  }();
  std::ofstream out(out_path);
  if (!out.is_open()) {
    return;
  }
  for (const auto& g : groups) {
    out << g.net;
    for (const auto& name : g.names) {
      out << '\t' << name;
    }
    out << '\n';
  }
  std::cout << std::fixed << std::setprecision(0) << "\nleaf total " << before << " -> " << after << "  (" << std::setprecision(4) << after / before
            << ")  moves=" << moves << " swaps=" << swaps << '\n';
}

}  // namespace icts
