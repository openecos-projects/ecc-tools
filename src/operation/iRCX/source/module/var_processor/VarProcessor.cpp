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
#include "VarProcessor.hpp"

#include <cmath>
#include <map>
#include <span>
#include <string>
#include <vector>

#include "CornerData.hpp"
#include "DataManager.hpp"
#include "DensityGeometry.hpp"
#include "EdgeEtchInterval.hpp"
#include "LayoutMetal.hpp"
#include "Logger.hpp"
#include "Monitor.hpp"
#include "ProcessBinding.hpp"
#include "ircx/itf/Conductor.hpp"
#include "ircx/process/Evaluator.hpp"
#include "TopologyWires.hpp"

namespace ircx {
namespace {

process::Result<void, std::string> collectWireEnvironments(Database& database, TopologyWires& wires, double unit)
{
  const auto& special_env = database.get_special_edge_env_list();
  const auto* special_base = database.get_topo_pool().get_special_edge_pool().data();
  for (std::size_t i = 0; i < wires.edges.size(); ++i) {
    const auto& edge = *wires.edges[i];
    std::span<const EdgeEnvInterval> environment;
    if (edge.get_is_special_net()) {
      const auto index = static_cast<std::size_t>(&edge - special_base);
      if (index >= special_env.size()) {
        return std::string("missing special-wire environment");
      }
      environment = special_env[index];
    } else {
      environment = database.get_net_env_list()[edge.get_net_idx()].get_edge_interval_list(edge.get_edge_idx());
    }
    for (const auto& interval : environment) {
      wires.addSpan(i, interval.get_start_coord(), interval.get_end_coord(), interval.get_lower_adjacent_edge(),
                    interval.get_upper_adjacent_edge());
    }
    if (environment.empty()) {
      const auto& line = edge.get_line_segment();
      wires.inputs[i].spans.push_back({line.get_lower() * unit, line.get_upper() * unit});
    }
  }
  return {};
}

process::Result<std::map<int32_t, MetalDensity>, std::string> buildRequiredDensities(
    LayoutData& layout, const CornerData& corner, const TopologyWires& wires,
    const std::vector<std::vector<process::EffectiveWireSegment>>& etched, itf::EffectDomain effect)
{
  std::map<int32_t, const itf::Conductor*> wanted;
  for (std::size_t i = 0; i < wires.inputs.size(); ++i) {
    const auto& wire = wires.inputs[i];
    const auto& model = wire.conductor->thickness_polynomial;
    if (!model) {
      continue;
    }
    for (const auto& segment : etched[i]) {
      const auto width = model->width_basis == itf::GeometryBasis::kDrawn ? wire.width : segment.geometry.width;
      if (process::polynomialNeedsDensity(*model, width)) {
        wanted.emplace(wires.edges[i]->get_layer_idx(), wire.conductor);
        break;
      }
    }
  }

  std::map<int32_t, MetalDensity> densities;
  if (wanted.empty()) {
    return densities;
  }

  const auto shapes = collectLayoutMetal(layout, corner.get_half_node_scale_factor());
  if (!shapes) {
    return shapes.error;
  }
  for (const auto& [layer, conductor] : wanted) {
    const auto found = shapes->find(layer);
    const auto metal = found == shapes->end() ? std::span<const DensityRect>{} : std::span<const DensityRect>(found->second);
    auto index = conductor->thickness_polynomial->density_basis == itf::GeometryBasis::kFabricated
                     ? buildFabricatedMetalDensity(metal, *conductor, effect)
                     : MetalDensity::build(metal);
    if (!index) {
      return index.error + " on " + conductor->name;
    }
    densities.emplace(layer, std::move(*index));
  }
  return densities;
}

process::Result<std::vector<std::vector<EdgeEtchInterval>>, std::string> finalizeEtchIntervals(
    const TopologyWires& wires, std::vector<std::vector<process::EffectiveWireSegment>>& etched,
    const std::map<int32_t, MetalDensity>& densities, itf::EffectDomain effect)
{
  std::vector<std::vector<EdgeEtchInterval>> intervals(wires.inputs.size());
  bool has_taper = false;
  for (std::size_t i = 0; i < wires.inputs.size(); ++i) {
    const auto& wire = wires.inputs[i];
    const auto& edge = *wires.edges[i];
    const bool horizontal = edge.get_line_segment().get_is_horizontal();
    const auto index = densities.find(edge.get_layer_idx());
    const MetalDensity* density = index == densities.end() ? nullptr : &index->second;
    const auto& model = wire.conductor->thickness_polynomial;
    const bool fabricated = model && model->density_basis == itf::GeometryBasis::kFabricated;
    auto finalized = finalizeDensityGeometry(wire, etched[i], horizontal, fabricated ? nullptr : density,
                                             fabricated ? density : nullptr, effect);
    if (!finalized) {
      return finalized.error;
    }
    etched[i] = std::move(*finalized);
    for (const auto& segment : etched[i]) {
      has_taper |= segment.geometry.side_tangent != 0;
      if (!edge.get_is_special_net()) {
        intervals[i].emplace_back(wire.center, wires.drawnQuery(i, wire.spans[segment.source_span]), segment);
      }
    }
  }
  if (has_taper) {
    const auto valid = process::validateWireGeometryProfiles(wires.inputs, etched, effect);
    if (!valid) {
      return valid.error;
    }
  }
  return intervals;
}

process::Result<void, std::string> buildCornerEtchProfiles(Database& database, int32_t corner_idx,
                                                         CornerNetPool<NetEtchProfile>& profiles)
{
  auto& layout = database.get_layout_data();
  auto& corner = database.get_corner_data_list()[corner_idx];
  const double unit = corner.get_half_node_scale_factor() / layout.get_dbu_per_micron();
  TopologyWires wires(database, corner, unit);

  if (const auto collected = collectWireEnvironments(database, wires, unit); !collected) {
    return collected.error;
  }

  constexpr auto effect = itf::EffectDomain::kResistance;
  auto etched = process::evaluateResistanceEtchProfiles(wires.inputs);
  if (!etched) {
    return etched.error;
  }

  const auto densities = buildRequiredDensities(layout, corner, wires, *etched, effect);
  if (!densities) {
    return densities.error;
  }

  auto intervals = finalizeEtchIntervals(wires, *etched, *densities, effect);
  if (!intervals) {
    return intervals.error;
  }

  for (int32_t net = 0; net < layout.get_regular_net_num(); ++net) {
    auto& profile = profiles.get_item({corner_idx, net});
    for (const auto& edge : database.get_topo_pool().get_net_edge_list(net)) {
      if (!edge.get_is_wire()) {
        profile.append_edge_interval_list({});
        continue;
      }
      if (!findProcessConductor(corner, database.get_layer_table(), edge.get_layer_idx())) {
        return "missing conductor process binding for design layer " + std::to_string(edge.get_layer_idx());
      }
      profile.append_edge_interval_list(std::move((*intervals)[wires.index(&edge)]));
    }
  }
  return {};
}

}  // namespace

// public

void VarProcessor::initInst()
{
  if (_vp_instance == nullptr) {
    _vp_instance = new VarProcessor();
  }
}

VarProcessor& VarProcessor::getInst()
{
  if (_vp_instance == nullptr) {
    RCXLOG.error(Loc::current(), "The instance not initialized!");
  }
  return *_vp_instance;
}

void VarProcessor::destroyInst()
{
  if (_vp_instance != nullptr) {
    delete _vp_instance;
    _vp_instance = nullptr;
  }
}

void VarProcessor::process()
{
  Monitor monitor;
  RCXLOG.info(Loc::current(), "Starting...");

  auto& database = RCXDM.getDatabase();
  if (database.get_layout_data().get_dbu_per_micron() <= 0) {
    RCXLOG.error(Loc::current(), "invalid process geometry database unit");
  }
  for (const auto& corner : database.get_corner_data_list()) {
    const double scale = corner.get_half_node_scale_factor();
    if (!std::isfinite(scale) || scale <= 0) {
      RCXLOG.error(Loc::current(), "invalid process geometry HALF_NODE_SCALE_FACTOR");
    }
  }

  const int32_t corners = static_cast<int32_t>(database.get_corner_data_list().size());
  CornerNetPool<NetEtchProfile> profiles;
  profiles.init(corners, database.get_layout_data().get_regular_net_num());
  for (int32_t corner = 0; corner < corners; ++corner) {
    const auto built = buildCornerEtchProfiles(database, corner, profiles);
    if (!built) {
      RCXLOG.error(Loc::current(), "Resistance geometry failed for corner ", corner, ": ", built.error);
    }
  }
  database.get_corner_net_etch_profile_pool() = std::move(profiles);

  RCXLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

// private

VarProcessor* VarProcessor::_vp_instance = nullptr;

}  // namespace ircx
