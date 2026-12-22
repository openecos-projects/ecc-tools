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
#include <omp.h>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "PatternLibSolverCommon.hpp"

namespace {

struct BaseJob
{
  std::string key, reason;
  std::size_t n = 0;
  std::vector<ircx::pattern_lib::WireBox2D> wires;
  const ircx::field_solver::FieldLayer* lower_layer = nullptr;
  const ircx::field_solver::FieldLayer* upper_layer = nullptr;
  std::vector<double> raw, caps;
};

}  // namespace

int main(int argc, char** argv)
{
  try {
    if (argc != 6) {
      throw std::runtime_error("usage: ircx_pattern_base_solver <itf> <requests> <output> <etch 0|1> <threads>");
    }
    const auto ctx = ircx::pattern_lib::loadProcessContext(argv[1]);
    const bool use_etch = std::string(argv[4]) == "1";

    std::ifstream in(argv[2]);
    if (!in) throw std::runtime_error("requests missing: " + std::string(argv[2]));
    std::vector<BaseJob> jobs;
    for (std::string line; std::getline(in, line);) {
      if (line.empty()) continue;
      std::istringstream s(line);
      std::string m, b, u;
      double dbu = 0.0, w = 0.0;
      int nl = 0, nr = 0;
      if (!(s >> m >> b >> u >> dbu >> w >> nl >> nr) || dbu <= 0.0 || w <= 0.0 || nl < 0 || nr < 0 ||
          nl > 3 || nr > 3) {
        throw std::runtime_error("invalid request: " + line);
      }
      const auto& layer = ctx.layer_map.at(m);
      BaseJob j;
      j.key = line;
      j.n = static_cast<std::size_t>(nl + nr);
      j.wires.push_back({-w / 2.0 / dbu, layer.z0, w / 2.0 / dbu, layer.z1});
      for (int i = 0; i < nl + nr; ++i) {
        double x0 = 0.0, x1 = 0.0;
        if (!(s >> x0 >> x1) || x0 >= x1) throw std::runtime_error("bad conductor bounds");
        j.wires.push_back({x0 / dbu, layer.z0, x1 / dbu, layer.z1});
      }
      s >> std::ws;
      if (!s.eof()) throw std::runtime_error("extra request fields");

      auto sorted = j.wires;
      std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) { return a.xl < b.xl; });
      for (std::size_t i = 1; i < sorted.size(); ++i) {
        if (sorted[i].xl <= sorted[i - 1].xr) {
          j.reason = "touching_or_overlapping_cross_sections";
        }
      }
      if (j.reason.empty() && use_etch) {
        try {
          ircx::pattern_lib::applyLayerEtch(j.wires, ctx.etches.at(m));
        } catch (const std::exception& e) {
          j.reason = e.what();
        }
      }
      if (b != "SUBSTRATE") j.lower_layer = &ctx.layer_map.at(b);
      if (u != "-") j.upper_layer = &ctx.layer_map.at(u);
      jobs.push_back(std::move(j));
    }

    const int threads = std::stoi(argv[5]);
#pragma omp parallel for num_threads(threads) schedule(dynamic, 4)
    for (std::size_t i = 0; i < jobs.size(); ++i) {
      auto& j = jobs[i];
      if (!j.reason.empty()) continue;
      try {
        j.raw = ircx::pattern_lib::solveSfs2D(ctx.stack.dielectric_layers, j.wires, j.lower_layer, j.upper_layer,
                                              ctx.stack.background_er);
        j.caps = ircx::pattern_lib::splitFieldComponents(j.raw, j.n, false, j.lower_layer != nullptr,
                                                         j.upper_layer != nullptr);
        for (double c : j.caps) {
          if (!std::isfinite(c) || c < 0.0) {
            throw std::runtime_error("nonpositive_Maxwell_coefficient");
          }
        }
      } catch (const std::exception& e) {
        j.reason = e.what();
        j.caps.clear();
      }
    }

    std::ofstream out(argv[3]);
    std::ofstream raw(std::string(argv[3]) + ".raw");
    std::ofstream fail(std::string(argv[3]) + ".fallbacks");
    out << std::setprecision(17);
    raw << std::setprecision(17);
    std::size_t failures = 0;
    for (const auto& j : jobs) {
      out << j.key << '\t';
      raw << j.key << '\t';
      if (!j.reason.empty()) {
        out << 'F';
        fail << j.key << '\t' << j.reason << '\n';
        ++failures;
      } else {
        for (double c : j.caps) out << c << ' ';
      }
      out << '\n';
      for (double c : j.raw) raw << c << ' ';
      raw << '\n';
    }
    if (!out || !raw || !fail) throw std::runtime_error("output failure");
    std::cout << "requests " << jobs.size() << " fallback " << failures << '\n';
    return failures ? 2 : 0;
  } catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
