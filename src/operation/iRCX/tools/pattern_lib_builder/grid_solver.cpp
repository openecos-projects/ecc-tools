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
#include <stdexcept>
#include <string>
#include <vector>

#include "PatternLibSolverCommon.hpp"

namespace {

struct UniqueGridJob
{
  std::size_t ctx_idx = 0;
  std::size_t li = 0, ri = 0;
  std::string master_name;
  const ircx::field_solver::FieldLayer* lower_layer = nullptr;
  const ircx::field_solver::FieldLayer* upper_layer = nullptr;
  std::vector<ircx::pattern_lib::WireBox2D> wires;
  int nl = 0, nr = 0;
  double ground = 0.0, cleft = 0.0, cright = 0.0, clower = 0.0, cupper = 0.0;
  double rel_balance = 0.0;
  std::string error;
};

struct GridContext
{
  std::string m, b, u;
  double width = 0.0;
  std::vector<double> spacings;
};

}  // namespace

int main(int argc, char** argv)
{
  try {
    if (argc != 6) {
      throw std::runtime_error(
          "usage: ircx_pattern_grid_solver <itf> <widths_scaled.txt> <out_fallback.captab> <etch 0|1> <threads>");
    }
    const auto ctx = ircx::pattern_lib::loadProcessContext(argv[1]);
    const auto widths = ircx::pattern_lib::readWidthsFile(argv[2]);
    const bool use_etch = std::string(argv[4]) == "1";
    const int threads = std::stoi(argv[5]);

    const std::vector<double> mults = {-1.0, 1.0, 1.5, 2.0, 2.5, 3.0, 3.5, 4.0, 4.5,
                                       5.0,  6.0, 8.0, 10.0, 12.0, 24.0, 48.0, 96.0, 192.0};
    const std::size_t ns = mults.size();

    std::vector<GridContext> contexts;
    std::vector<UniqueGridJob> jobs;
    const auto& layers = ctx.stack.routing_layers;

    for (std::size_t mi = 0; mi < layers.size(); ++mi) {
      const auto& ml = layers[mi];
      const std::string& mname = ml.process_name;
      const double w = widths.at(mname);
      const double smin = ml.smin;

      std::vector<double> spacings;
      spacings.reserve(ns);
      for (double mult : mults) {
        spacings.push_back(mult < 0.0 ? -1.0 : mult * smin);
      }

      std::vector<std::string> lowers = {"SUBSTRATE"};
      for (std::size_t k = 0; k < mi; ++k) lowers.push_back(layers[k].process_name);
      std::vector<std::string> uppers = {"-"};
      for (std::size_t k = mi + 1; k < layers.size(); ++k) uppers.push_back(layers[k].process_name);

      for (const auto& bname : lowers) {
        for (const auto& uname : uppers) {
          const std::size_t cidx = contexts.size();
          contexts.push_back({mname, bname, uname, w, spacings});
          const auto* lo_ptr = (bname == "SUBSTRATE") ? nullptr : &ctx.layer_map.at(bname);
          const auto* hi_ptr = (uname == "-") ? nullptr : &ctx.layer_map.at(uname);

          for (std::size_t li = 0; li < ns; ++li) {
            for (std::size_t ri = li; ri < ns; ++ri) {
              UniqueGridJob jb;
              jb.ctx_idx = cidx;
              jb.li = li;
              jb.ri = ri;
              jb.master_name = mname;
              jb.lower_layer = lo_ptr;
              jb.upper_layer = hi_ptr;
              jb.nl = spacings[li] >= 0.0 ? 1 : 0;
              jb.nr = spacings[ri] >= 0.0 ? 1 : 0;
              jb.wires.push_back({-w / 2.0, ml.z0, w / 2.0, ml.z1});
              if (jb.nl) {
                const double sl = spacings[li];
                jb.wires.push_back({-w / 2.0 - sl - w, ml.z0, -w / 2.0 - sl, ml.z1});
              }
              if (jb.nr) {
                const double sr = spacings[ri];
                jb.wires.push_back({w / 2.0 + sr, ml.z0, w / 2.0 + sr + w, ml.z1});
              }
              if (use_etch) {
                ircx::pattern_lib::applyLayerEtch(jb.wires, ctx.etches.at(mname));
              }
              jobs.push_back(std::move(jb));
            }
          }
        }
      }
    }

#pragma omp parallel for num_threads(threads) schedule(dynamic, 4)
    for (std::size_t k = 0; k < jobs.size(); ++k) {
      auto& jb = jobs[k];
      try {
        const auto raw = ircx::pattern_lib::solveSfs2D(ctx.stack.dielectric_layers, jb.wires, jb.lower_layer,
                                                       jb.upper_layer, ctx.stack.background_er);
        const std::size_t nlat = static_cast<std::size_t>(jb.nl + jb.nr);
        const auto vals = ircx::pattern_lib::splitFieldComponents(raw, nlat, false, jb.lower_layer != nullptr,
                                                                  jb.upper_layer != nullptr);
        double sum_v = 0.0;
        for (double v : vals) {
          if (!std::isfinite(v) || v < 0.0) throw std::runtime_error("negative grid coefficient");
          sum_v += v;
        }
        jb.rel_balance = std::abs(sum_v - raw[0]) / raw[0];
        if (jb.rel_balance > 0.01) throw std::runtime_error("grid charge imbalance > 1%");
        jb.ground = vals[0];
        jb.cleft = jb.nl ? vals[1] : 0.0;
        jb.cright = jb.nr ? vals[1 + static_cast<std::size_t>(jb.nl)] : 0.0;
        jb.clower = vals[nlat + 1];
        jb.cupper = vals[nlat + 2];
      } catch (const std::exception& e) {
        jb.error = e.what();
      }
    }

    double max_bal = 0.0;
    for (const auto& jb : jobs) {
      if (!jb.error.empty()) {
        throw std::runtime_error("grid solve failed on " + jb.master_name + ": " + jb.error);
      }
      max_bal = std::max(max_bal, jb.rel_balance);
    }

    const std::size_t per_ctx = ns * (ns + 1) / 2;
    std::ofstream out(argv[3]);
    if (!out) throw std::runtime_error("cannot open output: " + std::string(argv[3]));
    out << "IRCX_PATTERN_GRID_V2\n";
    out << std::setprecision(17);

    std::size_t total_rows = 0;
    for (std::size_t cidx = 0; cidx < contexts.size(); ++cidx) {
      const auto& gctx = contexts[cidx];
      out << "P " << gctx.m << ' ' << gctx.b << ' ' << gctx.u << ' ' << gctx.width << '\n';
      std::vector<const UniqueGridJob*> tbl(ns * ns, nullptr);
      const std::size_t base_k = cidx * per_ctx;
      for (std::size_t k = 0; k < per_ctx; ++k) {
        const auto& jb = jobs[base_k + k];
        tbl[jb.li * ns + jb.ri] = &jb;
      }
      for (std::size_t li = 0; li < ns; ++li) {
        for (std::size_t ri = 0; ri < ns; ++ri) {
          const double sl = gctx.spacings[li];
          const double sr = gctx.spacings[ri];
          if (li <= ri) {
            const auto& jb = *tbl[li * ns + ri];
            out << sl << ' ' << sr << ' ' << jb.ground << ' ' << jb.cleft << ' ' << jb.cright << ' ' << jb.clower
                << ' ' << jb.cupper << '\n';
          } else {
            const auto& jb = *tbl[ri * ns + li];
            out << sl << ' ' << sr << ' ' << jb.ground << ' ' << jb.cright << ' ' << jb.cleft << ' ' << jb.clower
                << ' ' << jb.cupper << '\n';
          }
          ++total_rows;
        }
      }
    }
    if (!out) throw std::runtime_error("failed writing grid output");
    std::cout << "grid contexts=" << contexts.size() << " unique_solves=" << jobs.size() << " rows=" << total_rows
              << " max_rel_balance=" << max_bal << '\n';
    return 0;
  } catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
