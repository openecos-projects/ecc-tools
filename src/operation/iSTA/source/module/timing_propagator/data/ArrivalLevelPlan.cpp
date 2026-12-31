// SPDX-License-Identifier: MulanPSL-2.0
#include "ArrivalLevelPlan.hpp"

#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "graph/TimingStateQuery.hpp"

namespace ista::detail {
ArrivalLevelPlan::ArrivalLevelPlan(Database& database, Purpose purpose)
{
  auto& graph = database.graph();
  const auto count = graph.vertices().size();
  if (graph.vertexOrder().size() != count || !count || (purpose == Purpose::kArrival && count < 256))
    return;
  std::unordered_set<std::string_view> multi_driver_parasitic_nets;
  if (purpose == Purpose::kSlew)
    for (const auto& [name, parasitic] : database.parasitics().nets()) {
      const auto logical = database.network().nets().find(name);
      // Multi-driver RC nets keep sink-owned net evaluation (never exclusive
      // driver fanout) so shard locks serialize per-net RC re-rooting while
      // all single-driver nets stay fully parallel.
      if (logical != database.network().nets().end() && logical->second.get_driver_pin_list().size() > 1)
        multi_driver_parasitic_nets.insert(logical->first);
    }
  TimingStateQuery query(database);
  std::vector<int32_t> levels(count, 0);
  std::vector<std::size_t> order_pos(count, count);
  std::vector<std::uint8_t> visited(count, 0), enabled(graph.arcs().size(), 0);
  struct DynamicLatchDep
  {
    int32_t source = -1;
    int32_t sink = -1;
    std::string enable_pin;
  };
  std::vector<DynamicLatchDep> dynamic_latches;
  _offsets.resize(count + 1, 0);
  std::size_t position = 0;
  for (const auto vertex : graph.vertexOrder()) {
    if (vertex < 0 || static_cast<std::size_t>(vertex) >= count || visited[vertex])
      return;
    visited[vertex] = 1;
    order_pos[vertex] = position++;
    for (const auto index : graph.vertices()[vertex].get_outgoing_arc_list()) {
      if (index >= graph.arcs().size())
        return;
      auto& arc = graph.arcs()[index];
      if (query.isDisableArc(arc))
        continue;
      // These queries may use legacy mutable lookup APIs: prepare serially.
      const bool stop = purpose == Purpose::kArrival ? query.shouldStopDataPropagation(arc)
          : arc.get_type() == ArcType::kNet && query.isSequentialClockPin(arc.get_sink_pin(database.strings()))
              && graph.sinkPoint(arc).get_is_clock_point();
      if (stop)
        continue;
      std::string latch_enable_pin;
      if (const auto id = arc.libertyArcId(database.strings()); purpose == Purpose::kArrival && arc.get_type() == ArcType::kCell && id) {
        const auto* cell = database.liberty().findCellArcView(*id);
        if (cell && cell->get_is_latch_data_arc()) {
          const auto inst_it = database.network().instances().find(arc.get_owner_name(database.strings()));
          if (inst_it != database.network().instances().end()) {
            const auto& enable_pin = inst_it->second.get_clock_pin_name();
            const auto enable = graph.simValues().value(enable_pin);
            // Latch launch resolution reads enable-pin register path states.
            // Record an explicit precedence edge so parallel levels remain
            // race-free and bit-exact with serial traversal.
            if (enable != TimingCaseValue::kZero && enable != TimingCaseValue::kOne)
              latch_enable_pin = enable_pin;
          }
        }
      }
      const auto sink = arc.get_sink_vertex_idx();
      if (sink < 0 || static_cast<std::size_t>(sink) >= count || visited[sink] || arc.get_source_vertex_idx() != vertex
          || &graph.sourcePoint(arc) != &graph.vertices()[vertex].get_timing_point()
          || &graph.sinkPoint(arc) != &graph.vertices()[sink].get_timing_point() || enabled[index])
        return;
      enabled[index] = 1;
      ++_offsets[sink + 1];
      levels[sink] = std::max(levels[sink], levels[vertex] + 1);
      if (!latch_enable_pin.empty())
        dynamic_latches.push_back(DynamicLatchDep{vertex, sink, std::move(latch_enable_pin)});
    }
  }
  if (!dynamic_latches.empty()) {
    std::unordered_map<const TimingPoint*, int32_t> point_to_vertex;
    point_to_vertex.reserve(count);
    for (std::size_t v = 0; v < count; ++v)
      point_to_vertex.emplace(&graph.vertices()[v].get_timing_point(), static_cast<int32_t>(v));
    std::unordered_map<int32_t, std::vector<int32_t>> extra_out;
    for (const auto& dep : dynamic_latches) {
      const auto point_it = graph.points().find(dep.enable_pin);
      if (point_it == graph.points().end())
        continue;
      const auto v_it = point_to_vertex.find(&point_it->second);
      if (v_it == point_to_vertex.end())
        continue;
      const int32_t enable_v = v_it->second;
      if (enable_v == dep.sink)
        return;
      if (enable_v == dep.source)
        continue;
      if (order_pos[enable_v] < order_pos[dep.source]) {
        extra_out[enable_v].push_back(dep.sink);
      } else {
        // In serial traversal, dep.source runs before enable_v is visited/pruned.
        // If enable_v receives no enabled data arcs, its register launch states
        // are purely pre-seeded and pruning preserves the seeded launch predicate;
        // enforce strict ordering in vertexOrder() direction to avoid any race.
        if (_offsets[enable_v + 1] != 0)
          return;
        if (order_pos[enable_v] < order_pos[dep.sink]) {
          for (const auto& [mode, sources] : point_it->second.get_path_state_map()) {
            const auto reg = sources.find(PathSourceType::kRegister);
            if (reg == sources.end())
              continue;
            for (const auto& [edge, states] : reg->second)
              for (const auto& [tag, state] : states)
                if (!state.get_predecessor().empty())
                  return;
          }
          extra_out[enable_v].push_back(dep.sink);
        } else {
          extra_out[dep.sink].push_back(enable_v);
        }
      }
    }
    if (!extra_out.empty()) {
      levels.assign(count, 0);
      for (const auto vertex : graph.vertexOrder()) {
        for (const auto index : graph.vertices()[vertex].get_outgoing_arc_list()) {
          if (enabled[index]) {
            const auto sink = graph.arcs()[index].get_sink_vertex_idx();
            levels[sink] = std::max(levels[sink], levels[vertex] + 1);
          }
        }
        if (const auto it = extra_out.find(vertex); it != extra_out.end())
          for (const auto to : it->second)
            levels[to] = std::max(levels[to], levels[vertex] + 1);
      }
    }
  }
  _levels.resize(static_cast<std::size_t>(*std::max_element(levels.begin(), levels.end())) + 2, 0);
  for (const auto level : levels)
    ++_levels[level + 1];
  for (std::size_t index = 1; index < _levels.size(); ++index) {
    _widest = std::max(_widest, _levels[index]);
    _levels[index] += _levels[index - 1];
  }
  if (purpose == Purpose::kArrival && _widest < 256)
    return;
  for (std::size_t index = 1; index <= count; ++index)
    _offsets[index] += _offsets[index - 1];
  _incoming.resize(_offsets.back());
  auto cursor = _offsets;
  for (const auto vertex : graph.vertexOrder())
    for (const auto index : graph.vertices()[vertex].get_outgoing_arc_list())
      if (enabled[index])
        _incoming[cursor[graph.arcs()[index].get_sink_vertex_idx()]++] = index;
  if (purpose == Purpose::kSlew) {
    // A net may be evaluated at its source only when each active load has
    // one writer. The load's own consumers remain in strictly later levels.
    _owns_fanout.resize(count);
    for (const auto vertex : graph.vertexOrder()) {
      bool driver = false, exclusive = true;
      bool has_net_input = false;
      for (const auto index : incoming(vertex)) {
        driver |= graph.arcs()[index].get_type() == ArcType::kCell;
        has_net_input |= graph.arcs()[index].get_type() == ArcType::kNet;
      }
      if (driver && has_net_input)
        return;  // Do not reorder mixed cell/net reductions.
      if (!multi_driver_parasitic_nets.empty()) {
        const auto pin_it = database.network().pins().find(graph.vertices()[vertex].get_pin_name());
        if (pin_it != database.network().pins().end()
            && multi_driver_parasitic_nets.contains(pin_it->second.get_net_name(database.strings())))
          exclusive = false;
      }
      for (const auto index : graph.vertices()[vertex].get_outgoing_arc_list()) {
        auto& arc = graph.arcs()[index];
        if (arc.get_type() != ArcType::kNet)
          continue;
        driver = true;
        if (!multi_driver_parasitic_nets.empty() && multi_driver_parasitic_nets.contains(arc.get_owner_name(database.strings())))
          exclusive = false;
        if (enabled[index] && incoming(arc.get_sink_vertex_idx()).size() != 1)
          exclusive = false;
      }
      _owns_fanout[vertex] = driver && exclusive;
    }
  }
  cursor = _levels;
  _vertices.resize(count);
  for (const auto vertex : graph.vertexOrder())
    _vertices[cursor[levels[vertex]]++] = vertex;
  _valid = true;
}
}  // namespace ista::detail
