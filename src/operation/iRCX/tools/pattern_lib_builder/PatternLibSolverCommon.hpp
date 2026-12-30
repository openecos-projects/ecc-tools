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
#include <cstddef>
#include <fstream>
#include <limits>
#include <map>
#include <numeric>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "FieldStackAdapter.hpp"
#include "ProcessReader.hpp"
#include "sfs/fdm/FDM2DSolver.hpp"

namespace ircx::pattern_lib {

struct WireBox2D
{
  double xl = 0.0;
  double zl = 0.0;
  double xr = 0.0;
  double zr = 0.0;
};

struct LayerEtch
{
  double scalar_etch = 0.0;  // etch + capacitive_only_etch
  std::vector<ProcessTable2D> vws_tables;
};

struct ProcessContext
{
  ProcessTechnology tech;
  field_solver::FieldStack stack;
  std::map<std::string, field_solver::FieldLayer> layer_map;
  std::map<std::string, LayerEtch> etches;
};

inline ProcessContext loadProcessContext(const std::string& itf_path)
{
  auto parsed = readProcessFile(itf_path);
  if (!parsed) {
    std::ostringstream oss;
    oss << "Failed to parse ITF process file '" << itf_path << "':\n";
    for (const auto& d : parsed.diagnostics) {
      if (d.severity == ProcessSeverity::kError) {
        oss << "  " << d.source_name << ":" << d.begin.line << ": " << d.message << "\n";
      }
    }
    throw std::runtime_error(oss.str());
  }

  ProcessContext ctx;
  ctx.tech = std::move(*parsed.technology);
  ctx.stack = field_solver::FieldStackAdapter::build(ctx.tech);

  for (const auto& fl : ctx.stack.routing_layers) {
    ctx.layer_map.emplace(fl.process_name, fl);
  }
  for (const auto& c : ctx.tech.conductors) {
    if (!c.get_layer_type().empty()) continue;
    LayerEtch le;
    le.scalar_etch = c.get_etch() + c.get_capacitive_only_etch();
    for (const auto& tbl : c.get_etch_table_list()) {
      if (tbl.get_effect_type() != ProcessEffectType::kResistance) {
        le.vws_tables.push_back(tbl.get_table());
      }
    }
    ctx.etches.emplace(c.get_layer_name(), std::move(le));
  }
  return ctx;
}

template <typename Lookup>
inline void etchStep(std::vector<WireBox2D>& wires, Lookup lookup)
{
  std::vector<std::size_t> order(wires.size());
  std::iota(order.begin(), order.end(), 0);
  std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) { return wires[a].xl < wires[b].xl; });
  auto next = wires;
  for (std::size_t i = 0; i < order.size(); ++i) {
    const auto& w = wires[order[i]];
    const double l = i ? (w.xl - wires[order[i - 1]].xr) : std::numeric_limits<double>::infinity();
    const double r = (i + 1 < order.size()) ? (wires[order[i + 1]].xl - w.xr) : std::numeric_limits<double>::infinity();
    const double width = w.xr - w.xl;
    const double xl = w.xl + lookup(width, l);
    const double xr = w.xr - lookup(width, r);
    if (!std::isfinite(xl) || !std::isfinite(xr) || xr <= xl) {
      throw std::runtime_error("etch collapses conductor");
    }
    next[order[i]].xl = xl;
    next[order[i]].xr = xr;
  }
  for (std::size_t i = 1; i < order.size(); ++i) {
    if (next[order[i]].xl <= next[order[i - 1]].xr) {
      throw std::runtime_error("etch shorts conductors");
    }
  }
  wires = std::move(next);
}

inline void applyLayerEtch(std::vector<WireBox2D>& wires, const LayerEtch& le)
{
  if (wires.empty()) return;
  if (std::abs(le.scalar_etch) > 0.0) {
    etchStep(wires, [&](double /*w*/, double /*g*/) { return le.scalar_etch; });
  }
  for (const auto& table : le.vws_tables) {
    etchStep(wires, [&](double w, double g) {
      const auto v = table.query(w, g);
      if (!v.has_value()) throw std::runtime_error("incomplete etch table");
      return *v;
    });
  }
}

inline std::vector<double> splitFieldComponents(const std::vector<double>& raw, std::size_t lateral, bool parallel,
                                                bool lower, bool upper)
{
  const auto count = 1 + lateral + std::size_t(parallel) + std::size_t(lower) + std::size_t(upper);
  if (raw.size() != count || !std::isfinite(raw[0]) || raw[0] < 0.0) {
    throw std::runtime_error("invalid Maxwell row dimensions or diagonal");
  }
  const double tolerance = 1e-12 * std::max(raw[0], 1e-30);
  double ground = raw[0];
  for (std::size_t i = 1; i < raw.size(); ++i) {
    if (!std::isfinite(raw[i]) || raw[i] > tolerance) {
      throw std::runtime_error("invalid Maxwell coupling");
    }
    ground += raw[i];
  }
  if (ground < -0.01 * raw[0]) {
    throw std::runtime_error("negative reference-ground coefficient exceeds field tolerance");
  }
  std::vector<double> result{std::max(0.0, ground)};
  for (std::size_t i = 1; i <= lateral; ++i) result.push_back(std::max(0.0, -raw[i]));
  std::size_t i = 1 + lateral + std::size_t(parallel);
  result.push_back(lower ? std::max(0.0, -raw[i++]) : 0.0);
  result.push_back(upper ? std::max(0.0, -raw[i++]) : 0.0);
  if (parallel) result.push_back(std::max(0.0, -raw[1 + lateral]));
  return result;
}

