// SPDX-License-Identifier: MulanPSL-2.0
#include "PlaceDBTiming.h"

#include <unordered_map>
#include <unordered_set>

#include "TimingData.hpp"

namespace python_interface {
namespace {

constexpr int kHoldSchemaVersion = 2;

TimingQualification toQualification(const ista::TimingMinQualification& value)
{
  return {value.valid, {static_cast<int32_t>(value.reason[0]), static_cast<int32_t>(value.reason[1])}};
}

}  // namespace

void PlaceDBTiming::init_min_timing(const ista::TimingData& snapshot, const PlaceDB& geometry)
{
  const auto& pin_names = geometry.pin_names;
  // Hold has an independent payload contract.  Sparse setup export may use
  // TimingData schema v3, but that must not silently change the min consumer
  // schema version.
  hold_schema_version = kHoldSchemaVersion;
  std::unordered_map<std::string, int32_t> pin_ids;
  std::unordered_map<std::string, const ista::TimingPinData*> timing_pins;
  std::unordered_set<std::string> nets_with_instance_pins;
  for (std::size_t i = 0; i < pin_names.size(); ++i)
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
    endpoints_min.push_back(toQualification(pin.min_qualification));
    backend_endpoint_min_rSlew.push_back(pin.min_rise_slew_ps);
    backend_endpoint_min_fSlew.push_back(pin.min_fall_slew_ps);
    min_outcaps_rise.push_back(pin.min_output_rise_load_pf);
    min_outcaps_fall.push_back(pin.min_output_fall_load_pf);
  }
  for (const auto& arc : snapshot.timing_check_arcs)
    endpoints_timing_check_min.push_back(toQualification(arc.min_qualification));
  for (const auto id : start_points) {
    const auto& name = pin_names[static_cast<std::size_t>(id)];
    const auto pin = timing_pins.find(name);
    if (pin == timing_pins.end())
      continue;
    min_inrdelays.push_back(pin->second->min_rise_aat_ps);
    min_infdelays.push_back(pin->second->min_fall_aat_ps);
    min_inrtrans.push_back(pin->second->min_rise_slew_ps);
    min_inftrans.push_back(pin->second->min_fall_slew_ps);
    startpoints_min_valid.push_back(pin->second->min_path_valid);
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
        && (start->second->net_name.empty()
            || (start->second->is_port && !nets_with_instance_pins.contains(start->second->net_name)))) {
      timing_diagnostics.push_back("unused min launch outside placement graph: " + seed.start_point);
      continue;
    }
    hold_launches.push_back({pinId(seed.start_point), pinId(seed.launch_pin), seed.launch_clock, seed.path_tag, seed.source_type,
                             seed.data_transition, seed.launch_transition, seed.arrival_ps, seed.slew_ps, seed.launch_time_ps,
                             seed.launch_slew_ps});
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
                                  + "), endpoint=" + state.end_point + " (id=" + std::to_string(endpoint_id)
                                  + "), source_type=" + std::to_string(state.source_type)
                                  + ", check_type=" + std::to_string(state.check_type));
      }
      ++omitted_contexts;
      continue;
    }
    hold_contexts.push_back({start_id,
                             pinId(state.start_point),
                             pinId(state.launch_pin),
                             endpoint_id,
                             pinId(state.capture_pin),
                             state.launch_clock,
                             state.capture_clock,
                             state.path_tag,
                             state.source_type,
                             state.check_type,
                             state.data_transition,
                             state.launch_transition,
                             state.capture_transition,
                             state.capture_pin_transition,
                             state.capture_edge_index,
                             state.selected_check_arc_idx,
                             state.arrival_ps,
                             state.required_ps,
                             state.normal_required_ps,
                             state.data_slew_ps,
                             state.launch_time_ps,
                             state.launch_clock_arrival_ps,
                             state.launch_clock_slew_ps,
                             state.capture_edge_ps,
                             state.capture_arrival_ps,
                             state.capture_slew_ps,
                             state.check_time_ps,
                             state.uncertainty_ps,
                             state.cppr_ps});
  }
  if (omitted_contexts != 0)
    timing_diagnostics.push_back("min timing contexts omitted total: " + std::to_string(omitted_contexts));
}

}  // namespace python_interface
