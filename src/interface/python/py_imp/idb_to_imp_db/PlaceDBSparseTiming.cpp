// SPDX-License-Identifier: MulanPSL-2.0
#include <algorithm>
#include <cmath>
#include <map>
#include <numeric>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

#include "PlaceDBTiming.h"
#include "TimingData.hpp"
#include "utility/logger/Logger.hpp"

namespace python_interface {
namespace {
template <typename T>
SparseTimingArray array(std::vector<T> values, int columns = 0)
{
  return {std::move(values), columns};
}

}  // namespace

const SparseTimingArray& SparseTimingExport::array(const std::string& name) const
{
  for (const auto& [key, value] : arrays) {
    if (key == name)
      return value;
  }
  throw std::out_of_range("sparse timing array not exported: " + name);
}

void PlaceDBTiming::init_sparse_timing(const ista::TimingData& snapshot, const PlaceDB& geometry)
{
  const auto& pin_names = geometry.pin_names;
  if (!snapshot.sparse.enabled && !snapshot.sparse_min.enabled)
    return;
  std::unordered_map<std::string, int64_t> pins;
  pins.reserve(pin_names.size());
  for (std::size_t index = 0; index < pin_names.size(); ++index)
    pins.emplace(pin_names[index], index);
  std::unordered_map<std::string_view, const ista::TimingPinData*> timing_pins;
  timing_pins.reserve(snapshot.pins.size());
  std::unordered_map<std::string_view, std::size_t> net_instance_pin_counts;
  std::unordered_map<std::string_view, std::size_t> net_port_pin_counts;
  for (const auto& pin : snapshot.pins) {
    timing_pins.emplace(pin.name, &pin);
    if (!pin.net_name.empty()) {
      if (pin.is_port) {
        ++net_port_pin_counts[pin.net_name];
      } else {
        ++net_instance_pin_counts[pin.net_name];
      }
    }
  }
  std::unordered_set<std::string> clock_net_name_set(geometry.clock_net_names.begin(), geometry.clock_net_names.end());
  clock_net_name_set.insert(extra_clock_net_names.begin(), extra_clock_net_names.end());
  for (const std::string& clock_pin : snapshot.clock_pins) {
    const auto it = timing_pins.find(clock_pin);
    if (it != timing_pins.end() && !it->second->net_name.empty())
      clock_net_name_set.emplace(it->second->net_name);
  }
  // Snapshot graph IDs and runtime level-order cell IDs are different domains.
  using ArcKey = std::tuple<int64_t, int64_t, int64_t, int64_t, int64_t>;
  std::map<ArcKey, int64_t> cells;
  const std::size_t clock_arc_count = flat_inst_arcs_by_level_start.size() > 1 ? static_cast<std::size_t>(flat_inst_arcs_by_level_start[1]) : 0;
  for (std::size_t index = 0; index < flat_inst_arcs_by_level.size(); ++index) {
    const auto& row = flat_inst_arcs_by_level[index];
    int64_t source = row[0];
    if (index < clock_arc_count) {
      if (source < 0 || static_cast<std::size_t>(source) >= clock_pins.size())
        throw std::runtime_error("sparse clock arc has invalid clock-pin index");
      source = clock_pins[source];
    }
    const ArcKey key{source, row[1], row[6], row[4], row[5]};
    if (!cells.emplace(key, index).second)
      throw std::runtime_error("duplicate sparse base cell arc");
  }
  for (auto [source_view, output] : {std::pair{&snapshot.sparse, &timing_sparse}, std::pair{&snapshot.sparse_min, &timing_min_sparse}}) {
    const auto& view = *source_view;
    auto& timing_sparse = *output;
    if (!view.enabled)
      continue;
    timing_sparse.present = true;
    auto& arrays = timing_sparse.arrays;
    std::vector<int64_t> state_pins(view.states.size(), -1);
    std::vector<int64_t> order;
    order.reserve(view.states.size());
    for (std::size_t index = 0; index < view.states.size(); ++index) {
      const auto pin = pins.find(view.states[index].pin);
      if (pin != pins.end()) {
        state_pins[index] = pin->second;
        order.push_back(index);
      }
    }
    std::sort(order.begin(), order.end(), [&](auto a, auto b) {
      const auto& x = view.states[a];
      const auto& y = view.states[b];
      return std::tuple(state_pins[a], x.domain, x.tag, x.source_type) < std::tuple(state_pins[b], y.domain, y.tag, y.source_type);
    });
    std::vector<int64_t> remap(view.states.size(), -1), offsets(pin_names.size() + 1, 0), state_pin, domain, tag, launch_tag, source_type, role, level, slew_group;
    std::vector<uint8_t> valid, seed;
    std::vector<double> reference;
    for (std::size_t index = 0; index < order.size(); ++index) {
      remap[order[index]] = index;
      const auto& state = view.states[order[index]];
      const auto pin = state_pins[order[index]];
      ++offsets[pin + 1];
      state_pin.push_back(pin);
      domain.push_back(state.domain);
      tag.push_back(state.tag);
      launch_tag.push_back(state.launch_tag);
      source_type.push_back(state.source_type);
      role.push_back(state.role);
      level.push_back(state.level);
      slew_group.push_back(state.slew_group);
      for (auto v : state.valid)
        valid.push_back(v);
      for (auto v : state.seed)
        seed.push_back(v);
      reference.insert(reference.end(), state.reference.begin(), state.reference.end());
    }
    std::partial_sum(offsets.begin(), offsets.end(), offsets.begin());
    std::vector<int64_t> cell_edges, slew_edges, net_edges;
    std::vector<int64_t> cell_masks, slew_masks, net_masks;
    auto remapCells = [&](const auto& edges, auto& output, auto& masks) {
      for (const auto& edge : edges) {
        if (remap.at(edge.sink) < 0)
          continue;  // physical export omits unconnected leaves
        if (remap.at(edge.source) < 0)
          throw std::runtime_error("sparse intermediate pin missing from placement: " + view.states[edge.source].pin);
        const auto& arc = snapshot.graph_arcs.at(edge.base_arc);
        const ArcKey key{pins.at(arc.source_pin), pins.at(arc.sink_pin), arc.library_arc_id, arc.sense, arc.timing_type};
        const auto id = cells.find(key);
        if (id == cells.end())
          throw std::runtime_error("sparse base cell arc missing from runtime");
        output.insert(output.end(), {id->second, remap.at(edge.source), remap.at(edge.sink)});
        masks.push_back(edge.transition_mask);
      }
    };
    remapCells(view.cell_edges, cell_edges, cell_masks);
    remapCells(view.slew_only_cell_edges, slew_edges, slew_masks);
    std::vector<double> net_adjustments;
    for (std::size_t index = 0; index < view.net_edges.size(); ++index) {
      const auto& edge = view.net_edges[index];
      if (remap.at(edge.sink) < 0)
        continue;
      if (remap.at(edge.source) < 0)
        throw std::runtime_error("sparse net driver missing from placement: " + view.states[edge.source].pin);
      const auto& net_arc = snapshot.net_arcs.at(edge.base_arc);
      const auto net_it = timing_pins.find(net_arc.source_pin);
      if (net_it != timing_pins.end() && clock_net_name_set.contains(net_it->second->net_name)) {
        const auto sink_state = static_cast<std::size_t>(remap.at(edge.sink));
        seed[sink_state * 2] = valid[sink_state * 2];
        seed[sink_state * 2 + 1] = valid[sink_state * 2 + 1];
        continue;
      }
      net_edges.insert(net_edges.end(), {pins.at(net_arc.sink_pin), remap.at(edge.source), remap.at(edge.sink)});
      net_masks.push_back(edge.transition_mask);
      const auto& adjustment = view.net_threshold_adjustments.at(index);
      net_adjustments.insert(net_adjustments.end(), adjustment.begin(), adjustment.end());
    }
    std::vector<uint8_t> state_has_incoming_edge(view.states.size(), 0);
    auto markIncomingEdges = [&](const auto& edges) {
      for (const auto& edge : edges) {
        if (edge.sink >= 0 && static_cast<std::size_t>(edge.sink) < state_has_incoming_edge.size())
          state_has_incoming_edge[static_cast<std::size_t>(edge.sink)] = 1;
      }
    };
    markIncomingEdges(view.cell_edges);
    markIncomingEdges(view.slew_only_cell_edges);
    markIncomingEdges(view.net_edges);
    // PlaceDB intentionally omits 0-instance-pin, <=1-IO-pin floating nets from
    // geometry.pin_names. When an unconstrained/floating INOUT or OUTPUT port
    // carries SDC port delays, skip its unreachable port-only check while
    // keeping strict fail-closed enforcement for all connected endpoints.
    auto isFloatingUnconnectedPortCheck = [&](const ista::SparseTimingCheck& row) -> bool {
      if (row.endpoint_arc >= 0 || row.state < 0 || static_cast<std::size_t>(row.state) >= view.states.size())
        return false;
      if (state_has_incoming_edge[static_cast<std::size_t>(row.state)] != 0)
        return false;
      const auto pin_it = timing_pins.find(view.states[row.state].pin);
      if (pin_it == timing_pins.end() || !pin_it->second->is_port)
        return false;
      const std::string_view net_name = pin_it->second->net_name;
      if (net_name.empty())
        return true;
      const auto inst_it = net_instance_pin_counts.find(net_name);
      if (inst_it != net_instance_pin_counts.end() && inst_it->second > 0)
        return false;
      const auto port_it = net_port_pin_counts.find(net_name);
      return port_it == net_port_pin_counts.end() || port_it->second <= 1;
    };
    std::vector<int64_t> check_index;
    std::vector<double> check_values;
    std::vector<int64_t> model_check_values;
    std::size_t excluded_floating_io_checks = 0;
    std::unordered_set<std::string_view> excluded_floating_io_pins;
    std::vector<std::string> excluded_floating_io_samples;
    for (const auto& row : view.checks) {
      if (remap.at(row.state) < 0) {
        if (isFloatingUnconnectedPortCheck(row)) {
          ++excluded_floating_io_checks;
          const std::string& pin_name = view.states[row.state].pin;
          if (excluded_floating_io_pins.insert(pin_name).second && excluded_floating_io_samples.size() < 8)
            excluded_floating_io_samples.push_back(pin_name);
          continue;
        }
        throw std::runtime_error("sparse constrained endpoint missing from placement: " + view.states[row.state].pin);
      }
      check_index.insert(check_index.end(), {remap.at(row.state), row.capture_domain, row.endpoint_arc, row.transition, row.constraint,
                                             static_cast<int64_t>(row.kind), row.valid});
      check_values.insert(check_values.end(), {row.intercept_ps, row.check_coefficient, row.clock_slew_ps, row.reference_required_ps});
      // The structural and model-only paths can produce sub-femtosecond
      // roundoff in the affine intercept. Sign model coefficients at 1e-9 ps
      // resolution so that this numerical noise does not change model identity.
      model_check_values.insert(model_check_values.end(), {
          static_cast<int64_t>(std::llround(row.intercept_ps * 1e9)),
          static_cast<int64_t>(std::llround(row.check_coefficient * 1e9)),
          static_cast<int64_t>(std::llround(row.clock_slew_ps * 1e9))});
    }
    if (excluded_floating_io_checks > 0) {
      std::string sample_list;
      for (std::size_t i = 0; i < excluded_floating_io_samples.size(); ++i) {
        if (i > 0)
          sample_list += ", ";
        sample_list += excluded_floating_io_samples[i];
      }
      if (excluded_floating_io_pins.size() > excluded_floating_io_samples.size())
        sample_list += ", ...";
      const std::string msg = "Excluded " + std::to_string(excluded_floating_io_checks)
                              + " sparse timing check(s) on " + std::to_string(excluded_floating_io_pins.size())
                              + " floating/unconnected primary IO endpoint(s) absent from placement"
                              + (sample_list.empty() ? "" : " (" + sample_list + ")");
      timing_diagnostics.push_back(msg);
      ECCLOG.info(ecc::Loc::current(), msg);
    }
    std::vector<double> pin_cap(pin_names.size() * 2, 0);
    for (std::size_t index = 0; index < snapshot.pins.size(); ++index) {
      const auto pin = pins.find(snapshot.pins[index].name);
      if (pin == pins.end())
        continue;
      const auto& values = view.reference_pin_cap.at(index);
      pin_cap[pin->second * 2] = values[0];
      pin_cap[pin->second * 2 + 1] = values[1];
    }
    arrays.emplace_back("pin_reference_cap", array(pin_cap, 2));
    arrays.emplace_back("pin_state_start", array(offsets));
    arrays.emplace_back("state_pin", array(state_pin));
    arrays.emplace_back("state_domain", array(domain));
    arrays.emplace_back("state_tag", array(tag));
    arrays.emplace_back("state_launch_tag", array(launch_tag));
    arrays.emplace_back("state_source_type", array(source_type));
    arrays.emplace_back("state_role", array(role));
    arrays.emplace_back("state_level", array(level));
    arrays.emplace_back("state_slew_group", array(slew_group));
    arrays.emplace_back("state_valid", array(valid, 2));
    arrays.emplace_back("state_seed", array(seed, 2));
    arrays.emplace_back("state_reference", array(reference, 4));
    arrays.emplace_back("cell_edges", array(cell_edges, 3));
    arrays.emplace_back("slew_only_cell_edges", array(slew_edges, 3));
    arrays.emplace_back("net_edges", array(net_edges, 3));
    arrays.emplace_back("cell_transition_mask", array(cell_masks));
    arrays.emplace_back("slew_only_cell_transition_mask", array(slew_masks));
    arrays.emplace_back("net_transition_mask", array(net_masks));
    arrays.emplace_back("net_threshold_adjustments", array(net_adjustments, 4));
    arrays.emplace_back("check_index", array(check_index, 7));
    arrays.emplace_back("check_values", array(check_values, 4));
    std::vector<int64_t> context_state;
    if (view.early) {
      using ContextKey = std::tuple<int64_t, std::string, std::string, int64_t>;
      std::map<ContextKey, int64_t> state_ids;
      for (const auto old_id : order) {
        const auto& state = view.states[old_id];
        if (state.role == 0)
          state_ids.emplace(ContextKey{pins.at(state.pin), view.domains.at(state.domain), view.tags.at(state.tag), state.source_type}, remap.at(old_id));
      }
      for (const auto& row : hold_contexts) {
        const ContextKey key{row.endpoint_pin, row.launch_clock, "L\x1f" + row.path_tag, row.source_type};
        const auto state = state_ids.find(key);
        if (state == state_ids.end())
          throw std::runtime_error("min context has no canonical sparse arrival state");
        context_state.push_back(state->second);
      }
    }
    arrays.emplace_back("context_state", array(context_state));
    timing_sparse.model_check_values = array(model_check_values, 3);
    timing_sparse.early = view.early;
    timing_sparse.excluded_unconnected_states = view.states.size() - order.size();
    timing_sparse.excluded_unconnected_checks = excluded_floating_io_checks;
    timing_sparse.domains = view.domains;
    timing_sparse.tags = view.tags;
    timing_sparse.launch_tags = view.launch_tags;
    timing_sparse.unsupported = view.unsupported;
    timing_sparse.sequential_instances = view.sequential_instances;
    timing_sparse.clock_reached_pins = view.clock_reached_pins;
    timing_sparse.clock_reached_sequential_pins = view.clock_reached_sequential_pins;
    timing_sparse.clock_pin_sample = view.clock_pin_sample;
  }
}

}  // namespace python_interface
