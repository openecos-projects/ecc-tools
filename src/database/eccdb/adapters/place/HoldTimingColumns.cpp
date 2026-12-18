// SPDX-License-Identifier: MulanPSL-2.0
#include <unordered_map>
#include <unordered_set>

#include "TimingColumns.h"
#include "TimingData.hpp"

namespace eccdb {
namespace {
void appendQualification(std::vector<int32_t>& valid, std::vector<int32_t>& reasons, const ista::TimingMinQualification& qualification)
{
  appendTimingRow(valid, qualification.valid[0], qualification.valid[1]);
  appendTimingRow(reasons, qualification.reason[0], qualification.reason[1]);
}
}  // namespace

void buildHoldColumns(PlaceTable& table, const PlaceTable& geometry, const ista::TimingData& snapshot)
{
  const auto& pin_names = geometry.strings.at("pin_names");
  const auto& start_points = std::get<std::vector<int32_t>>(table.columns.at("start_points").data);
  auto& timing_diagnostics = table.strings.at("timing_diagnostics");
  auto& launches = *table.tables.emplace("hold_launch_columns", std::make_shared<PlaceTable>()).first->second;
  auto& contexts = *table.tables.emplace("hold_context_columns", std::make_shared<PlaceTable>()).first->second;
  auto& backend_endpoint_min_fSlew = table.column<float>("backend_endpoint_min_fSlew");
  auto& backend_endpoint_min_rSlew = table.column<float>("backend_endpoint_min_rSlew");
  auto& endpoints_min_reason = table.column<int32_t>("endpoints_min_reason", {2});
  auto& endpoints_min_valid = table.column<int32_t>("endpoints_min_valid", {2});
  auto& endpoints_timing_check_min_reason = table.column<int32_t>("endpoints_timing_check_min_reason", {2});
  auto& endpoints_timing_check_min_valid = table.column<int32_t>("endpoints_timing_check_min_valid", {2});
  auto& min_infdelays = table.column<float>("min_infdelays");
  auto& min_inftrans = table.column<float>("min_inftrans");
  auto& min_inrdelays = table.column<float>("min_inrdelays");
  auto& min_inrtrans = table.column<float>("min_inrtrans");
  auto& min_outcaps_fall = table.column<double>("min_outcaps_fall");
  auto& min_outcaps_rise = table.column<double>("min_outcaps_rise");
  auto& startpoints_min_valid = table.column<int32_t>("startpoints_min_valid", {2});
  // Hold has an independent payload contract.  Sparse setup export may use
  // TimingData schema v3, but that must not silently change the min consumer
  // schema version.
  table.scalars["hold_schema_version"] = int32_t{2};
  std::unordered_map<std::string, int32_t> pin_ids;
  std::unordered_map<std::string, const ista::TimingPinData*> timing_pins;
  std::unordered_set<std::string> nets_with_instance_pins;
  for (std::size_t i = 0; i < static_cast<std::size_t>(pin_names.size()); ++i)
    pin_ids.emplace(pin_names[i], static_cast<int32_t>(i));
  for (const auto& pin : snapshot.pins) {
    timing_pins.emplace(pin.name, &pin);
    if (!pin.is_port && !pin.net_name.empty())
      nets_with_instance_pins.insert(pin.net_name);
  }
  for (const auto& name : snapshot.end_points) {
    if (!pin_ids.contains(name) || !timing_pins.contains(name))
      continue;
    const auto& pin = *timing_pins.at(name);
    appendQualification(endpoints_min_valid, endpoints_min_reason, pin.min_qualification);
    backend_endpoint_min_rSlew.push_back(pin.min_rise_slew_ps);
    backend_endpoint_min_fSlew.push_back(pin.min_fall_slew_ps);
    min_outcaps_rise.push_back(pin.min_output_rise_load_pf);
    min_outcaps_fall.push_back(pin.min_output_fall_load_pf);
  }
  for (const auto& arc : snapshot.timing_check_arcs)
    appendQualification(endpoints_timing_check_min_valid, endpoints_timing_check_min_reason, arc.min_qualification);
  for (const auto& id : start_points) {
    const auto name = pin_names.at(id);
    const auto pin = timing_pins.find(name);
    if (pin == timing_pins.end())
      continue;
    min_inrdelays.push_back(pin->second->min_rise_aat_ps);
    min_infdelays.push_back(pin->second->min_fall_aat_ps);
    min_inrtrans.push_back(pin->second->min_rise_slew_ps);
    min_inftrans.push_back(pin->second->min_fall_slew_ps);
    appendTimingRow(startpoints_min_valid, pin->second->min_path_valid[0], pin->second->min_path_valid[1]);
  }

  std::unordered_map<std::string, std::string> clock_outputs;
  for (const auto& arc : snapshot.graph_arcs) {
    if (!arc.is_clock_arc || arc.library_arc_id < 0 || !pin_ids.contains(arc.sink_pin))
      continue;
    const auto sink = timing_pins.find(arc.sink_pin);
    if (sink == timing_pins.end())
      continue;
    const auto current = clock_outputs.find(arc.source_pin);
    if (current == clock_outputs.end()) {
      clock_outputs.emplace(arc.source_pin, arc.sink_pin);
      continue;
    }
    const auto current_pin = timing_pins.find(current->second);
    if ((current_pin == timing_pins.end() || current_pin->second->net_name.empty()) && !sink->second->net_name.empty())
      current->second = arc.sink_pin;
  }
  auto pinId = [&](const std::string& name) {
    const auto it = pin_ids.find(name);
    return it == pin_ids.end() ? -1 : it->second;
  };
  for (const auto& seed : snapshot.min_launches) {
    const auto start = timing_pins.find(seed.start_point);
    if (pinId(seed.start_point) < 0 && start != timing_pins.end()
        && (start->second->net_name.empty() || (start->second->is_port && !nets_with_instance_pins.contains(start->second->net_name)))) {
      timing_diagnostics.push_back("unused min launch outside placement graph: " + seed.start_point);
      continue;
    }

    launches.column<int32_t>("start_pin").push_back(pinId(seed.start_point));
    launches.column<int32_t>("launch_pin").push_back(pinId(seed.launch_pin));
    launches.strings["launch_clock"].push_back(seed.launch_clock);
    launches.strings["path_tag"].push_back(seed.path_tag);
    launches.column<int32_t>("source_type").push_back(seed.source_type);
    launches.column<int32_t>("data_transition").push_back(seed.data_transition);
    launches.column<int32_t>("launch_transition").push_back(seed.launch_transition);
    launches.column<double>("arrival_ps").push_back(seed.arrival_ps);
    launches.column<double>("slew_ps").push_back(seed.slew_ps);
    launches.column<double>("launch_time_ps").push_back(seed.launch_time_ps);
    launches.column<double>("launch_slew_ps").push_back(seed.launch_slew_ps);
  }
  std::size_t omitted_contexts = 0;
  for (const auto& state : snapshot.min_contexts) {
    std::string start = state.start_point;
    if (clock_outputs.contains(start))
      start = clock_outputs.at(start);
    const int32_t start_id = pinId(start);
    const int32_t endpoint_id = pinId(state.end_point);
    if (endpoint_id < 0 || start_id < 0) {
      if (omitted_contexts < 100) {
        timing_diagnostics.push_back("min timing context omitted: start=" + start + " (id=" + std::to_string(start_id)
                                     + "), endpoint=" + state.end_point + " (id=" + std::to_string(endpoint_id) + "), source_type="
                                     + std::to_string(state.source_type) + ", check_type=" + std::to_string(state.check_type));
      }
      ++omitted_contexts;
      continue;
    }

    contexts.column<int32_t>("start_pin").push_back(start_id);
    contexts.column<int32_t>("native_start_pin").push_back(pinId(state.start_point));
    contexts.column<int32_t>("launch_pin").push_back(pinId(state.launch_pin));
    contexts.column<int32_t>("endpoint_pin").push_back(endpoint_id);
    contexts.column<int32_t>("capture_pin").push_back(pinId(state.capture_pin));
    contexts.strings["launch_clock"].push_back(state.launch_clock);
    contexts.strings["capture_clock"].push_back(state.capture_clock);
    contexts.strings["path_tag"].push_back(state.path_tag);
    contexts.column<int32_t>("source_type").push_back(state.source_type);
    contexts.column<int32_t>("check_type").push_back(state.check_type);
    contexts.column<int32_t>("data_transition").push_back(state.data_transition);
    contexts.column<int32_t>("launch_transition").push_back(state.launch_transition);
    contexts.column<int32_t>("capture_transition").push_back(state.capture_transition);
    contexts.column<int32_t>("capture_pin_transition").push_back(state.capture_pin_transition);
    contexts.column<int32_t>("capture_edge_index").push_back(state.capture_edge_index);
    contexts.column<int32_t>("selected_check_arc_idx").push_back(state.selected_check_arc_idx);
    contexts.column<double>("arrival_ps").push_back(state.arrival_ps);
    contexts.column<double>("required_ps").push_back(state.required_ps);
    contexts.column<double>("normal_required_ps").push_back(state.normal_required_ps);
    contexts.column<double>("data_slew_ps").push_back(state.data_slew_ps);
    contexts.column<double>("launch_time_ps").push_back(state.launch_time_ps);
    contexts.column<double>("launch_clock_arrival_ps").push_back(state.launch_clock_arrival_ps);
    contexts.column<double>("launch_clock_slew_ps").push_back(state.launch_clock_slew_ps);
    contexts.column<double>("capture_edge_ps").push_back(state.capture_edge_ps);
    contexts.column<double>("capture_arrival_ps").push_back(state.capture_arrival_ps);
    contexts.column<double>("capture_slew_ps").push_back(state.capture_slew_ps);
    contexts.column<double>("check_time_ps").push_back(state.check_time_ps);
    contexts.column<double>("uncertainty_ps").push_back(state.uncertainty_ps);
    contexts.column<double>("cppr_ps").push_back(state.cppr_ps);
  }
  if (omitted_contexts != 0)
    timing_diagnostics.push_back("min timing contexts omitted total: " + std::to_string(omitted_contexts));
}

}  // namespace eccdb
