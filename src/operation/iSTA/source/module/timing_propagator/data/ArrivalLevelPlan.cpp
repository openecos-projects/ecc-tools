// SPDX-License-Identifier: MulanPSL-2.0
#include "ArrivalLevelPlan.hpp"

#include "graph/TimingStateQuery.hpp"

namespace ista::detail {
ArrivalLevelPlan::ArrivalLevelPlan(Database& database, Purpose purpose)
{
  auto& graph = database.graph();
  const auto count = graph.vertices().size();
  if (graph.vertexOrder().size() != count || !count || (purpose == Purpose::kArrival && count < 256))
    return;
  if (purpose == Purpose::kSlew)
    for (const auto& [name, parasitic] : database.parasitics().nets()) {
      const auto logical = database.network().nets().find(name);
      // Re-rooted multi-driver RC models are order-sensitive across drivers;
      // retain the original serial traversal for that uncommon case.
      if (logical != database.network().nets().end() && logical->second.get_driver_pin_list().size() > 1)
        return;
    }
  TimingStateQuery query(database);
  std::vector<int32_t> levels(count, 0);
  std::vector<std::uint8_t> visited(count, 0), enabled(graph.arcs().size(), 0);
  _offsets.resize(count + 1, 0);
  for (const auto vertex : graph.vertexOrder()) {
    if (vertex < 0 || static_cast<std::size_t>(vertex) >= count || visited[vertex])
      return;
    visited[vertex] = 1;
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
      if (const auto id = arc.libertyArcId(database.strings()); purpose == Purpose::kArrival && arc.get_type() == ArcType::kCell && id) {
        const auto* cell = database.liberty().findCellArcView(*id);
        if (cell && cell->get_is_latch_data_arc()) {
          const auto& instance = database.network().instances().at(arc.get_owner_name(database.strings()));
          const auto enable = graph.simValues().value(instance.get_clock_pin_name());
          // main's latch launch policy also observes enable-pin path states.
          // Those are not necessarily this arc's source/ancestor. Preserve
          // serial semantics until that extra dependency has an explicit edge.
          if (enable != TimingCaseValue::kZero && enable != TimingCaseValue::kOne)
            return;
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
      for (const auto index : graph.vertices()[vertex].get_outgoing_arc_list()) {
        auto& arc = graph.arcs()[index];
        if (arc.get_type() != ArcType::kNet)
          continue;
        driver = true;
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
