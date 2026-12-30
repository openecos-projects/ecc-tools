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

// Mode 1: xlayer <itf> <widths_scaled.txt> <map.txt> <out_xlayer.captab> <threads>
// Mode 2: retention <itf> <widths_scaled.txt> <out_retention.json> <threads>

int main(int argc, char** argv)
{
  try {
    if (argc < 2) {
      throw std::runtime_error("usage: ircx_xlayer_retention_solver xlayer|retention ...");
    }
    const std::string mode = argv[1];
    const auto ctx = ircx::pattern_lib::loadProcessContext(argv[2]);
    const auto widths = ircx::pattern_lib::readWidthsFile(argv[3]);
    const auto& layers = ctx.stack.routing_layers;

    if (mode == "xlayer") {
      if (argc != 7) {
        throw std::runtime_error(
            "usage: ircx_xlayer_retention_solver xlayer <itf> <widths> <map> <out> <threads>");
      }
      const auto layer_map = ircx::field_solver::FieldStackAdapter::readLayerMapFile(argv[4]);
      const int threads = std::stoi(argv[6]);
      const std::vector<double> gap_mults = {0.5, 0.7, 1.0, 1.5, 2.5, 3.5, 5.0, 7.5,
                                             10.0, 13.5, 18.0, 24.0, 32.0, 42.0, 55.0};
      struct XJob
      {
        std::string nameA, nameB;
        double gap = 0.0;
        std::vector<ircx::pattern_lib::WireBox2D> wires;
        double cap = 0.0;
      };
      std::vector<XJob> jobs;
      for (std::size_t i = 0; i < layers.size(); ++i) {
        for (std::size_t j = i + 1; j < layers.size() && j <= i + 4; ++j) {
          const auto& la = layers[i];
          const auto& lb = layers[j];
          auto itA = layer_map.process_to_design.find(la.process_name);
          auto itB = layer_map.process_to_design.find(lb.process_name);
          if (itA == layer_map.process_to_design.end() || itB == layer_map.process_to_design.end()) continue;
          const double wa = widths.at(la.process_name);
          const double wb = widths.at(lb.process_name);
          const double s_ref = std::max(1e-3, std::min(la.smin, lb.smin));
          const auto& ea = ctx.etches.at(la.process_name);
          const auto& eb = ctx.etches.at(lb.process_name);
          for (double gm : gap_mults) {
            const double g = gm * s_ref;
            XJob job;
            job.nameA = itA->second;
            job.nameB = itB->second;
            job.gap = g;
            std::vector<ircx::pattern_lib::WireBox2D> wA{{-wa / 2.0, la.z0, wa / 2.0, la.z1}};
            std::vector<ircx::pattern_lib::WireBox2D> wB{{wa / 2.0 + g, lb.z0, wa / 2.0 + g + wb, lb.z1}};
            ircx::pattern_lib::applyLayerEtch(wA, ea);
            ircx::pattern_lib::applyLayerEtch(wB, eb);
            job.wires.push_back(wA.front());
            job.wires.push_back(wB.front());
            jobs.push_back(std::move(job));
          }
        }
      }
      std::string omp_err;
#pragma omp parallel for num_threads(threads) schedule(dynamic)
      for (std::size_t k = 0; k < jobs.size(); ++k) {
        try {
          auto raw = ircx::pattern_lib::solveSfs2D(ctx.stack.dielectric_layers, jobs[k].wires, nullptr, nullptr,
                                                   ctx.stack.background_er);
          if (raw.size() >= 2 && std::isfinite(raw[1]) && raw[1] < 0.0) {
            jobs[k].cap = -raw[1];
          }
        } catch (const std::exception& ex) {
#pragma omp critical
          if (omp_err.empty()) omp_err = ex.what();
        }
      }
      if (!omp_err.empty()) throw std::runtime_error("xlayer solver failed: " + omp_err);
      std::ofstream out(argv[5]);
      out << "# cross-layer lateral coupling from sfs::FDM2D (etch-aware); fF per um\n";
      out << "# layerA layerB gap_um fF_per_um\n";
      out << std::fixed;
      for (const auto& jb : jobs) {
        out << jb.nameA << ' ' << jb.nameB << ' ' << std::setprecision(4) << jb.gap << ' ' << std::setprecision(8)
            << jb.cap << '\n';
      }
      std::cout << "xlayer wrote " << jobs.size() << " rows to " << argv[5] << "\n";
    } else if (mode == "retention") {
      if (argc != 6) {
        throw std::runtime_error(
            "usage: ircx_xlayer_retention_solver retention <itf> <widths> <out> <threads>");
      }
      if (layers.size() < 2) {
        throw std::runtime_error("retention solver requires at least 2 routing layers");
      }
      const int threads = std::stoi(argv[5]);
      const std::size_t m_idx = layers.size() >= 4 ? 2 : (layers.size() >= 3 ? 1 : 0);
      const std::size_t a_idx = m_idx + 1;
      const auto& lm = layers[m_idx];
      const auto& la = layers[a_idx];
      const double wm = widths.at(lm.process_name);
      const double wa = widths.at(la.process_name);
      const auto& em = ctx.etches.at(lm.process_name);
      const auto& ea = ctx.etches.at(la.process_name);

      std::vector<ircx::pattern_lib::WireBox2D> solid_master{{-wm / 2.0, lm.z0, wm / 2.0, lm.z1}};
      ircx::pattern_lib::applyLayerEtch(solid_master, em);
      auto r0 = ircx::pattern_lib::solveSfs2D(ctx.stack.dielectric_layers, solid_master, nullptr, &la,
                                              ctx.stack.background_er);
      const double c_solid = -r0[1];

      const std::vector<double> covs = {0.071, 0.111, 0.167, 0.250, 0.350, 0.500, 0.700};
      std::vector<double> rets(covs.size(), 1.0);
      std::string omp_err;
#pragma omp parallel for num_threads(threads) schedule(dynamic)
      for (std::size_t i = 0; i < covs.size(); ++i) {
        try {
          const double pitch = wa / covs[i];
          std::vector<ircx::pattern_lib::WireBox2D> arr_a;
          const int half_n = std::max(5, std::min(40, static_cast<int>(std::ceil(8.0 / pitch))));
          for (int k = -half_n; k <= half_n; ++k) {
            const double cx = k * pitch;
            arr_a.push_back({cx - wa / 2.0, la.z0, cx + wa / 2.0, la.z1});
          }
          ircx::pattern_lib::applyLayerEtch(arr_a, ea);
          auto all = solid_master;
          all.insert(all.end(), arr_a.begin(), arr_a.end());
          auto raw = ircx::pattern_lib::solveSfs2D(ctx.stack.dielectric_layers, all, nullptr, nullptr,
                                                   ctx.stack.background_er);
          double sum_c = 0.0;
          for (std::size_t k = 1; k < raw.size(); ++k) {
            if (raw[k] < 0.0) sum_c += -raw[k];
          }
          rets[i] = sum_c / c_solid;
        } catch (const std::exception& ex) {
#pragma omp critical
          if (omp_err.empty()) omp_err = ex.what();
        }
      }
      if (!omp_err.empty()) throw std::runtime_error("retention solver failed: " + omp_err);

      // Solve 3-layer intervening orthogonal wire-grating corridor transmission from FDM2D (X-Z cross-section
      // along the parallel run length of lbot & ltop, with periodic orthogonal bars on lmid).
      const std::vector<double> c_covs = {0.10, 0.17, 0.25, 0.35, 0.50, 0.70};
      std::vector<double> c_trans;
      if (layers.size() >= 3 && m_idx >= 1) {
        const auto& lbot = layers[m_idx - 1];
        const auto& lmid = layers[m_idx];
        const auto& ltop = layers[m_idx + 1];
        const double wmid = widths.at(lmid.process_name);
        const auto& emid = ctx.etches.at(lmid.process_name);
        c_trans.assign(c_covs.size(), 1.0);
#pragma omp parallel for num_threads(threads) schedule(dynamic)
        for (std::size_t i = 0; i < c_covs.size(); ++i) {
          try {
            const double pitch = wmid / c_covs[i];
            const double plate_half = std::max(1.5, 2.0 * pitch);
            const ircx::pattern_lib::WireBox2D w_bot{-plate_half, lbot.z0, plate_half, lbot.z1};
            const ircx::pattern_lib::WireBox2D w_top{-plate_half, ltop.z0, plate_half, ltop.z1};
            auto unshielded = ircx::pattern_lib::solveSfs2D(ctx.stack.dielectric_layers, {w_bot, w_top},
                                                            nullptr, nullptr, ctx.stack.background_er);
            const double c_open = (unshielded.size() >= 2 && unshielded[1] < 0.0) ? -unshielded[1] : 0.0;
            if (c_open <= 0.0) {
              c_trans[i] = 1.0;
              continue;
            }
            const double overhang = std::max(2.0, 2.0 * pitch);
            const int half_n = std::max(5, std::min(60, static_cast<int>(std::ceil((plate_half + overhang) / pitch))));
            std::vector<ircx::pattern_lib::WireBox2D> grating;
            grating.reserve(static_cast<std::size_t>(2 * half_n + 2));
            for (int k = -half_n; k <= half_n; ++k) {
              const double cx = (static_cast<double>(k) + 0.5) * pitch;
              grating.push_back({cx - wmid / 2.0, lmid.z0, cx + wmid / 2.0, lmid.z1});
            }
            ircx::pattern_lib::applyLayerEtch(grating, emid);
            std::vector<ircx::pattern_lib::WireBox2D> all = {w_bot, w_top};
            all.insert(all.end(), grating.begin(), grating.end());
            auto raw = ircx::pattern_lib::solveSfs2D(ctx.stack.dielectric_layers, all, nullptr, nullptr,
                                                     ctx.stack.background_er);
            const double c_sh = (raw.size() >= 2 && raw[1] < 0.0) ? -raw[1] : 0.0;
            c_trans[i] = std::clamp(c_sh / c_open, 0.0, 1.0);
          } catch (const std::exception& ex) {
#pragma omp critical
            if (omp_err.empty()) omp_err = ex.what();
          }
        }
        if (!omp_err.empty()) throw std::runtime_error("corridor transmission solver failed: " + omp_err);
      }

      std::ofstream out(argv[4]);
      out << std::setprecision(6);
      out << "{\n  \"master\": \"" << lm.process_name << "\", \"adj\": \"" << la.process_name
          << "\", \"c_solid\": " << c_solid << ",\n  \"points\": [\n";
      for (std::size_t i = 0; i < covs.size(); ++i) {
        out << "    [" << covs[i] << ", " << rets[i] << "]" << (i + 1 < covs.size() ? "," : "") << "\n";
      }
      if (!c_trans.empty()) {
        out << "  ],\n  \"corridor_transmission\": [\n";
        for (std::size_t i = 0; i < c_covs.size(); ++i) {
          out << "    [" << c_covs[i] << ", " << c_trans[i] << "]" << (i + 1 < c_covs.size() ? "," : "") << "\n";
        }
      }
      out << "  ]\n}\n";
      std::cout << "retention (" << lm.process_name << "->" << la.process_name << ") c_solid=" << c_solid << "\n";
    } else {
      throw std::runtime_error("unknown mode: " + mode);
    }
    return 0;
  } catch (const std::exception& e) {
    std::cerr << e.what() << "\n";
    return 1;
  }
}
