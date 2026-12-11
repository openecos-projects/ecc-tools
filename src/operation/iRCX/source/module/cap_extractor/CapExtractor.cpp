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
#include "CapExtractor.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "CEModel.hpp"
#include "DataManager.hpp"
#include "GridSides.hpp"
#include "Logger.hpp"
#include "Monitor.hpp"
#include "PatternCrossLayers.hpp"
#include "ProcessBinding.hpp"
#include "ProcessEvaluator.hpp"
#include "ReciprocalCap.hpp"
#include "TopologyWires.hpp"
#include "Utility.hpp"

namespace ircx {
namespace {

std::optional<pattern::GridCaps> evaluateGridSection(const pattern::PatternGrid& grid,
                                                               const std::string& master, const std::string& below,
                                                               const std::string& above, const GridSection& part,
                                                               double scale, std::string& error)
{
  const auto lower = pattern::gridFace(part.width, part.lower_spacing, part.lower != nullptr);
  const auto upper = pattern::gridFace(part.width, part.upper_spacing, part.upper != nullptr);
  // Etch and wall correction use process micrometres; P-grid axes are in layout micrometres.
  const double left = part.lower ? lower.spacing / scale : -1.0;
  const double right = part.upper ? upper.spacing / scale : -1.0;
  auto lookup = [&](double width) {
    return grid.queryChecked(master, below, above, width / scale, left, right, error);
  };
  auto caps = lookup(lower.width);
  if (!caps) {
    return std::nullopt;
  }
  if (lower.width != upper.width) {
    // A closing gap changes only its facing wall; combine directional ground and coupling contributions.
    const auto other = lookup(upper.width);
    if (!other) {
      return std::nullopt;
    }
    caps->ground = caps->ground_low + other->ground_high;
    caps->right = other->right;
    caps->width_clamped |= other->width_clamped;
    caps->gap_clamped |= other->gap_clamped;
  }
  return caps;
}

void buildGridSections(Database& database, CEModel& ce_model, CornerData& corner)
{
  const double layout_unit = 1.0 / database.get_layout_data().get_dbu_per_micron();
  const double unit = corner.get_half_node_scale_factor() * layout_unit;
  TopologyWires wires(database, corner, unit);
  std::vector<std::vector<bool>> duplicates(wires.inputs.size());
  for (std::size_t i = 0; i < wires.inputs.size(); ++i) {
    auto& edge = *wires.edges[i];
    const auto line = edge.get_capacitance_line();
    for (const auto& piece : ce_model.neighborhood->pieces(edge, line.get_lower(), line.get_upper(), layout_unit, false)) {
      const auto sides = pattern::gridSides(edge, piece, unit);
      wires.addSpan(i, piece.lo, piece.hi, sides.lower, sides.upper);
      if (!edge.get_is_special_net()) {
        duplicates[i].push_back(piece.duplicate);
      }
    }
  }

  const auto etched = evaluateCapacitanceGridProfiles(wires.inputs);
  if (!etched) {
    RCXLOG.error(Loc::current(), "Invalid capacitance geometry: ", etched.error);
  }

  ce_model.sections.clear();
  for (std::size_t i = 0; i < wires.inputs.size(); ++i) {
    if (wires.edges[i]->get_is_special_net()) {
      continue;
    }
    auto& sections = ce_model.sections[wires.edges[i]];
    for (const auto& segment : (*etched)[i]) {
      if (duplicates[i][segment.source_span]) {
        continue;
      }
      const auto& span = wires.inputs[i].spans[segment.source_span];
      sections.push_back({static_cast<int32_t>(std::llround(segment.start / unit)),
                          static_cast<int32_t>(std::llround(segment.end / unit)),
                          span.lower_neighbor == kNoWireNeighbor ? nullptr : wires.edges[span.lower_neighbor],
                          span.upper_neighbor == kNoWireNeighbor ? nullptr : wires.edges[span.upper_neighbor],
                          segment.geometry.width, segment.lower_spacing, segment.upper_spacing});
    }
  }
}

void addDirectedCoupling(Database& database, CEModel& ce_model, int32_t corner_idx, int32_t net_idx, int32_t edge_idx,
                         TopoEdge* neighbor, int32_t lo, int32_t hi, double cap, std::vector<double>& ground)
{
  if (neighbor->get_is_special_net()) {
    ground[edge_idx] += cap;
  } else if (neighbor->get_net_idx() != net_idx) {
    auto& pool = database.get_topo_pool();
    ce_model.directed[net_idx].push_back(
        {pool.get_edge_idx(net_idx, edge_idx), pool.get_edge_idx(neighbor->get_net_idx(), neighbor->get_edge_idx()),
         corner_idx, lo, hi, cap});
  }
}

std::string evaluateSpan(Database& database, CEModel& ce_model, CornerData& corner, int32_t corner_idx, int32_t net_idx,
                         int32_t edge_idx, TopoEdge& edge, EdgeEnvInterval& interval, int32_t start_coord,
                         int32_t end_coord, const std::vector<GridSection>& sections, std::vector<double>& ground)
{
  if (end_coord <= start_coord) {
    return {};
  }

  const auto [below_layer, above_layer] = pattern::crossLayers(interval.get_cross_layer_overlap_list(), start_coord, end_coord);
  const auto& design_names = database.get_layer_table().get_design_idx_to_name_map();
  const auto& master = design_names.at(edge.get_layer_idx());
  const std::string below = below_layer == 0 ? "SUBSTRATE" : design_names.at(below_layer);
  const std::string above = above_layer == -1 ? "-" : design_names.at(above_layer);

  const double unit = 1.0 / database.get_layout_data().get_dbu_per_micron();
  const double scale = corner.get_half_node_scale_factor();
  ce_model.neighborhood->recordQuery(edge, start_coord, end_coord, unit);

  auto part = std::lower_bound(sections.begin(), sections.end(), start_coord,
                               [](const GridSection& section, int32_t start) { return section.hi <= start; });
  for (; part != sections.end() && part->lo < end_coord; ++part) {
    const int32_t lo = std::max(start_coord, part->lo);
    const int32_t hi = std::min(end_coord, part->hi);
    std::string error;
    const auto caps = evaluateGridSection(*ce_model.grid, master, below, above, *part, scale, error);
    if (!caps) {
      return error;
    }
    ce_model.neighborhood->recordGridCoverage(hi - lo, caps->width_clamped, caps->gap_clamped);
    const double length = unit * (hi - lo);
    ground[edge_idx] += length * caps->ground;
    if (part->lower) {
      addDirectedCoupling(database, ce_model, corner_idx, net_idx, edge_idx, part->lower, lo, hi, length * caps->left, ground);
    }
    if (part->upper) {
      addDirectedCoupling(database, ce_model, corner_idx, net_idx, edge_idx, part->upper, lo, hi, length * caps->right, ground);
    }
  }
  return {};
}

std::string extractNetCapacitance(Database& database, CEModel& ce_model, CornerData& corner, int32_t corner_idx, int32_t net_idx)
{
  auto& layer_table = database.get_layer_table();
  auto edge_list = database.get_topo_pool().get_net_edge_list(net_idx);
  auto& net_env = database.get_net_env_list()[net_idx];
  auto& ground = database.get_rc_data().get_corner_net_ground_capacitance_list(CornerNetIdx(corner_idx, net_idx));

  for (int32_t edge_idx = 0; edge_idx < static_cast<int32_t>(edge_list.size()); ++edge_idx) {
    TopoEdge& edge = edge_list[edge_idx];
    if (!edge.get_is_wire() || !findProcessConductor(corner, layer_table, edge.get_layer_idx())) {
      continue;
    }
    const auto& sections = std::as_const(ce_model.sections).at(&edge);
    for (EdgeEnvInterval& env_interval : net_env.get_edge_interval_list(edge_idx)) {
      const auto [lo, hi] = edge.get_capacitance_span(env_interval.get_start_coord(), env_interval.get_end_coord());
      std::vector<int32_t> coords{lo, hi};
      for (const CrossLayerOverlap& overlap : env_interval.get_cross_layer_overlap_list()) {
        coords.push_back(std::max(lo, overlap.get_start_coord()));
        coords.push_back(std::min(hi, overlap.get_end_coord()));
      }
      RCXUTIL.sortAndUnique(coords);
      for (std::size_t i = 0; i + 1 < coords.size(); ++i) {
        auto error = evaluateSpan(database, ce_model, corner, corner_idx, net_idx, edge_idx, edge, env_interval,
                                  coords[i], coords[i + 1], sections, ground);
        if (!error.empty()) {
          return error;
        }
      }
    }
  }
  return {};
}

void extractCornerCapacitance(Database& database, CEModel& ce_model, int32_t corner_idx)
{
  auto& corner = database.get_corner_data_list()[corner_idx];
  if (!std::isfinite(corner.get_half_node_scale_factor()) || corner.get_half_node_scale_factor() <= 0) {
    RCXLOG.error(Loc::current(), "invalid capacitance HALF_NODE_SCALE_FACTOR");
  }
  ce_model.grid = ce_model.grid_override ? ce_model.grid_override : corner.get_pattern_grid();
  if (!ce_model.grid) {
    RCXLOG.error(Loc::current(), "missing pattern grid for process corner ", corner_idx);
  }
  buildGridSections(database, ce_model, corner);

  const int32_t net_num = database.get_layout_data().get_regular_net_num();
  const int32_t thread_num = RCXUTIL.getThreadNum(net_num, RCXDM.getConfig().thread_number);
  std::vector<std::string> errors(net_num);
#pragma omp parallel for schedule(dynamic) num_threads(thread_num)
  for (int32_t net_idx = 0; net_idx < net_num; ++net_idx) {
    errors[net_idx] = extractNetCapacitance(database, ce_model, corner, corner_idx, net_idx);
  }
  for (int32_t net_idx = 0; net_idx < net_num; ++net_idx) {
    if (!errors[net_idx].empty()) {
      RCXLOG.error(Loc::current(), "Capacitance extraction failed for net ", net_idx, ": ", errors[net_idx]);
    }
  }
}

void finishPatternCoupling(Database& database, CEModel& ce_model)
{
  std::map<std::tuple<int32_t, int32_t, int32_t>, pattern::ReciprocalCap> pairs;
  for (const auto& net : ce_model.directed) {
    for (const auto& observation : net) {
      const auto key = std::tuple{std::min(observation.first, observation.second),
                                  std::max(observation.first, observation.second), observation.corner};
      pairs[key].add(observation.first < observation.second, observation.lo, observation.hi, observation.cap);
    }
  }
  for (const auto& [key, reciprocal] : pairs) {
    const auto [first, second, corner] = key;
    database.get_rc_data().append_net_coupling_cap_entry(
        database.get_topo_pool().get_edge(first).get_net_idx(), first, second, corner, reciprocal.value());
  }
  ce_model.directed.clear();
}

}  // namespace

// public

void CapExtractor::initInst()
{
  if (_ce_instance == nullptr) {
    _ce_instance = new CapExtractor();
  }
}

CapExtractor& CapExtractor::getInst()
{
  if (_ce_instance == nullptr) {
    RCXLOG.error(Loc::current(), "The instance not initialized!");
  }
  return *_ce_instance;
}

void CapExtractor::destroyInst()
{
  if (_ce_instance != nullptr) {
    delete _ce_instance;
    _ce_instance = nullptr;
  }
}

void CapExtractor::extract()
{
  Monitor monitor;
  RCXLOG.info(Loc::current(), "Starting...");

  auto& database = RCXDM.getDatabase();
  const int32_t corner_num = static_cast<int32_t>(database.get_corner_data_list().size());
  const int32_t net_num = database.get_layout_data().get_regular_net_num();
  database.get_rc_data().initCapacitance(corner_num, net_num, database.get_topo_pool());

  CEModel ce_model;
  const char* path = std::getenv("IRCX_PATTERN_GRID");
  if ((path && *path) && database.get_corner_data_list().size() != 1)
    RCXLOG.error(Loc::current(), "global grid override requires exactly one process corner");
  if (path && *path) _grid_override = std::make_shared<const pattern::PatternGrid>(path);
  _neighborhood = std::make_unique<pattern::GridNeighborhood>(database.get_topo_pool());
  _directed.assign(RCXDM.getDatabase().get_layout_data().get_regular_net_num(), {});
  extractCapacitance();
  _sections.clear();
  _neighborhood.reset();
  _grid.reset();
  _grid_override.reset();

  RCXLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

// private

CapExtractor* CapExtractor::_ce_instance = nullptr;

void CapExtractor::extractCapacitance(CEModel& ce_model)
{
  const int32_t corner_num = static_cast<int32_t>(RCXDM.getDatabase().get_corner_data_list().size());
  for (int32_t corner_idx = 0; corner_idx < corner_num; ++corner_idx) {
    extractCornerCapacitance(ce_model, corner_idx);
  }
  finishPatternCoupling(ce_model);
  RCXDM.getDatabase().get_rc_data().merge_net_coupling_cap_entry_list();
}

void CapExtractor::extractCornerCapacitance(CEModel& ce_model, int32_t corner_idx)
{
  const auto& corner = RCXDM.getDatabase().get_corner_data_list()[corner_idx];
  if (!std::isfinite(corner.get_half_node_scale_factor()) || corner.get_half_node_scale_factor() <= 0)
    RCXLOG.error(Loc::current(), "invalid capacitance HALF_NODE_SCALE_FACTOR");
  _grid = _grid_override ? _grid_override : corner.get_pattern_grid();
  if (!_grid) RCXLOG.error(Loc::current(), "missing pattern grid for process corner ", corner_idx);
  buildGridSections(RCXDM.getDatabase().get_corner_data_list()[corner_idx]);
  int32_t net_num = RCXDM.getDatabase().get_layout_data().get_regular_net_num();
  int32_t thread_num = RCXUTIL.getThreadNum(net_num, RCXDM.getConfig().thread_number);
  std::vector<std::string> errors(net_num);
#pragma omp parallel for schedule(dynamic) num_threads(thread_num)
  for (int32_t net_idx = 0; net_idx < net_num; ++net_idx) {
    errors[net_idx] = extractNetCapacitance(ce_model, corner_idx, net_idx);
  }
  for (int32_t net_idx = 0; net_idx < net_num; ++net_idx) {
    if (!errors[net_idx].empty()) {
      RCXLOG.error(Loc::current(), "Capacitance extraction failed for net ", net_idx, ": ", errors[net_idx]);
    }
  }
}

void CapExtractor::buildGridSections(CEModel& ce_model, CornerData& corner)
{
  auto& database = RCXDM.getDatabase();
  const double layout_unit = 1.0 / database.get_layout_data().get_dbu_per_micron();
  const double unit = corner.get_half_node_scale_factor() * layout_unit;
  TopologyWires wires(database, corner, unit);
  std::vector<std::vector<bool>> duplicates(wires.inputs.size());
  for (std::size_t i = 0; i < wires.inputs.size(); ++i) {
    auto& edge = *wires.edges[i];
    const auto line = edge.get_capacitance_line();
    for (const auto& piece : ce_model.neighborhood->pieces(edge, line.get_lower(), line.get_upper(), layout_unit, false)) {
      const auto sides = pattern::gridSides(edge, piece, unit);
      wires.addSpan(i, piece.lo, piece.hi, sides.lower, sides.upper);
      if (!edge.get_is_special_net()) {
        duplicates[i].push_back(piece.duplicate);
      }
    }
  }
  const auto etched = evaluateCapacitanceGridProfiles(wires.inputs);
  if (!etched) {
    RCXLOG.error(Loc::current(), "Invalid capacitance geometry: ", etched.error);
  }
  ce_model.sections.clear();
  for (std::size_t i = 0; i < wires.inputs.size(); ++i) {
    if (wires.edges[i]->get_is_special_net()) {
      continue;
    }
    auto& sections = ce_model.sections[wires.edges[i]];
    for (const auto& segment : (*etched)[i]) {
      if (duplicates[i][segment.source_span]) {
        continue;
      }
      const auto& span = wires.inputs[i].spans[segment.source_span];
      sections.push_back({static_cast<int32_t>(std::llround(segment.start / unit)),
                          static_cast<int32_t>(std::llround(segment.end / unit)),
                          span.lower_neighbor == kNoWireNeighbor ? nullptr : wires.edges[span.lower_neighbor],
                          span.upper_neighbor == kNoWireNeighbor ? nullptr : wires.edges[span.upper_neighbor],
                          segment.geometry.width, segment.lower_spacing, segment.upper_spacing});
    }
  }
}

void CapExtractor::buildGridSections(CornerData& corner)
{
  auto& database = RCXDM.getDatabase();
  const double unit = 1.0 / database.get_layout_data().get_dbu_per_micron();
  TopologyWires wires(database, corner, unit);
  std::vector<std::vector<bool>> duplicates(wires.inputs.size());
  for (std::size_t i = 0; i < wires.inputs.size(); ++i) {
    auto& edge = *wires.edges[i];
    const auto& line = edge.get_line_segment();
    for (const auto& piece : _neighborhood->pieces(edge, line.get_lower(), line.get_upper(), unit, false)) {
      const auto sides = pattern::gridSides(edge, piece, unit);
      wires.addSpan(i, piece.lo, piece.hi, sides.lower, sides.upper);
      if (!edge.get_is_special_net()) duplicates[i].push_back(piece.duplicate);
    }
  }
  const auto etched = evaluateWireEtchProfiles(wires.inputs, ProcessEffectType::kCapacitance, EtchDimensions::kPlanar);
  if (!etched) RCXLOG.error(Loc::current(), "Invalid capacitance geometry: ", etched.error);
  _sections.clear();
  for (std::size_t i = 0; i < wires.inputs.size(); ++i) {
    if (wires.edges[i]->get_is_special_net()) continue;
    auto& sections = _sections[wires.edges[i]];
    for (const auto& segment : (*etched)[i]) {
      if (duplicates[i][segment.source_span]) continue;
      const auto& span = wires.inputs[i].spans[segment.source_span];
      sections.push_back({static_cast<int32_t>(std::llround(segment.start / unit)), static_cast<int32_t>(std::llround(segment.end / unit)),
                          span.lower_neighbor == kNoWireNeighbor ? nullptr : wires.edges[span.lower_neighbor],
                          span.upper_neighbor == kNoWireNeighbor ? nullptr : wires.edges[span.upper_neighbor],
                          segment.geometry.width, segment.lower_spacing, segment.upper_spacing});
    }
  }
}

std::string CapExtractor::extractNetCapacitance(int32_t corner_idx, int32_t net_idx)
{
  std::span<TopoEdge> edge_list = RCXDM.getDatabase().get_topo_pool().get_net_edge_list(net_idx);
  for (int32_t edge_idx = 0; edge_idx < static_cast<int32_t>(edge_list.size()); ++edge_idx) {
    auto error = extractEdgeCapacitance(ce_model, corner_idx, net_idx, edge_idx);
    if (!error.empty()) {
      return error;
    }
  }
  return {};
}

std::string CapExtractor::extractEdgeCapacitance(CEModel& ce_model, int32_t corner_idx, int32_t net_idx, int32_t edge_idx)
{
  Database& database = RCXDM.getDatabase();
  std::span<TopoEdge> edge_list = database.get_topo_pool().get_net_edge_list(net_idx);
  TopoEdge& edge = edge_list[edge_idx];
  if (!edge.get_is_wire()) {
    return {};
  }

  NetEnv& net_env = database.get_net_env_list()[net_idx];
  std::span<EdgeEnvInterval> env_interval_list = net_env.get_edge_interval_list(edge_idx);
  const int32_t interval_num = static_cast<int32_t>(env_interval_list.size());
  for (int32_t interval_idx = 0; interval_idx < interval_num; ++interval_idx) {
    auto error = extractEdgeIntervalCapacitance(ce_model, corner_idx, net_idx, edge_idx, interval_idx);
    if (!error.empty()) {
      return error;
    }
  }
  return {};
}

std::string CapExtractor::extractEdgeIntervalCapacitance(CEModel& ce_model, int32_t corner_idx, int32_t net_idx, int32_t edge_idx,
                                                         int32_t interval_idx)
{
  Database& database = RCXDM.getDatabase();
  NetEnv& net_env = database.get_net_env_list()[net_idx];
  EdgeEnvInterval& env_interval = net_env.get_edge_interval_list(edge_idx)[interval_idx];
  const auto& edge = database.get_topo_pool().get_net_edge_list(net_idx)[edge_idx];
  const auto [lo, hi] = edge.get_capacitance_span(env_interval.get_start_coord(), env_interval.get_end_coord());
  std::vector<int32_t> coord_list{lo, hi};
  for (CrossLayerOverlap& cross_layer_overlap : env_interval.get_cross_layer_overlap_list()) {
    coord_list.push_back(std::max(lo, cross_layer_overlap.get_start_coord()));
    coord_list.push_back(std::min(hi, cross_layer_overlap.get_end_coord()));
  }
  RCXUTIL.sortAndUnique(coord_list);

  for (int32_t coord_idx = 0; coord_idx + 1 < static_cast<int32_t>(coord_list.size()); ++coord_idx) {
    auto error = extractCapacitanceSpan(ce_model, corner_idx, net_idx, edge_idx, interval_idx, coord_list[coord_idx],
                                        coord_list[coord_idx + 1]);
    if (!error.empty()) {
      return error;
    }
  }
  return {};
}

std::string CapExtractor::extractCapacitanceSpan(CEModel& ce_model, int32_t corner_idx, int32_t net_idx, int32_t edge_idx,
                                                 int32_t interval_idx, int32_t start_coord, int32_t end_coord)
{
  if (end_coord <= start_coord) {
    return {};
  }
  auto& database = RCXDM.getDatabase();
  auto& corner = database.get_corner_data_list()[corner_idx];
  auto& edge = database.get_topo_pool().get_net_edge_list(net_idx)[edge_idx];
  const auto* conductor = getProcessConductor(corner, edge.get_layer_idx());
  if (!conductor) {
    return {};
  }

  auto& interval = database.get_net_env_list()[net_idx].get_edge_interval_list(edge_idx)[interval_idx];
  const auto [below_layer, above_layer] = pattern::crossLayers(interval.get_cross_layer_overlap_list(), start_coord, end_coord);
  // Captab contexts use LEF/DEF names; process names belong to the ITF binding.
  const auto& design_names = database.get_layer_table().get_design_idx_to_name_map();
  const auto& master = design_names.at(edge.get_layer_idx());
  const std::string below = below_layer == 0 ? "SUBSTRATE" : design_names.at(below_layer);
  const std::string above = above_layer == -1 ? "-" : design_names.at(above_layer);
  // Captab dimensions are planar micrometres; cross-layer context can split an etched section.
  const double unit = 1.0 / database.get_layout_data().get_dbu_per_micron();
  _neighborhood->recordQuery(edge, start_coord, end_coord, unit);
  const auto& sections = std::as_const(_sections).at(&edge);
  auto& ground = database.get_rc_data().get_corner_net_ground_capacitance_list(CornerNetIdx(corner_idx, net_idx));
  auto part = std::lower_bound(sections.begin(), sections.end(), start_coord,
                               [](const GridSection& section, int32_t start) { return section.hi <= start; });
  for (; part != sections.end() && part->lo < end_coord; ++part) {
    const int32_t lo = std::max(start_coord, part->lo), hi = std::min(end_coord, part->hi);
    std::string error;
    const auto caps = _grid->queryChecked(master, below, above, part->width, part->lower_spacing, part->upper_spacing, error);
    if (!caps) return error;
    _neighborhood->recordGridCoverage(hi - lo, caps->width_clamped, caps->gap_clamped);
    const double length = unit * (hi - lo);
    ground[edge_idx] += length * caps->ground;
    if (part->lower)
      addDirectedCoupling(corner_idx, net_idx, edge_idx, part->lower, lo, hi, length * caps->left);
    if (part->upper)
      addDirectedCoupling(corner_idx, net_idx, edge_idx, part->upper, lo, hi, length * caps->right);
  }
  return {};
}

const ProcessConductor* CapExtractor::getProcessConductor(CornerData& corner_data, int32_t design_layer_idx)
{
  return findProcessConductor(corner_data, RCXDM.getDatabase().get_layer_table(), design_layer_idx);
}

void CapExtractor::addDirectedCoupling(CEModel& ce_model, int32_t corner_idx, int32_t net_idx, int32_t edge_idx,
                                       TopoEdge* neighbor, int32_t lo, int32_t hi, double cap)
{
  auto& database = RCXDM.getDatabase();
  if (neighbor->get_is_special_net()) {
    database.get_rc_data().get_corner_net_ground_capacitance_list(CornerNetIdx(corner_idx, net_idx))[edge_idx] += cap;
  } else if (neighbor->get_net_idx() != net_idx) {
    auto& pool = database.get_topo_pool();
    ce_model.directed[net_idx].push_back(
        {pool.get_edge_idx(net_idx, edge_idx), pool.get_edge_idx(neighbor->get_net_idx(), neighbor->get_edge_idx()), corner_idx, lo, hi, cap});
  }
}

void CapExtractor::finishPatternCoupling(CEModel& ce_model)
{
  std::map<std::tuple<int32_t, int32_t, int32_t>, pattern::ReciprocalCap> pairs;
  for (const auto& net : ce_model.directed) {
    for (const auto& observation : net) {
      const auto key = std::tuple{std::min(observation.first, observation.second), std::max(observation.first, observation.second), observation.corner};
      pairs[key].add(observation.first < observation.second, observation.lo, observation.hi, observation.cap);
    }
  }
  auto& database = RCXDM.getDatabase();
  for (const auto& [key, reciprocal] : pairs) {
    auto [first, second, corner] = key;
    database.get_rc_data().append_net_coupling_cap_entry(database.get_topo_pool().get_edge(first).get_net_idx(), first, second, corner, reciprocal.value());
  }
  ce_model.directed.clear();
}

}  // namespace ircx
