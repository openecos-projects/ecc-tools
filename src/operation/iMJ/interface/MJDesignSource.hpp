// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <any>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace imj {

class DAModel;

struct NativeAntennaSummary
{
  bool checked = false;
  bool coverage_complete = false;
  uint64_t net_count = 0;
  uint64_t connected_net_count = 0;
  uint64_t wire_count = 0;
  uint64_t violation_count = 0;
  uint64_t rule_layer_count = 0;
  uint64_t covered_rule_layer_count = 0;
  uint64_t skipped_rule_layer_count = 0;
  // Diagnostic only: routed nets without an explicit ANTENNAGATEAREA. A
  // diffusion-only terminal can still provide a valid antenna denominator.
  uint64_t nets_without_gate = 0;
  // Final per-net coverage diagnostic: routed nets with neither positive gate
  // nor positive diffusion antenna area on any terminal.
  uint64_t nets_without_terminal_antenna_info = 0;
  uint64_t pins_missing_antenna_info = 0;
  uint64_t pins_with_gate_area = 0;
  // Per-layer-event diagnostic. A component can gain a gate through a later
  // layer/via event, so this is not a final net-coverage failure by itself.
  uint64_t components_without_gate = 0;
  uint64_t skipped_segments = 0;
  uint64_t conductors_out_of_range = 0;
  uint64_t partial_areas_dropped = 0;
  // Number of antenna oxide models omitted because native checking currently
  // selects only the default/first model.
  uint64_t unsupported_oxide_model_count = 0;
  // Diagnostic only, outside the iDB checker scope. Count canonical
  // pin annotations on signal nets, per occurrence, not violations.
  uint64_t unmodeled_max_area_car_count = 0;
  uint64_t unmodeled_max_side_area_car_count = 0;
  uint64_t unmodeled_max_cut_car_count = 0;
  uint64_t unsupported_polygon_count = 0;
  uint64_t unsupported_route_shape_count = 0;
  uint64_t via_geometry_count = 0;
  std::string rule_file;
  std::string report_path;
  std::vector<std::string> violations;
  std::vector<std::string> coverage_diagnostics;
};

using MJConfigMap = std::map<std::string, std::any>;

// Backend hooks for the iMJ work models and writeback.
struct MJDesignSource
{
  std::function<void(MJConfigMap&)> insert_filler;
  std::function<void(MJConfigMap&)> insert_metal;
  std::function<NativeAntennaSummary(MJConfigMap&)> check_antenna;
  std::function<void(DAModel&)> wrap_driver_design;
  std::function<void(MJConfigMap&)> flatten_def;
  std::function<void(MJConfigMap&)> cut_def;
  std::function<bool(MJConfigMap&)> repair_antenna;
};

}  // namespace imj
