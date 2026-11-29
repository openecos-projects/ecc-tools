// SPDX-License-Identifier: MulanPSL-2.0
#include <algorithm>
#include <cmath>
#include <json.hpp>
#include <numeric>
#include <stdexcept>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

#include "Sha256.h"
#include "TimingColumns.h"
#include "TimingData.hpp"

namespace eccdb {
namespace {

using ColumnRefs = std::map<std::string, const PlaceColumn*>;

ColumnRefs columns(const PlaceTable& table)
{
  ColumnRefs result;
  for (const auto& [key, value] : table.columns)
    result.emplace(key, &value);
  return result;
}

template <class T>
void putColumn(PlaceTable& table, const std::string& key, std::vector<T> values, std::vector<std::size_t> dimensions = {})
{
  table.columns.emplace(key, PlaceColumn{std::move(values), std::move(dimensions)});
}

const auto& intColumn(const PlaceTable& table, const std::string& name)
{
  return std::get<std::vector<int32_t>>(table.columns.at(name).data);
}

// Sparse v3 signs the sorted JSON metadata followed by each named ndarray's
// dtype, shape and bytes. Match the established Python serialization exactly.
std::string digest(const ColumnRefs& arrays, const nlohmann::json& metadata)
{
  Sha256 hash;
  auto json = [&](auto&& self, const nlohmann::json& value) -> void {
    if (value.is_object() || value.is_array()) {
      hash.update(value.is_object() ? "{" : "[");
      for (auto it = value.begin(); it != value.end(); ++it) {
        if (it != value.begin())
          hash.update(", ");
        if (value.is_object()) {
          hash.update(nlohmann::json(it.key()).dump(-1, ' ', true));
          hash.update(": ");
        }
        self(self, it.value());
      }
      hash.update(value.is_object() ? "}" : "]");
    } else {
      hash.update(value.dump(-1, ' ', true));
    }
  };
  json(json, metadata);
  for (const auto& [name, column] : arrays) {
    hash.update(name);
    std::visit(
        [&](const auto& values) {
          using T = typename std::decay_t<decltype(values)>::value_type;
          constexpr auto dtype = std::is_same_v<T, int64_t> ? "int64" : std::is_same_v<T, uint8_t> ? "uint8" : "float64";
          hash.update(dtype);
          if (column->dimensions.empty())
            hash.update("(" + std::to_string(values.size()) + ",)");
          else {
            const auto width = column->dimensions.front();
            hash.update("(" + std::to_string(values.size() / width) + ", " + std::to_string(width) + ")");
          }
          hash.update(std::as_bytes(std::span(values)));
        },
        column->data);
  }
  return hash.finish();
}

}  // namespace

void buildSparseColumns(PlaceTable& table, const PlaceTable& geometry, const ista::TimingData& snapshot)
{
  const auto& pin_names = geometry.strings.at("pin_names");
  const auto& clock_net_names = table.strings.at("clock_net_names");
  const auto& flat_inst_arcs_by_level = intColumn(table, "flat_inst_arcs_by_level");
  const auto& flat_inst_arcs_by_level_start = intColumn(table, "flat_inst_arcs_by_level_start");
  const auto& clock_pins = intColumn(table, "clock_pins");
  if (!snapshot.sparse.enabled && !snapshot.sparse_min.enabled)
    return;
  std::unordered_map<std::string, int64_t> pins;
  pins.reserve(pin_names.size());
  for (std::size_t index = 0; index < pin_names.size(); ++index)
    pins.emplace(pin_names[index], index);
  std::unordered_map<std::string_view, std::string_view> pin_net_names;
  pin_net_names.reserve(snapshot.pins.size());
  for (const auto& pin : snapshot.pins)
    pin_net_names.emplace(pin.name, pin.net_name);
  std::unordered_set<std::string> clock_net_name_set;
  for (std::size_t index = 0; index < clock_net_names.size(); ++index)
    clock_net_name_set.insert(clock_net_names[index]);
  for (const std::string& clock_pin : snapshot.clock_pins) {
    const auto it = pin_net_names.find(clock_pin);
    if (it != pin_net_names.end() && !it->second.empty())
      clock_net_name_set.emplace(it->second);
  }
  // Snapshot graph IDs and runtime level-order cell IDs are different domains.
  using ArcKey = std::tuple<int64_t, int64_t, int64_t, int64_t, int64_t>;
  std::map<ArcKey, int64_t> cells;
  const std::size_t clock_arc_count = flat_inst_arcs_by_level_start.size() > 1 ? flat_inst_arcs_by_level_start[1] : 0;
  for (std::size_t index = 0; index < (flat_inst_arcs_by_level.size() / 8); ++index) {
    const auto* row = flat_inst_arcs_by_level.data() + index * 8;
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
  for (auto [source_view, name] : {std::pair{&snapshot.sparse, "timing_sparse"}, std::pair{&snapshot.sparse_min, "timing_min_sparse"}}) {
    const auto& view = *source_view;
    if (!view.enabled)
      continue;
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
    std::vector<int64_t> remap(view.states.size(), -1), offsets(pin_names.size() + 1, 0), state_pin, domain, tag, launch_tag, source_type,
        role, level, slew_group;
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
      const auto net_it = pin_net_names.find(net_arc.source_pin);
      if (net_it != pin_net_names.end() && clock_net_name_set.contains(std::string(net_it->second))) {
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
    std::vector<int64_t> check_index;
    std::vector<double> check_values;
    std::vector<int64_t> model_check_values;
    for (const auto& row : view.checks) {
      if (remap.at(row.state) < 0)
        throw std::runtime_error("sparse constrained endpoint missing from placement: " + view.states[row.state].pin);
      check_index.insert(check_index.end(), {remap.at(row.state), row.capture_domain, row.endpoint_arc, row.transition, row.constraint,
                                             static_cast<int64_t>(row.kind), row.valid});
      check_values.insert(check_values.end(), {row.intercept_ps, row.check_coefficient, row.clock_slew_ps, row.reference_required_ps});
      // The structural and model-only paths can produce sub-femtosecond
      // roundoff in the affine intercept. Sign model coefficients at 1e-9 ps
      // resolution so that this numerical noise does not change model identity.
      model_check_values.insert(model_check_values.end(), {static_cast<int64_t>(std::llround(row.intercept_ps * 1e9)),
                                                           static_cast<int64_t>(std::llround(row.check_coefficient * 1e9)),
                                                           static_cast<int64_t>(std::llround(row.clock_slew_ps * 1e9))});
    }
    auto payload = std::make_shared<PlaceTable>();
    auto arrays = std::make_shared<PlaceTable>();
    std::vector<double> pin_cap(pin_names.size() * 2, 0);
    for (std::size_t index = 0; index < snapshot.pins.size(); ++index) {
      const auto pin = pins.find(snapshot.pins[index].name);
      if (pin == pins.end())
        continue;
      const auto& values = view.reference_pin_cap.at(index);
      pin_cap[pin->second * 2] = values[0];
      pin_cap[pin->second * 2 + 1] = values[1];
    }
    putColumn(*arrays, "pin_reference_cap", std::move(pin_cap), {2});
    putColumn(*arrays, "pin_state_start", std::move(offsets));
    putColumn(*arrays, "state_pin", std::move(state_pin));
    putColumn(*arrays, "state_domain", std::move(domain));
    putColumn(*arrays, "state_tag", std::move(tag));
    putColumn(*arrays, "state_launch_tag", std::move(launch_tag));
    putColumn(*arrays, "state_source_type", std::move(source_type));
    putColumn(*arrays, "state_role", std::move(role));
    putColumn(*arrays, "state_level", std::move(level));
    putColumn(*arrays, "state_slew_group", std::move(slew_group));
    putColumn(*arrays, "state_valid", std::move(valid), {2});
    putColumn(*arrays, "state_seed", std::move(seed), {2});
    putColumn(*arrays, "state_reference", std::move(reference), {4});
    putColumn(*arrays, "cell_edges", std::move(cell_edges), {3});
    putColumn(*arrays, "slew_only_cell_edges", std::move(slew_edges), {3});
    putColumn(*arrays, "net_edges", std::move(net_edges), {3});
    putColumn(*arrays, "cell_transition_mask", std::move(cell_masks));
    putColumn(*arrays, "slew_only_cell_transition_mask", std::move(slew_masks));
    putColumn(*arrays, "net_transition_mask", std::move(net_masks));
    putColumn(*arrays, "net_threshold_adjustments", std::move(net_adjustments), {4});
    putColumn(*arrays, "check_index", std::move(check_index), {7});
    putColumn(*arrays, "check_values", std::move(check_values), {4});
    std::vector<int64_t> context_state;
    if (view.early) {
      using ContextKey = std::tuple<int64_t, std::string, std::string, int64_t>;
      std::map<ContextKey, int64_t> state_ids;
      for (const auto old_id : order) {
        const auto& state = view.states[old_id];
        if (state.role == 0)
          state_ids.emplace(ContextKey{pins.at(state.pin), view.domains.at(state.domain), view.tags.at(state.tag), state.source_type},
                            remap.at(old_id));
      }
      const auto& contexts = *table.tables.at("hold_context_columns");
      if (contexts.columns.contains("endpoint_pin")) {
        const auto& endpoints = intColumn(contexts, "endpoint_pin");
        const auto& source_types = intColumn(contexts, "source_type");
        const auto& clocks = contexts.strings.at("launch_clock");
        const auto& tags = contexts.strings.at("path_tag");
        for (std::size_t index = 0; index < endpoints.size(); ++index) {
          const ContextKey key{endpoints[index], clocks[index], "L\x1f" + tags[index], source_types[index]};
          const auto state = state_ids.find(key);
          if (state == state_ids.end())
            throw std::runtime_error("min context has no canonical sparse arrival state");
          context_state.push_back(state->second);
        }
      }
    }
    putColumn(*arrays, "context_state", std::move(context_state));
    nlohmann::json metadata;
    metadata["format_version"] = 3;
    metadata["analysis"] = view.early ? "min" : "max";
    metadata["excluded_unconnected_states"] = view.states.size() - order.size();
    metadata["domains"] = view.domains;
    metadata["tags"] = view.tags;
    metadata["launch_tags"] = view.launch_tags;
    metadata["unsupported"] = view.unsupported;
    metadata["sequential_instances"] = view.sequential_instances;
    metadata["clock_reached_pins"] = view.clock_reached_pins;
    metadata["clock_reached_sequential_pins"] = view.clock_reached_sequential_pins;
    metadata["clock_pin_sample"] = view.clock_pin_sample;
    metadata["capabilities"] = std::vector<std::string>{view.early ? "sparse_min_v1" : "sparse_max_v1", "native_required_affine_v1",
                                                        "native_transition_mask_v1"};
    payload->tables["arrays"] = arrays;
    payload->scalars["metadata_json"] = metadata.dump();
    payload->scalars["semantic_digest"] = digest(columns(*arrays), metadata);
    auto model = columns(*arrays);
    model.erase("state_reference");
    const PlaceColumn model_checks{std::move(model_check_values), {3}};
    model["check_values"] = &model_checks;
    payload->scalars["model_digest"] = digest(model, metadata);
    ColumnRefs state;
    for (const char* key : {"pin_state_start", "state_pin", "state_domain", "state_tag", "state_launch_tag", "state_source_type",
                            "state_role", "state_slew_group", "state_valid"})
      state.emplace(key, &arrays->columns.at(key));
    nlohmann::json state_metadata;
    for (const char* key : {"domains", "tags", "launch_tags"})
      state_metadata[key] = metadata[key];
    payload->scalars["state_key_digest"] = digest(state, state_metadata);
    table.tables.emplace(name, std::move(payload));
  }
}

}  // namespace eccdb
