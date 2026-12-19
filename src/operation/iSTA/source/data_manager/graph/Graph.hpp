// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "graph/Arc.hpp"
#include "common/NameMap.hpp"
#include "graph/SimValues.hpp"
#include "graph/TimingPoint.hpp"
#include "liberty/TimingCheckArc.hpp"

namespace ista {

// A bidirectional physical pin has separate receiving and driving vertices.
class GraphVertex
{
 public:
  GraphVertex() = default;
  ~GraphVertex() = default;
  // getter
  const std::string& get_pin_name() const { return _name.get(0); }
  StringId get_pin_name_id() const { return _name.ids[0]; }
  bool get_is_driver() const { return _is_driver; }
  std::vector<std::size_t>& get_incoming_arc_list() { return _incoming_arc_list; }
  std::vector<std::size_t>& get_outgoing_arc_list() { return _outgoing_arc_list; }
  TimingPoint& get_timing_point() { return *_timing_point; }
  const TimingPoint& get_timing_point() const { return *_timing_point; }
  // setter
  void set_pin_name(StringTable& strings, std::string_view pin_name) { _name.set(strings, 0, pin_name); }
  void set_is_driver(bool is_driver) { _is_driver = is_driver; }
  void set_timing_point(TimingPoint* timing_point) { _timing_point = timing_point; }
  // function

 private:
  IndexedNames<1> _name;
  bool _is_driver = false;
  std::vector<std::size_t> _incoming_arc_list;
  std::vector<std::size_t> _outgoing_arc_list;
  TimingPoint* _timing_point = nullptr;
};

// Owns graph topology, orders and propagated state. Driver and receiver timing
// remain distinct for inout pins; graph construction determines their identity.
class Graph
{
 public:
  Graph() = default;
  explicit Graph(std::shared_ptr<StringTable> strings) : _strings(std::move(strings)) {}
  Graph(const Graph& other)
      : _strings(other._strings),
        _structure_signature(other._structure_signature),
        _sim_values(other._sim_values),
        _vertices(other._vertices),
        _vertex_order(other._vertex_order),
        _driver_points(other._driver_points),
        _arcs(other._arcs),
        _outgoing_arcs(other._outgoing_arcs),
        _incoming_arcs(other._incoming_arcs),
        _startpoints(other._startpoints),
        _endpoints(other._endpoints),
        _clock_gating_checks(other._clock_gating_checks),
        _clock_gating_endpoints(other._clock_gating_endpoints),
        _timing_order(other._timing_order),
        _points(other._points),
        _path_states_pruned(other._path_states_pruned),
        _capture_required_clocks(other._capture_required_clocks),
        _exhaustive_required(other._exhaustive_required)
  {
    // Vertices borrow timing points from this graph, including distinct inout
    // driver points. Copying containers must not retain the source pointers.
    for (auto& vertex : _vertices) {
      const auto& name = vertex.get_pin_name();
      vertex.set_timing_point(vertex.get_is_driver() ? &driverPoint(name) : &_points.at(name));
    }
  }
  Graph& operator=(const Graph& other)
  {
    if (this != &other)
      *this = Graph(other);
    return *this;
  }
  // The maps use standard allocators: moving transfers their nodes, preserving
  // the vertex pointers into those nodes.
  Graph(Graph&&) noexcept = default;
  Graph& operator=(Graph&&) noexcept = default;

