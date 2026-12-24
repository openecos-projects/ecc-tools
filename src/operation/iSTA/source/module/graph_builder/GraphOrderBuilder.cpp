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
// WHETHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#include "GraphOrderBuilder.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <queue>
#include <string>
#include <vector>

#include "Logger.hpp"
namespace ista {
namespace {
enum class GraphColor
{
  kNone,
  kGray,
  kBlack
};
bool isDisabled(const Arc& arc)
{
  return arc.get_is_disable_arc() || arc.get_is_loop_disable();
}
}  // namespace
void GraphOrderBuilder::build()
{
  cutLoops();
  sortVertices();
  checkComplete();
}

bool GraphOrderBuilder::isRegisterClockPin(const std::string& pin_name, bool include_clock_gating)
{
  const Pin& pin = _database.network().pins().at(pin_name);
  const auto instance = _database.network().instances().find(pin.get_instance_name(_database.strings()));
  if (pin.get_is_port() || instance == _database.network().instances().end() || pin_name != instance->second.get_clock_pin_name()) {
    return false;
  }
  return instance->second.get_is_clock_gating() ? include_clock_gating : instance->second.get_is_sequential();
}

std::vector<char> GraphOrderBuilder::findClockTree()
{
  std::vector<GraphVertex>& vertices = _graph.vertices();
  std::vector<char> clock_tree(vertices.size(), 0);
  std::vector<char> reached(vertices.size(), 0);
  std::vector<int32_t> forward;
  std::vector<int32_t> backward;
  for (const auto& [clock_name, clock] : _database.sdc().get_clock_map()) {
    const auto allows = [&](const Arc& arc) {
      return !isDisabled(arc)
             && (arc.get_type() != ArcType::kNet
                 || _database.sdc().clockAllowsNetArc(_database.network(), clock_name, arc.get_source_pin(_database.strings()),
                                                      arc.get_sink_pin(_database.strings())));
    };
    const auto enqueue = [&](int32_t idx) {
      if (!reached[idx] && _database.sdc().clockAllowsPin(clock_name, clock.get_source_list(), vertices[idx].get_pin_name())) {
        reached[idx] = 1;
        forward.push_back(idx);
      }
    };
    for (const std::string& source : clock.get_source_list()) {
      if (const auto pin = _database.network().pins().find(source); pin != _database.network().pins().end()) {
        enqueue(pin->second.get_driver_vertex_idx());
      }
    }
    for (std::size_t i = 0; i < forward.size(); ++i) {
      auto& vertex = vertices[forward[i]];
      if (isRegisterClockPin(vertex.get_pin_name(), true)) {
        backward.push_back(forward[i]);
        if (isRegisterClockPin(vertex.get_pin_name(), false)) {
          continue;
        }
      }
      for (const auto arc_idx : vertex.get_outgoing_arc_list()) {
        const Arc& arc = _graph.arcs()[arc_idx];
        if (allows(arc)) {
          enqueue(arc.get_sink_vertex_idx());
        }
      }
    }
    // Trace only paths this clock could traverse. Another clock may reach a
    // data branch on the far side of a restricted net or a register.
    while (!backward.empty()) {
      const int32_t idx = backward.back();
      backward.pop_back();
      if (!reached[idx]) {
        continue;
      }
      reached[idx] = 0;
      clock_tree[idx] = 1;
      for (const auto arc_idx : vertices[idx].get_incoming_arc_list()) {
        const Arc& arc = _graph.arcs()[arc_idx];
        const auto source = arc.get_source_vertex_idx();
        if (reached[source] && allows(arc) && !isRegisterClockPin(vertices[source].get_pin_name(), false)) {
          backward.push_back(source);
        }
      }
    }
    for (const auto idx : forward) {
      reached[idx] = 0;
    }
    forward.clear();
  }
  return clock_tree;
}

bool GraphOrderBuilder::isClockGateEnable(const Arc& arc, const std::vector<char>& clock_tree) const
{
  return arc.get_type() == ArcType::kCell && !clock_tree[arc.get_source_vertex_idx()] && clock_tree[arc.get_sink_vertex_idx()];
}

bool GraphOrderBuilder::isLatchData(const Arc& arc) const
{
  const auto id = arc.libertyArcId(_database.strings());
  const auto* cell_arc = id ? _database.liberty().findCellArcView(*id) : nullptr;
  return cell_arc != nullptr && cell_arc->get_is_latch_data_arc();
}

// The closing arc depends on pin-name order, so look at the whole loop. Prefer a
// clock-gate enable, whose data stops at clock pins anyway, then a latch data arc.
void GraphOrderBuilder::cutLoops()
{
  struct Step
  {
    int32_t vertex_idx;
    std::size_t next_arc_idx;
    std::size_t entry_arc_idx;
  };
  std::vector<GraphVertex>& vertices = _graph.vertices();
  std::vector<GraphColor> colors(vertices.size(), GraphColor::kNone);
  std::vector<char> clock_tree;
  int32_t enable_num = 0;
  int32_t latch_num = 0;
  int32_t combinational_num = 0;
  // Use graph vertices, not physical pin names: PAD receive and drive are independent.
  for (int32_t root = 0; root < static_cast<int32_t>(vertices.size()); ++root) {
    if (colors[root] != GraphColor::kNone) {
      continue;
    }
    std::vector<Step> stack{{root, 0, 0}};
    colors[root] = GraphColor::kGray;
    while (!stack.empty()) {
      Step& step = stack.back();
      std::vector<std::size_t>& outgoing = vertices[step.vertex_idx].get_outgoing_arc_list();
      if (step.next_arc_idx == outgoing.size()) {
        colors[step.vertex_idx] = GraphColor::kBlack;
        stack.pop_back();
        continue;
      }
      const std::size_t arc_idx = outgoing[step.next_arc_idx++];
      if (isDisabled(_graph.arcs()[arc_idx])) {
        continue;
      }
      const int32_t sink_idx = _graph.arcs()[arc_idx].get_sink_vertex_idx();
      if (colors[sink_idx] == GraphColor::kNone) {
        colors[sink_idx] = GraphColor::kGray;
        stack.push_back({sink_idx, 0, arc_idx});
        continue;
      }
      if (colors[sink_idx] != GraphColor::kGray) {
        continue;
      }
      // Classify clocks only for cyclic graphs, before the first cut changes reachability.
      if (clock_tree.empty()) {
        clock_tree = findClockTree();
      }
      // Loop arcs: the closing arc, then the entry arc of each step back to the sink.
      const std::size_t closing = stack.size();
      std::size_t enable = closing;
      std::size_t latch = closing;
      bool has_enable = isClockGateEnable(_graph.arcs()[arc_idx], clock_tree);
      bool has_latch = isLatchData(_graph.arcs()[arc_idx]);
      for (std::size_t pos = closing - 1; !has_enable && stack[pos].vertex_idx != sink_idx; --pos) {
        const Arc& arc = _graph.arcs()[stack[pos].entry_arc_idx];
        if (isClockGateEnable(arc, clock_tree)) {
          enable = pos;
          has_enable = true;
        } else if (!has_latch && isLatchData(arc)) {
          latch = pos;
          has_latch = true;
        }
      }
      const std::size_t cut = has_enable ? enable : has_latch ? latch : closing;
      Arc& arc = _graph.arcs()[cut == closing ? arc_idx : stack[cut].entry_arc_idx];
      arc.set_is_loop_disable(true);
      const std::string& source_pin = arc.get_source_pin(_database.strings());
      const std::string& sink_pin = arc.get_sink_pin(_database.strings());
      if (has_enable) {
        ++enable_num;
        STALOG.info(Loc::current(), "Clock gate loop cut at the enable: ", source_pin, " -> ", sink_pin);
      } else if (has_latch) {
        ++latch_num;
        STALOG.warn(Loc::current(), "Latch loop cut, time borrowed through this latch is not analyzed: ", source_pin, " -> ", sink_pin);
      } else {
        ++combinational_num;
        STALOG.warn(Loc::current(), "Combinational loop cut: ", source_pin, " -> ", sink_pin);
      }
      // Steps past the cut are no longer on this path. Other paths may still reach them.
      for (; stack.size() > cut; stack.pop_back()) {
        colors[stack.back().vertex_idx] = GraphColor::kNone;
      }
    }
  }
  if (enable_num + latch_num + combinational_num > 0) {
    STALOG.info(Loc::current(), "Break iSTA loop arcs: disabled_arcs=", enable_num + latch_num + combinational_num, " clock_gate_enable=", enable_num,
                " latch=", latch_num, " combinational=", combinational_num);
  }
}

void GraphOrderBuilder::sortVertices()
{
  std::vector<GraphVertex>& vertices = _graph.vertices();
  std::vector<int32_t> indegree_list(vertices.size(), 0);
  std::queue<int32_t> vertex_queue;
  for (int32_t idx = 0; idx < static_cast<int32_t>(vertices.size()); ++idx) {
    for (std::size_t arc_idx : vertices[idx].get_incoming_arc_list()) {
      if (!isDisabled(_graph.arcs()[arc_idx])) {
        ++indegree_list[idx];
      }
    }
    if (indegree_list[idx] == 0) {
      vertices[idx].get_timing_point().set_level(1);
      vertex_queue.push(idx);
    }
  }
  _graph.vertexOrder().clear();
  _graph.timingOrder().clear();
  while (!vertex_queue.empty()) {
    int32_t vertex_idx = vertex_queue.front();
    vertex_queue.pop();
    GraphVertex& vertex = vertices[vertex_idx];
    _graph.vertexOrder().push_back(vertex_idx);
    _graph.timingOrder().push_back(vertex.get_pin_name_id());
    for (std::size_t arc_idx : vertex.get_outgoing_arc_list()) {
      Arc& arc = _graph.arcs()[arc_idx];
      if (isDisabled(arc)) {
        continue;
      }
      int32_t sink_idx = arc.get_sink_vertex_idx();
      TimingPoint& sink = vertices[sink_idx].get_timing_point();
      sink.set_level(std::max(sink.get_level(), vertex.get_timing_point().get_level() + 1));
      if (--indegree_list[sink_idx] == 0) {
        vertex_queue.push(sink_idx);
      }
    }
  }
}

void GraphOrderBuilder::checkComplete()
{
  if (_graph.vertexOrder().size() != _graph.vertices().size()) {
    STALOG.error(Loc::current(), "Incomplete graph order after loop cleanup.");
  }
}

}  // namespace ista
