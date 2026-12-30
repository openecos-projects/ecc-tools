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
#include <algorithm>
#include <cmath>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <map>
#include <omp.h>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "PatternLibSolverCommon.hpp"

namespace {

struct FiniteJob
{
  std::string key, reason;
  std::size_t lateral = 0;
  std::vector<ircx::pattern_lib::WireBox2D> base, finite;
  const ircx::field_solver::FieldLayer* lower_layer = nullptr;
  const ircx::field_solver::FieldLayer* upper_layer = nullptr;
  std::vector<double> baseline, absolute, ratios;
  std::vector<double> raw_base, raw_finite;
};

}  // namespace

int main(int argc, char** argv)
{
  try {
    if (argc != 6) {
      throw std::runtime_error(
          "usage: ircx_pattern_finite_solver <itf> <synthetic-samples> <output> <etch 0|1> <threads>");
    }
    const auto ctx = ircx::pattern_lib::loadProcessContext(argv[1]);
    const bool use_etch = std::string(argv[4]) == "1";

    std::map<std::string, std::size_t> rank;
    for (const auto& l : ctx.stack.routing_layers) {
      rank[l.process_name] = rank.size();
    }

    std::ifstream in(argv[2]);
    if (!in) throw std::runtime_error("samples missing: " + std::string(argv[2]));
    std::vector<FiniteJob> jobs;
    for (std::string line; std::getline(in, line);) {
      if (line.empty()) continue;
      std::istringstream s(line);
      std::string m, b, u, bar, v;
      double dbu = 0.0, w = 0.0, vu = 0.0, a = 0.0, c = 0.0;
      int nl = 0, nr = 0;
      if (!(s >> m >> b >> u >> dbu >> w >> nl >> nr) || dbu <= 0.0 || w <= 0.0 || nl < 0 || nl > 3 ||
          nr < 0 || nr > 3) {
        throw std::runtime_error("invalid section");
      }
      const auto& l = ctx.layer_map.at(m);
      FiniteJob j;
      j.key = line;
      j.lateral = static_cast<std::size_t>(nl + nr);
      j.base.push_back({-w / 2.0 / dbu, l.z0, w / 2.0 / dbu, l.z1});
      for (int i = 0; i < nl + nr; ++i) {
        double x0 = 0.0, x1 = 0.0;
        if (!(s >> x0 >> x1) || x0 >= x1) throw std::runtime_error("invalid neighbor");
        j.base.push_back({x0 / dbu, l.z0, x1 / dbu, l.z1});
      }
      if (!(s >> bar >> v >> vu >> a >> c) || bar != "|" || vu <= 0.0 || a >= c) {
        throw std::runtime_error("invalid finite conductor");
      }
      s >> std::ws;
      if (!s.eof()) throw std::runtime_error("extra fields");

      const auto mr = rank.at(m), vr = rank.at(v);
      if (std::max(mr, vr) - std::min(mr, vr) != 1 ||
          (b != "SUBSTRATE" && rank.at(b) >= std::min(mr, vr)) ||
          (u != "-" && rank.at(u) <= std::max(mr, vr))) {
        throw std::runtime_error("finite conductor outside adjacent-layer context");
      }
      try {
        if (use_etch) ircx::pattern_lib::applyLayerEtch(j.base, ctx.etches.at(m));
        const auto& vl = ctx.layer_map.at(v);
        std::vector<ircx::pattern_lib::WireBox2D> other{{a / vu, vl.z0, c / vu, vl.z1}};
        if (use_etch) ircx::pattern_lib::applyLayerEtch(other, ctx.etches.at(v));
        j.finite = j.base;
        j.finite.push_back(other.front());
        if (b != "SUBSTRATE") j.lower_layer = &ctx.layer_map.at(b);
        if (u != "-") j.upper_layer = &ctx.layer_map.at(u);
      } catch (const std::exception& e) {
        j.reason = e.what();
      }
      jobs.push_back(std::move(j));
    }

    const int threads = std::stoi(argv[5]);
#pragma omp parallel for num_threads(threads) schedule(dynamic, 4)
    for (std::size_t i = 0; i < jobs.size(); ++i) {
      auto& j = jobs[i];
      if (!j.reason.empty()) continue;
      try {
        double xmin = std::numeric_limits<double>::infinity();
        double xmax = -std::numeric_limits<double>::infinity();
        for (const auto& w : j.finite) {
          xmin = std::min(xmin, w.xl);
          xmax = std::max(xmax, w.xr);
        }
        const bool has_lo = j.lower_layer != nullptr;
        const bool has_hi = j.upper_layer != nullptr;
        j.raw_base = ircx::pattern_lib::solveSfs2D(ctx.stack.dielectric_layers, j.base, j.lower_layer, j.upper_layer,
                                                   ctx.stack.background_er, xmin, xmax, true, 0.004, 0.045, 1.30);
        j.raw_finite = ircx::pattern_lib::solveSfs2D(ctx.stack.dielectric_layers, j.finite, j.lower_layer, j.upper_layer,
                                                     ctx.stack.background_er, xmin, xmax, true, 0.004, 0.045, 1.30);
        j.baseline = ircx::pattern_lib::splitFieldComponents(j.raw_base, j.lateral, false, has_lo, has_hi);
        j.absolute = ircx::pattern_lib::splitFieldComponents(j.raw_finite, j.lateral, true, has_lo, has_hi);
        for (std::size_t k = 0; k < j.baseline.size(); ++k) {
          if (j.baseline[k] < 1e-18) {
            if (j.absolute[k] > 0.01 * j.raw_base[0]) {
              throw std::runtime_error("invalid near-zero baseline");
            }
            j.ratios.push_back(1.0);
          } else {
            j.ratios.push_back(std::clamp(j.absolute[k] / j.baseline[k], 0.0, 1.0));
          }
        }
        j.ratios.push_back(j.absolute.back());
      } catch (const std::exception& e) {
        j.reason = e.what();
        j.ratios.clear();
      }
    }

    std::ofstream out(argv[3]);
    std::ofstream base(std::string(argv[3]) + ".base");
    std::ofstream absolute(std::string(argv[3]) + ".absolute");
    std::ofstream fail(std::string(argv[3]) + ".fallbacks");
    std::ofstream raw_base(std::string(argv[3]) + ".base.raw");
    std::ofstream raw_finite(std::string(argv[3]) + ".absolute.raw");
    out << std::setprecision(17);
    base << std::setprecision(17);
    absolute << std::setprecision(17);
    raw_base << std::setprecision(17);
    raw_finite << std::setprecision(17);
    std::size_t failures = 0;
    for (const auto& j : jobs) {
      out << j.key << '\t';
      base << j.key << '\t';
      absolute << j.key << '\t';
      if (!j.reason.empty()) {
        out << 'F';
        fail << j.key << '\t' << j.reason << '\n';
        ++failures;
      } else {
        for (double x : j.ratios) out << x << ' ';
      }
      for (double x : j.baseline) base << x << ' ';
      for (double x : j.absolute) absolute << x << ' ';
      raw_base << j.key << '\t';
      raw_finite << j.key << '\t';
      for (double x : j.raw_base) raw_base << x << ' ';
      for (double x : j.raw_finite) raw_finite << x << ' ';
      raw_base << '\n';
      raw_finite << '\n';
      out << '\n';
      base << '\n';
      absolute << '\n';
    }
    if (!out || !base || !absolute || !fail || !raw_base || !raw_finite) {
      throw std::runtime_error("output failed");
    }
    std::cout << "sections " << jobs.size() << " fallbacks " << failures << '\n';
    return failures ? 2 : 0;
  } catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