inline std::vector<sfs::DielectricLayer> clipSlabs(const std::vector<sfs::DielectricLayer>& slabs, double z_lo,
                                                   double z_hi)
{
  constexpr double kEps = 1e-9;
  std::vector<sfs::DielectricLayer> out;
  out.reserve(slabs.size());
  for (const auto& s : slabs) {
    const double a = std::max(s.z0, z_lo);
    const double b = std::min(s.z1, z_hi);
    if (b > a + kEps) out.emplace_back(a, b, s.er);
  }
  return out;
}

// Solve 2D Maxwell capacitance row for conductor 0 (master) using sfs::fdm::FDM2DSolver.
inline std::vector<double> solveSfs2D(const std::vector<sfs::DielectricLayer>& full_slabs,
                                      const std::vector<WireBox2D>& wires,
                                      const field_solver::FieldLayer* lower_plane,
                                      const field_solver::FieldLayer* upper_plane,
                                      double background_er = 1.0,
                                      double hint_xmin = 0.0,
                                      double hint_xmax = 0.0,
                                      bool has_hint = false,
                                      double h_min_floor = 0.0025,
                                      double h_min_frac = 0.03,
                                      double stretch = 1.25)
{
  if (wires.empty()) throw std::runtime_error("solveSfs2D: empty wires");

  double xmin = std::numeric_limits<double>::infinity();
  double xmax = -std::numeric_limits<double>::infinity();
  double zmax_w = -std::numeric_limits<double>::infinity();
  double min_dim = std::numeric_limits<double>::infinity();

  for (const auto& w : wires) {
    xmin = std::min(xmin, w.xl);
    xmax = std::max(xmax, w.xr);
    zmax_w = std::max(zmax_w, w.zr);
    min_dim = std::min(min_dim, std::min(w.xr - w.xl, w.zr - w.zl));
  }
  if (has_hint) {
    xmin = std::min(xmin, hint_xmin);
    xmax = std::max(xmax, hint_xmax);
  }

  double z_lo = 0.0;
  double z_hi = full_slabs.empty() ? zmax_w + 5.0 : full_slabs.back().z1;
  if (lower_plane != nullptr) {
    const double pthick = lower_plane->z1 - lower_plane->z0;
    z_lo = std::max(lower_plane->z0, lower_plane->z1 - std::min(0.05, pthick));
  }
  if (upper_plane != nullptr) {
    const double pthick = upper_plane->z1 - upper_plane->z0;
    z_hi = std::min(upper_plane->z1, upper_plane->z0 + std::min(0.05, pthick));
  }

  const double active_z_span = std::max(0.5, zmax_w - z_lo);
  const double plane_ext = std::max(12.0, 3.0 * active_z_span);
  const double px0 = xmin - plane_ext;
  const double px1 = xmax + plane_ext;

  sfs::Scene2D scene;
  scene.background_er = background_er;
  scene.boundary = sfs::DomainBoundary2D::chip_default();

  scene.conductors.reserve(wires.size() + (lower_plane ? 1 : 0) + (upper_plane ? 1 : 0));
  for (std::size_t i = 0; i < wires.size(); ++i) {
    scene.conductors.emplace_back(wires[i].xl, wires[i].zl, wires[i].xr, wires[i].zr, "c" + std::to_string(i));
  }
  if (lower_plane != nullptr) {
    scene.conductors.emplace_back(px0, z_lo, px1, lower_plane->z1, "lower");
  }
  if (upper_plane != nullptr) {
    scene.conductors.emplace_back(px0, upper_plane->z0, px1, z_hi, "upper");
  }

  scene.dielectric_layers = clipSlabs(full_slabs, z_lo, z_hi);
  if (lower_plane != nullptr || upper_plane != nullptr) {
    scene.boundary.explicit_domain = sfs::Box2D(px0, z_lo, px1, z_hi);
    scene.boundary.xl = sfs::BoundaryMode::Open;
    scene.boundary.xr = sfs::BoundaryMode::Open;
    scene.boundary.zl = sfs::BoundaryMode::Grounded;
    scene.boundary.zr = (upper_plane != nullptr) ? sfs::BoundaryMode::Grounded : sfs::BoundaryMode::Open;
  }

  sfs::fdm::FDM2DConfig cfg;
  cfg.grid.h_min = std::clamp(h_min_frac * min_dim, h_min_floor, 0.025);
  cfg.grid.stretch_ratio = stretch;
  cfg.grid.h_max = std::clamp((px1 - px0) / 60.0, 1.0, 10.0);
  cfg.grid.open_padding_xy = 5.0;
  cfg.grid.open_padding_z = 5.0;
  cfg.grid.coord_eps = 1e-6;

  sfs::fdm::FDM2DSolver solver(cfg);
  auto res = solver.solve(scene, 0);
  return res.capacitances;
}

inline std::map<std::string, double> readWidthsFile(const std::string& path)
{
  std::ifstream in(path);
  if (!in) throw std::runtime_error("cannot open widths file: " + path);
  std::map<std::string, double> m;
  std::string line;
  while (std::getline(in, line)) {
    if (line.empty() || line[0] == '#') continue;
    std::istringstream ss(line);
    std::string k;
    double v = 0.0;
    if (ss >> k >> v) m[k] = v;
  }
  return m;
}

}  // namespace ircx::pattern_lib