  StringTable& strings() { return *_strings; }
  const StringTable& strings() const { return *_strings; }
  void bindStrings(const std::shared_ptr<StringTable>& strings)
  {
    if (_strings != strings && (!_arcs.empty() || !_points.empty() || !_driver_points.empty() || !_incoming_arcs.empty() || !_outgoing_arcs.empty()))
      throw std::logic_error("cannot rebind names of a populated timing graph");
    _strings = strings;
    _points.bindStrings(strings);
    _driver_points.bindStrings(strings);
    _outgoing_arcs.bindStrings(strings);
    _incoming_arcs.bindStrings(strings);
  }
  SimValues& simValues() { return _sim_values; }
  const SimValues& simValues() const { return _sim_values; }
  std::uint64_t structureSignature() const { return _structure_signature; }
  void setStructureSignature(std::uint64_t signature) { _structure_signature = signature; }
  std::vector<GraphVertex>& vertices() { return _vertices; }
  const std::vector<GraphVertex>& vertices() const { return _vertices; }
  std::vector<int32_t>& vertexOrder() { return _vertex_order; }
  const std::vector<int32_t>& vertexOrder() const { return _vertex_order; }
  NameMap<TimingPoint>& driverPoints() { return _driver_points; }
  const NameMap<TimingPoint>& driverPoints() const { return _driver_points; }
  std::vector<Arc>& arcs() { return _arcs; }
  const std::vector<Arc>& arcs() const { return _arcs; }
  NameMap<std::vector<std::size_t>>& outgoingArcs() { return _outgoing_arcs; }
  const NameMap<std::vector<std::size_t>>& outgoingArcs() const { return _outgoing_arcs; }
  NameMap<std::vector<std::size_t>>& incomingArcs() { return _incoming_arcs; }
  const NameMap<std::vector<std::size_t>>& incomingArcs() const { return _incoming_arcs; }
  std::vector<std::string>& startpoints() { return _startpoints; }
  const std::vector<std::string>& startpoints() const { return _startpoints; }
  std::vector<std::string>& endpoints() { return _endpoints; }
  const std::vector<std::string>& endpoints() const { return _endpoints; }
  std::map<std::string, std::vector<TimingCheckArc>>& clockGatingChecks() { return _clock_gating_checks; }
  const std::map<std::string, std::vector<TimingCheckArc>>& clockGatingChecks() const { return _clock_gating_checks; }
  void addClockGatingCheck(TimingCheckArc check)
  {
    const auto& endpoint = check.get_data_port();
    if (std::find(_endpoints.begin(), _endpoints.end(), endpoint) == _endpoints.end()) {
      _endpoints.push_back(endpoint);
      _clock_gating_endpoints.insert(endpoint);
    }
    _clock_gating_checks[endpoint].push_back(std::move(check));
  }
  void clearClockGatingChecks()
  {
    std::erase_if(_endpoints, [&](const auto& endpoint) { return _clock_gating_endpoints.contains(endpoint); });
    _clock_gating_checks.clear();
    _clock_gating_endpoints.clear();
  }
  std::vector<StringId>& timingOrder() { return _timing_order; }
  const std::vector<StringId>& timingOrder() const { return _timing_order; }
  NameMap<TimingPoint>& points() { return _points; }
  const NameMap<TimingPoint>& points() const { return _points; }
  TimingPoint& driverPoint(const std::string& pin_name)
  {
    auto iter = _driver_points.find(pin_name);
    return iter == _driver_points.end() ? _points.at(pin_name) : iter->second;
  }
  TimingPoint& sourcePoint(const Arc& arc) { return arc.get_type() == ArcType::kNet ? driverPoint(arc.get_source_pin(strings())) : _points.at(arc.get_source_pin(strings())); }
  TimingPoint& sinkPoint(const Arc& arc) { return arc.get_type() == ArcType::kCell ? driverPoint(arc.get_sink_pin(strings())) : _points.at(arc.get_sink_pin(strings())); }
  const TimingPoint& driverPoint(const std::string& pin_name) const
  {
    auto iter = _driver_points.find(pin_name);
    return iter == _driver_points.end() ? _points.at(pin_name) : iter->second;
  }
  const TimingPoint& sourcePoint(const Arc& arc) const
  {
    return arc.get_type() == ArcType::kNet ? driverPoint(arc.get_source_pin(strings())) : _points.at(arc.get_source_pin(strings()));
  }
  const TimingPoint& sinkPoint(const Arc& arc) const
  {
    return arc.get_type() == ArcType::kCell ? driverPoint(arc.get_sink_pin(strings())) : _points.at(arc.get_sink_pin(strings()));
  }

  bool pathStatesPruned() const { return _path_states_pruned; }
  void setPathStatesPruned(bool value) { _path_states_pruned = value; }
  std::map<std::string, std::set<std::string>>& captureRequiredClocks() { return _capture_required_clocks; }
  const std::map<std::string, std::set<std::string>>& captureRequiredClocks() const { return _capture_required_clocks; }
  bool exhaustiveRequired() const { return _exhaustive_required; }
  void setExhaustiveRequired(bool value) { _exhaustive_required = value; }

  // Clear propagated timing at both receiving and driving vertices.
  void clearTiming()
  {
    clearClockGatingChecks();
    _path_states_pruned = false;
    _capture_required_clocks.clear();
    _exhaustive_required = false;
    for (GraphVertex& vertex : _vertices) {
      TimingPoint& point = vertex.get_timing_point();
      point.set_arrival(-std::numeric_limits<double>::infinity());
      point.set_required(std::numeric_limits<double>::infinity());
      point.set_slack(0.0);
      point.set_launch_time(0.0);
      point.set_predecessor(strings(), "");
      point.setLaunchClock(strings(), "");
      point.clearClockStates();
      point.get_path_state_map().clear();
      point.get_data_slew_map().clear();
      point.set_predecessor_arc_idx(std::numeric_limits<std::size_t>::max());
      point.set_is_clock_point(false);
    }
  }

 private:
  std::shared_ptr<StringTable> _strings = std::make_shared<StringTable>();
  std::uint64_t _structure_signature = 0;
  SimValues _sim_values;
  std::vector<GraphVertex> _vertices;
  std::vector<int32_t> _vertex_order;
  NameMap<TimingPoint> _driver_points{_strings};
  std::vector<Arc> _arcs;
  NameMap<std::vector<std::size_t>> _outgoing_arcs{_strings};
  NameMap<std::vector<std::size_t>> _incoming_arcs{_strings};
  std::vector<std::string> _startpoints;
  std::vector<std::string> _endpoints;
  std::map<std::string, std::vector<TimingCheckArc>> _clock_gating_checks;
  std::set<std::string> _clock_gating_endpoints;
  std::vector<StringId> _timing_order;
  NameMap<TimingPoint> _points{_strings};
  bool _path_states_pruned = false;
  std::map<std::string, std::set<std::string>> _capture_required_clocks;
  bool _exhaustive_required = false;
};

}  // namespace ista
