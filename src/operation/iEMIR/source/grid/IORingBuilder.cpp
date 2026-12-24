// SPDX-License-Identifier: MulanPSL-2.0
#include "IORingInternal.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <map>
#include <numeric>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

namespace iemir {
namespace {

using namespace io_detail;

double metalSheetResistance(const Technology& technology, const std::string& layer_name, double temperature_c)
{
  const MetalRule* rule = technology.findMetal(layer_name);
  if (rule == nullptr || rule->resistance_per_square <= 0.0) {
    throw std::runtime_error("The technology file has no sheet resistance for routing layer " + layer_name + "!");
  }
  const double r_per_sq = rule->resistancePerSquareAt(temperature_c);
  if (!std::isfinite(r_per_sq) || r_per_sq <= 0.0) {
    throw std::runtime_error("Invalid sheet resistance on routing layer " + layer_name);
  }
  return r_per_sq;
}

std::size_t addDistinctIONode(NetGrid& net_grid, int32_t layer_id, Point location, bool is_source)
{
  const std::size_t id = net_grid.nodes.size();
  net_grid.nodes.push_back(GridNode{id, layer_id, location, is_source});
  return id;
}

void addIOModelEdge(NetGrid& net_grid, std::size_t first_node, std::size_t second_node, double resistance_ohm,
                    int32_t layer_id, const std::string& layer_name, double width_dbu, double length_dbu)
{
  if (first_node == second_node) {
    return;
  }
  if (!std::isfinite(resistance_ohm) || resistance_ohm <= 0.0) {
    throw std::runtime_error("Invalid modeled IO-ring resistance on layer " + layer_name);
  }
  GridEdge edge;
  edge.id = net_grid.edges.size();
  edge.kind = EdgeKind::kIOModel;
  edge.first_node = first_node;
  edge.second_node = second_node;
  edge.resistance_ohm = resistance_ohm;
  edge.em_checkable = false;
  edge.wire = WireGeometry{
      layer_id,
      layer_name,
      narrowToInt32(std::max<int64_t>(1, std::llround(width_dbu)), "addIOModelEdge.width"),
      narrowToInt32(std::max<int64_t>(1, std::llround(length_dbu)), "addIOModelEdge.length"),
  };
  net_grid.edges.push_back(std::move(edge));
}

// Checks whether a straight chip-space rail strip is fully covered longitudinally and >=90%
// transversely by a single collinear same-net, same-layer DEF WireSegment.
std::optional<std::size_t> findCoveringDefWire(const PhysicalNet& net, const detail::WireSpatialIndex& wire_index,
                                               int32_t layer_id, const Rect& chip_rail_rect, bool rail_horizontal,
                                               std::vector<std::size_t>& candidates)
{
  const Box2x64 rb = rectToBox2x64(chip_rail_rect);
  const int64_t rail_trans2 = rail_horizontal ? (rb.max_y - rb.min_y) : (rb.max_x - rb.min_x);
  if (rail_trans2 <= 0) {
    return std::nullopt;
  }
  wire_index.queryBox(layer_id, chip_rail_rect.low_x, chip_rail_rect.low_y, chip_rail_rect.high_x,
                      chip_rail_rect.high_y, candidates);
  for (std::size_t seg_idx : candidates) {
    const auto& seg = net.wires[seg_idx];
    if (seg.width <= 0) {
      continue;
    }
    const bool seg_horizontal = (seg.start.y == seg.end.y);
    const bool seg_vertical = (seg.start.x == seg.end.x);
    if (rail_horizontal ? !seg_horizontal : !seg_vertical) {
      continue;
    }
    const Box2x64 wb = wireSegmentBox2x64(seg);
    if (rail_horizontal) {
      if (wb.min_x > rb.min_x || wb.max_x < rb.max_x) {
        continue;
      }
      const int64_t trans_ov2 = std::min(wb.max_y, rb.max_y) - std::max(wb.min_y, rb.min_y);
      if (static_cast<double>(trans_ov2) >= 0.9 * static_cast<double>(rail_trans2)) {
        return seg_idx;
      }
    } else {
      if (wb.min_y > rb.min_y || wb.max_y < rb.max_y) {
        continue;
      }
      const int64_t trans_ov2 = std::min(wb.max_x, rb.max_x) - std::max(wb.min_x, rb.min_x);
      if (static_cast<double>(trans_ov2) >= 0.9 * static_cast<double>(rail_trans2)) {
        return seg_idx;
      }
    }
  }
  return std::nullopt;
}

struct IncidentSeam
{
  std::size_t net_seam_idx = 0;
  LocalSide side = LocalSide::kLeft;
  int32_t layer_id = -1;
  std::string layer_name;
  double overlap_width = 0.0;
  double ov_local_lo = 0.0;
  double ov_local_hi = 0.0;
  double local_mid = 0.0;
};

struct NetSeamState
{
  const PinSeam* seam = nullptr;
  Point location;
  std::size_t node_id = kInvalidNode;
  bool used_by_a = false;
  bool used_by_b = false;
  std::optional<std::size_t> covering_wire_a;
  std::optional<std::size_t> covering_wire_b;
};

struct DefLanding
{
  std::size_t def_node = 0;
  int32_t layer_id = -1;
  std::string layer_name;
  double contact_width = 0.0;
  std::size_t core_port_idx = kNoCorePort;
};

struct PlocAssignment
{
  std::size_t src_idx = 0;
  bool on_shared_seam = false;
  std::size_t net_seam_idx = 0;
  std::size_t local_idx = 0;
  const LocalPinRect* hit_rect = nullptr;
  std::size_t audit_inst_idx = 0;
};

std::size_t ensureSeamNode(NetGrid& net_grid, NetSeamState& st)
{
  if (st.node_id == kInvalidNode) {
    st.node_id = addDistinctIONode(net_grid, st.seam->layer_id, st.location, false);
  }
  return st.node_id;
}

std::vector<PlocAssignment> assignPlocSources(const Design& design, const std::vector<PlacedTerminal>& terminals,
                                              const std::vector<Rect>& inst_bboxes, const PhysicalNet& net,
                                              const std::vector<std::size_t>& net_terminals,
                                              const std::vector<NetSeamState>& net_seams, const IOGridContext& context)
{
  std::vector<PlocAssignment> assignments;
  for (std::size_t src_idx = 0; src_idx < context.sources.size(); ++src_idx) {
    if (context.handled_sources[src_idx]) {
      continue;
    }
    const auto& source = context.sources[src_idx];
    if (source.net_name != net.name) {
      continue;
    }

    // 1. Resolve shared boundary seams first so placement order never alters source landing.
    std::optional<std::size_t> best_seam_idx;
    std::string best_seam_key;
    for (std::size_t ns_idx = 0; ns_idx < net_seams.size(); ++ns_idx) {
      const PinSeam& s = *net_seams[ns_idx].seam;
      if (s.layer_name != source.layer_name) {
        continue;
      }
      const bool on_seam = s.is_vertical
                               ? (source.location.x == s.coord && source.location.y >= s.ov_lo
                                  && source.location.y <= s.ov_hi)
                               : (source.location.y == s.coord && source.location.x >= s.ov_lo
                                  && source.location.x <= s.ov_hi);
      if (!on_seam) {
        continue;
      }
      const std::string& na = design.io_instances[s.inst_a].instance_name;
      const std::string& nb = design.io_instances[s.inst_b].instance_name;
      const std::string key = std::min(na, nb) + "\x1f" + std::max(na, nb);
      if (!best_seam_idx.has_value() || key < best_seam_key) {
        best_seam_idx = ns_idx;
        best_seam_key = key;
      }
    }
    if (best_seam_idx.has_value()) {
      const PinSeam& s = *net_seams[*best_seam_idx].seam;
      const std::size_t audit_inst = (design.io_instances[s.inst_a].instance_name
                                      <= design.io_instances[s.inst_b].instance_name)
                                         ? s.inst_a
                                         : s.inst_b;
      assignments.push_back(PlocAssignment{src_idx, true, *best_seam_idx, 0, nullptr, audit_inst});
      continue;
    }

    // 2. Otherwise deterministically rank all matching IO PG pin rectangles.
    struct Candidate
    {
      bool strictly_interior = false;
      double dist_sq = 0.0;
      std::string inst_name;
      std::string pin_name;
      Rect box;
      std::size_t local_idx = 0;
      const LocalPinRect* rect = nullptr;
      std::size_t inst_idx = 0;
    };
    std::optional<Candidate> best;
    for (std::size_t local_idx = 0; local_idx < net_terminals.size(); ++local_idx) {
      const auto& term = terminals[net_terminals[local_idx]];
      const auto& inst = design.io_instances[term.inst_idx];
      if (!rectContainsPoint(inst_bboxes[term.inst_idx], source.location)) {
        continue;
      }
      for (const auto& r : term.master_pin->rects) {
        if (r.layer_name != source.layer_name) {
          continue;
        }
        const Rect chip_rect = transformLocalRect(r.box, inst);
        if (!rectContainsPoint(chip_rect, source.location)) {
          continue;
        }
        const double cx = 0.5 * (static_cast<double>(chip_rect.low_x) + static_cast<double>(chip_rect.high_x));
        const double cy = 0.5 * (static_cast<double>(chip_rect.low_y) + static_cast<double>(chip_rect.high_y));
        const double dx = static_cast<double>(source.location.x) - cx;
        const double dy = static_cast<double>(source.location.y) - cy;
        Candidate cand{
            rectStrictlyContainsPoint(chip_rect, source.location),
            dx * dx + dy * dy,
            inst.instance_name,
            term.pin_name,
            chip_rect,
            local_idx,
            &r,
            term.inst_idx,
        };
        auto better = [](const Candidate& a, const Candidate& b) {
          if (a.strictly_interior != b.strictly_interior) {
            return a.strictly_interior;
          }
          if (std::abs(a.dist_sq - b.dist_sq) > 1e-6) {
            return a.dist_sq < b.dist_sq;
          }
          return std::tie(a.inst_name, a.pin_name, a.box.low_x, a.box.low_y, a.box.high_x, a.box.high_y)
                 < std::tie(b.inst_name, b.pin_name, b.box.low_x, b.box.low_y, b.box.high_x, b.box.high_y);
        };
        if (!best.has_value() || better(cand, *best)) {
          best = std::move(cand);
        }
      }
    }
    if (best.has_value()) {
      assignments.push_back(PlocAssignment{src_idx, false, 0, best->local_idx, best->rect, best->inst_idx});
    }
  }
  return assignments;
}

std::vector<std::vector<DefLanding>> collectDefLandings(const Design& design,
                                                        const std::vector<PlacedTerminal>& terminals,
                                                        const PhysicalNet& net,
                                                        const std::vector<std::size_t>& net_terminals,
                                                        IOGridContext& context)
{
  std::vector<std::vector<DefLanding>> result(net_terminals.size());
  if (net.wires.empty() && net.vias.empty()) {
    return result;
  }

  std::vector<std::size_t> candidates;
  std::vector<detail::Box64> via_boxes;
  for (std::size_t local_idx = 0; local_idx < net_terminals.size(); ++local_idx) {
    const auto& term = terminals[net_terminals[local_idx]];
    const auto& inst = design.io_instances[term.inst_idx];
    const auto& mpin = *term.master_pin;

    std::set<std::pair<std::size_t, std::size_t>> seen_port_node;
    auto& landings = result[local_idx];

    for (std::size_t r_idx = 0; r_idx < mpin.rects.size(); ++r_idx) {
      const auto& r = mpin.rects[r_idx];
      const std::size_t core_port_idx = mpin.rect_core_port_idx[r_idx];
      const Rect chip_rect = transformLocalRect(r.box, inst);

      context.wire_index.queryBox(r.layer_id, chip_rect.low_x, chip_rect.low_y, chip_rect.high_x, chip_rect.high_y,
                                  candidates);
      for (std::size_t seg_idx : candidates) {
        const auto& seg = net.wires[seg_idx];
        WireRectOverlap ov;
        if (!wireOverlapsRect(seg, chip_rect, &ov)) {
          continue;
        }
        const Point projected = detail::projectOntoWireCenterline(seg, ov.midpoint);
        const std::size_t def_node
            = detail::getOrCreateNode(context.net_grid, context.scratch, seg.layer_id, projected, false);
        detail::appendSegmentNode(context.scratch, seg_idx, def_node);
        if (seen_port_node.emplace(core_port_idx, def_node).second) {
          landings.push_back(DefLanding{def_node, seg.layer_id, seg.layer_name, ov.transverse_width_dbu, core_port_idx});
        }
      }

      context.via_index.queryBox(r.layer_id, chip_rect.low_x, chip_rect.low_y, chip_rect.high_x, chip_rect.high_y,
                                 candidates);
      for (std::size_t via_idx : candidates) {
        const auto& via = net.vias[via_idx];
        for (bool is_top : {false, true}) {
          const int32_t side_layer = is_top ? via.top_layer_id : via.bottom_layer_id;
          if (side_layer != r.layer_id) {
            continue;
          }
          double w_contact = 1.0;
          if (!viaSideOverlapsRect(via, is_top, chip_rect, via_boxes, &w_contact)) {
            continue;
          }
          const std::size_t def_node
              = is_top ? context.scratch.via_top_nodes[via_idx] : context.scratch.via_bottom_nodes[via_idx];
          if (seen_port_node.emplace(core_port_idx, def_node).second) {
            const std::string& lname = is_top ? via.top_layer_name : via.bottom_layer_name;
            landings.push_back(DefLanding{def_node, side_layer, lname, w_contact, core_port_idx});
          }
        }
      }
    }
  }
  return result;
}

void buildSpacerEdges(const PhysicalNet& net, const Technology& technology, double temperature_c, std::size_t term_id,
                      const PlacedIOInstance& inst, const MasterPinModel& mpin, const std::vector<IncidentSeam>& inc,
                      bool needs_hub, std::size_t& out_hub_node, std::vector<NetSeamState>& net_seams,
                      IOGridContext& context, std::vector<std::size_t>& wire_candidates)
{
  const LocalSide side_a = mpin.vertical_ring_axis ? LocalSide::kBottom : LocalSide::kLeft;
  const LocalSide side_b = oppositeSide(side_a);
  const double cell_span = static_cast<double>(mpin.vertical_ring_axis ? inst.master_height : inst.master_width);

  std::vector<const IncidentSeam*> side_a_seams;
  std::vector<const IncidentSeam*> side_b_seams;
  std::vector<SpacerLane> lanes_a;
  std::vector<SpacerLane> lanes_b;
  for (const auto& s : inc) {
    if (s.side == side_a) {
      side_a_seams.push_back(&s);
      lanes_a.push_back(SpacerLane{s.layer_id, s.ov_local_lo, s.ov_local_hi});
    } else if (s.side == side_b) {
      side_b_seams.push_back(&s);
      lanes_b.push_back(SpacerLane{s.layer_id, s.ov_local_lo, s.ov_local_hi});
    }
  }

  const auto pairs = pairSpacerLanes(lanes_a, lanes_b);
  if (needs_hub) {
    const Point hub_pt = roundPointD(transformLocalPointD(PointD{mpin.ring_center_x, mpin.ring_center_y}, inst));
    out_hub_node = addDistinctIONode(context.net_grid, mpin.primary_layer_id, hub_pt, false);
  }

  const auto [nx, ny] = transformLocalNormal(mpin.vertical_ring_axis ? 0 : 1, mpin.vertical_ring_axis ? 1 : 0,
                                             inst.orient);
  const bool rail_horizontal = (nx != 0);

  for (const auto& [ia, ib] : pairs) {
    const IncidentSeam* sa = side_a_seams[ia];
    const IncidentSeam* sb = side_b_seams[ib];
    const double ov_lo = std::max(sa->ov_local_lo, sb->ov_local_lo);
    const double ov_hi = std::min(sa->ov_local_hi, sb->ov_local_hi);
    const double w_eff = std::min(sa->overlap_width, sb->overlap_width);

    const Rect local_strip
        = mpin.vertical_ring_axis
              ? Rect{narrowToInt32(std::llround(ov_lo), "spacer.x0"), 0,
                     narrowToInt32(std::llround(ov_hi), "spacer.x1"), inst.master_height}
              : Rect{0, narrowToInt32(std::llround(ov_lo), "spacer.y0"), inst.master_width,
                     narrowToInt32(std::llround(ov_hi), "spacer.y1")};
    const Rect chip_strip = transformLocalRect(local_strip, inst);
    auto& sta = net_seams[sa->net_seam_idx];
    auto& stb = net_seams[sb->net_seam_idx];
    if (auto cov = findCoveringDefWire(net, context.wire_index, sa->layer_id, chip_strip, rail_horizontal,
                                       wire_candidates)) {
      (sta.seam->term_a == term_id ? sta.covering_wire_a : sta.covering_wire_b) = cov;
      (stb.seam->term_a == term_id ? stb.covering_wire_a : stb.covering_wire_b) = cov;
      continue;
    }

    const double r_sq = metalSheetResistance(technology, sa->layer_name, temperature_c);
    const double r_total = r_sq * cell_span / w_eff;
    const std::size_t na = ensureSeamNode(context.net_grid, sta);
    const std::size_t nb = ensureSeamNode(context.net_grid, stb);
    (sta.seam->term_a == term_id ? sta.used_by_a : sta.used_by_b) = true;
    (stb.seam->term_a == term_id ? stb.used_by_a : stb.used_by_b) = true;

    if (needs_hub) {
      addIOModelEdge(context.net_grid, na, out_hub_node, 0.5 * r_total, sa->layer_id, sa->layer_name, w_eff,
                     0.5 * cell_span);
      addIOModelEdge(context.net_grid, out_hub_node, nb, 0.5 * r_total, sa->layer_id, sa->layer_name, w_eff,
                     0.5 * cell_span);
    } else {
      addIOModelEdge(context.net_grid, na, nb, r_total, sa->layer_id, sa->layer_name, w_eff, cell_span);
    }
  }
}

void buildCornerEdges(const Technology& technology, double temperature_c, std::size_t term_id,
                      const PlacedIOInstance& inst, const MasterPinModel& mpin, const std::vector<IncidentSeam>& inc,
                      bool needs_hub, std::size_t& out_hub_node, std::vector<NetSeamState>& net_seams,
                      IOGridContext& context)
{
  std::array<std::vector<const IncidentSeam*>, 4> by_side;
  for (const auto& s : inc) {
    by_side[static_cast<std::size_t>(s.side)].push_back(&s);
  }
  std::vector<LocalSide> active;
  for (int s = 0; s < 4; ++s) {
    if (!by_side[static_cast<std::size_t>(s)].empty()) {
      active.push_back(static_cast<LocalSide>(s));
    }
  }
  if (needs_hub) {
    const Point hub_pt = roundPointD(transformLocalPointD(PointD{mpin.ring_center_x, mpin.ring_center_y}, inst));
    out_hub_node = addDistinctIONode(context.net_grid, mpin.primary_layer_id, hub_pt, false);
  }

  LocalSide face_a = LocalSide::kLeft;
  LocalSide face_b = LocalSide::kTop;
  if (!findAdjacentSidePair(active, face_a, face_b)) {
    return;
  }

  std::map<int32_t, std::vector<const IncidentSeam*>> lay_a;
  std::map<int32_t, std::vector<const IncidentSeam*>> lay_b;
  for (const IncidentSeam* s : by_side[static_cast<std::size_t>(face_a)]) {
    lay_a[s->layer_id].push_back(s);
  }
  for (const IncidentSeam* s : by_side[static_cast<std::size_t>(face_b)]) {
    lay_b[s->layer_id].push_back(s);
  }

  auto emitQuarterTurn = [&](const IncidentSeam* sa, const IncidentSeam* sb, double r_sq) {
    const double ra = distanceFromSharedCorner(face_a, sa->local_mid, inst.master_width, inst.master_height, face_b);
    const double rb = distanceFromSharedCorner(face_b, sb->local_mid, inst.master_width, inst.master_height, face_a);
    const double w_eff = std::min(sa->overlap_width, sb->overlap_width);
    const double len = std::max(0.25 * w_eff, kPiOver4 * (ra + rb));
    const double r_total = r_sq * len / w_eff;

    auto& sta = net_seams[sa->net_seam_idx];
    auto& stb = net_seams[sb->net_seam_idx];
    const std::size_t na = ensureSeamNode(context.net_grid, sta);
    const std::size_t nb = ensureSeamNode(context.net_grid, stb);
    (sta.seam->term_a == term_id ? sta.used_by_a : sta.used_by_b) = true;
    (stb.seam->term_a == term_id ? stb.used_by_a : stb.used_by_b) = true;

    if (needs_hub) {
      addIOModelEdge(context.net_grid, na, out_hub_node, 0.5 * r_total, sa->layer_id, sa->layer_name, w_eff, 0.5 * len);
      addIOModelEdge(context.net_grid, out_hub_node, nb, 0.5 * r_total, sa->layer_id, sa->layer_name, w_eff, 0.5 * len);
    } else {
      addIOModelEdge(context.net_grid, na, nb, r_total, sa->layer_id, sa->layer_name, w_eff, len);
    }
  };

  for (auto& [lid, vec_a] : lay_a) {
    auto it_b = lay_b.find(lid);
    if (it_b == lay_b.end() || it_b->second.empty()) {
      continue;
    }
    auto& vec_b = it_b->second;
    auto cmp_a = [&](const IncidentSeam* x, const IncidentSeam* y) {
      return distanceFromSharedCorner(face_a, x->local_mid, inst.master_width, inst.master_height, face_b)
             < distanceFromSharedCorner(face_a, y->local_mid, inst.master_width, inst.master_height, face_b);
    };
    auto cmp_b = [&](const IncidentSeam* x, const IncidentSeam* y) {
      return distanceFromSharedCorner(face_b, x->local_mid, inst.master_width, inst.master_height, face_a)
             < distanceFromSharedCorner(face_b, y->local_mid, inst.master_width, inst.master_height, face_a);
    };
    std::sort(vec_a.begin(), vec_a.end(), cmp_a);
    std::sort(vec_b.begin(), vec_b.end(), cmp_b);

    const double r_sq = metalSheetResistance(technology, vec_a.front()->layer_name, temperature_c);
    const std::size_t pair_count = std::min(vec_a.size(), vec_b.size());
    for (std::size_t k = 0; k < pair_count; ++k) {
      emitQuarterTurn(vec_a[k], vec_b[k], r_sq);
    }
    for (std::size_t k = pair_count; k < vec_a.size(); ++k) {
      emitQuarterTurn(vec_a[k], vec_b.back(), r_sq);
    }
    for (std::size_t k = pair_count; k < vec_b.size(); ++k) {
      emitQuarterTurn(vec_a.back(), vec_b[k], r_sq);
    }
  }
}

void buildPadEdges(const PhysicalNet& net, const Technology& technology, double temperature_c, const PlacedTerminal& term,
                   const PlacedIOInstance& inst, const MasterPinModel& mpin, const std::vector<IncidentSeam>& inc,
                   std::size_t& out_hub_node, std::vector<NetSeamState>& net_seams, IOGridContext& context,
                   std::vector<std::size_t>& wire_candidates)
{
  const Point hub_pt = roundPointD(transformLocalPointD(PointD{mpin.ring_center_x, mpin.ring_center_y}, inst));
  const std::size_t hub_node = addDistinctIONode(context.net_grid, mpin.primary_layer_id, hub_pt, false);
  out_hub_node = hub_node;

  const double half_span = 0.5 * static_cast<double>(mpin.vertical_ring_axis ? inst.master_height : inst.master_width);
  const auto [nx, ny] = transformLocalNormal(mpin.vertical_ring_axis ? 0 : 1, mpin.vertical_ring_axis ? 1 : 0,
                                             inst.orient);
  const bool rail_horizontal = (nx != 0);

  for (const auto& s : inc) {
    Rect local_half{};
    if (mpin.vertical_ring_axis) {
      const int32_t mid_y = inst.master_height / 2;
      const int32_t y0 = (s.side == LocalSide::kBottom) ? 0 : mid_y;
      const int32_t y1 = (s.side == LocalSide::kBottom) ? mid_y : inst.master_height;
      local_half = Rect{narrowToInt32(std::llround(s.ov_local_lo), "pad.x0"), y0,
                        narrowToInt32(std::llround(s.ov_local_hi), "pad.x1"), y1};
    } else {
      const int32_t mid_x = inst.master_width / 2;
      const int32_t x0 = (s.side == LocalSide::kLeft) ? 0 : mid_x;
      const int32_t x1 = (s.side == LocalSide::kLeft) ? mid_x : inst.master_width;
      local_half = Rect{x0, narrowToInt32(std::llround(s.ov_local_lo), "pad.y0"), x1,
                        narrowToInt32(std::llround(s.ov_local_hi), "pad.y1")};
    }
    const Rect chip_half = transformLocalRect(local_half, inst);
    auto& st = net_seams[s.net_seam_idx];
    const bool is_side_a = (st.seam->term_a == term.id);
    if (auto cov = findCoveringDefWire(net, context.wire_index, s.layer_id, chip_half, rail_horizontal,
                                       wire_candidates)) {
      (is_side_a ? st.covering_wire_a : st.covering_wire_b) = cov;
      continue;
    }

    const std::size_t seam_node = ensureSeamNode(context.net_grid, st);
    (is_side_a ? st.used_by_a : st.used_by_b) = true;
    const double r_sq = metalSheetResistance(technology, s.layer_name, temperature_c);
    const double len = std::max(0.25 * s.overlap_width, half_span);
    addIOModelEdge(context.net_grid, seam_node, hub_node, r_sq * len / s.overlap_width, s.layer_id, s.layer_name,
                   s.overlap_width, len);
  }

  const PinKey pin_key{inst.instance_id, term.pin_name};
  context.net_grid.instance_pin_nodes[pin_key].push_back(hub_node);
  context.net_grid.instance_nodes[inst.instance_id].push_back(hub_node);
}

void attachPlocSources(const Design& design, const std::vector<PlacedTerminal>& terminals, const PhysicalNet& net,
                       const Technology& technology, double temperature_c,
                       const std::vector<std::size_t>& net_terminals, const std::vector<std::size_t>& term_hub_node,
                       const std::vector<PlocAssignment>& assignments, std::vector<NetSeamState>& net_seams,
                       IOGridContext& context)
{
  std::map<std::tuple<int32_t, int32_t, int32_t>, std::size_t> electrode_nodes;

  for (const auto& assign : assignments) {
    const auto& source = context.sources[assign.src_idx];
    const int32_t layer_id = assign.on_shared_seam ? net_seams[assign.net_seam_idx].seam->layer_id
                                                   : assign.hit_rect->layer_id;
    const auto key = std::make_tuple(layer_id, source.location.x, source.location.y);
    std::size_t electrode_node = kInvalidNode;
    bool newly_created = false;
    if (auto it = electrode_nodes.find(key); it != electrode_nodes.end()) {
      electrode_node = it->second;
    } else {
      electrode_node = addDistinctIONode(context.net_grid, layer_id, source.location, true);
      detail::markSourceNodeId(context.net_grid, context.scratch, electrode_node);
      electrode_nodes.emplace(key, electrode_node);
      newly_created = true;
    }

    if (newly_created) {
      if (assign.on_shared_seam) {
        auto& st = net_seams[assign.net_seam_idx];
        const PinSeam& s = *st.seam;
        const double w_seam = static_cast<double>(s.ov_hi - s.ov_lo);
        const double r_sq = metalSheetResistance(technology, s.layer_name, temperature_c);
        const double dist = std::hypot(static_cast<double>(source.location.x) - static_cast<double>(st.location.x),
                                       static_cast<double>(source.location.y) - static_cast<double>(st.location.y));
        const double l_access = std::max(dist, 0.25 * w_seam);
        if (st.node_id != kInvalidNode) {
          addIOModelEdge(context.net_grid, electrode_node, st.node_id, r_sq * l_access / w_seam, s.layer_id,
                         s.layer_name, w_seam, l_access);
        } else if (st.covering_wire_a.has_value() || st.covering_wire_b.has_value()) {
          const std::size_t seg_idx = st.covering_wire_a.value_or(*st.covering_wire_b);
          const auto& seg = net.wires[seg_idx];
          const Point proj = detail::projectOntoWireCenterline(seg, source.location);
          const std::size_t wire_node
              = detail::getOrCreateNode(context.net_grid, context.scratch, seg.layer_id, proj, false);
          detail::appendSegmentNode(context.scratch, seg_idx, wire_node);
          addIOModelEdge(context.net_grid, electrode_node, wire_node, r_sq * l_access / w_seam, s.layer_id,
                         s.layer_name, w_seam, l_access);
        } else {
          const std::size_t seam_node = ensureSeamNode(context.net_grid, st);
          addIOModelEdge(context.net_grid, electrode_node, seam_node, r_sq * l_access / w_seam, s.layer_id,
                         s.layer_name, w_seam, l_access);
        }
      } else {
        const auto& term = terminals[net_terminals[assign.local_idx]];
        const auto& inst = design.io_instances[term.inst_idx];
        const auto& mpin = *term.master_pin;
        const LocalPinRect& hit_rect = *assign.hit_rect;
        const std::size_t hub_node = term_hub_node[assign.local_idx];

        const bool on_ring_face
            = isRectOnRingFace(hit_rect.box, inst.master_width, inst.master_height, mpin.vertical_ring_axis);
        const double r_sq = metalSheetResistance(technology, hit_rect.layer_name, temperature_c);
        const Point& hub_loc = context.net_grid.nodes[hub_node].location;
        double w_e = 0.0;
        double l_access = 0.0;
        if (!on_ring_face) {
          w_e = static_cast<double>(
              mpin.vertical_ring_axis ? (static_cast<int64_t>(hit_rect.box.high_y) - hit_rect.box.low_y)
                                      : (static_cast<int64_t>(hit_rect.box.high_x) - hit_rect.box.low_x));
          const double y_e = 0.5
                             * static_cast<double>(
                                 mpin.vertical_ring_axis
                                     ? (static_cast<int64_t>(hit_rect.box.low_x) + hit_rect.box.high_x)
                                     : (static_cast<int64_t>(hit_rect.box.low_y) + hit_rect.box.high_y));
          double w_sum = 0.0;
          double dist_sum = 0.0;
          for (const auto& iv : mpin.boundary_intervals) {
            const bool ring_side = mpin.vertical_ring_axis
                                       ? (iv.side == LocalSide::kBottom || iv.side == LocalSide::kTop)
                                       : (iv.side == LocalSide::kLeft || iv.side == LocalSide::kRight);
            if (!ring_side) {
              continue;
            }
            const double wi = static_cast<double>(static_cast<int64_t>(iv.hi) - iv.lo);
            const double yi = 0.5 * (static_cast<double>(iv.lo) + static_cast<double>(iv.hi));
            w_sum += wi;
            dist_sum += wi * std::abs(y_e - yi);
          }
          l_access = (w_sum > 0.0)
                         ? (dist_sum / w_sum)
                         : std::hypot(static_cast<double>(source.location.x) - static_cast<double>(hub_loc.x),
                                      static_cast<double>(source.location.y) - static_cast<double>(hub_loc.y));
          l_access = std::max(l_access, 0.25 * w_e);
        } else {
          w_e = static_cast<double>(
              mpin.vertical_ring_axis ? (static_cast<int64_t>(hit_rect.box.high_x) - hit_rect.box.low_x)
                                      : (static_cast<int64_t>(hit_rect.box.high_y) - hit_rect.box.low_y));
          const double dist = std::hypot(static_cast<double>(source.location.x) - static_cast<double>(hub_loc.x),
                                         static_cast<double>(source.location.y) - static_cast<double>(hub_loc.y));
          l_access = std::max(dist, 0.25 * w_e);
        }
        addIOModelEdge(context.net_grid, electrode_node, hub_node, r_sq * l_access / w_e, hit_rect.layer_id,
                       hit_rect.layer_name, w_e, l_access);
      }
    }

    context.source_contacts.push_back(SourceContactRecord{
        source.name,
        net.name,
        source.layer_name,
        source.location,
        electrode_node,
        source.location,
        0.0,
        "io_lef_pin",
        assign.audit_inst_idx,
    });
    context.handled_sources[assign.src_idx] = true;
  }
}

void stitchDefConnections(const Design& design, const std::vector<PlacedTerminal>& terminals, const PhysicalNet& net,
                          const Technology& technology, double temperature_c,
                          const std::vector<std::size_t>& net_terminals, const std::vector<std::size_t>& term_hub_node,
                          const std::vector<std::vector<DefLanding>>& all_landings,
                          const std::vector<NetSeamState>& net_seams, IOGridContext& context)
{
  // 1. Bridge any seam sitting at the transition between a DEF-covered rail span and an uncovered span.
  for (const auto& st : net_seams) {
    if (st.node_id == kInvalidNode) {
      continue;
    }
    const std::optional<std::size_t> cov
        = (st.used_by_a && st.covering_wire_b.has_value())
              ? st.covering_wire_b
              : ((st.used_by_b && st.covering_wire_a.has_value()) ? st.covering_wire_a : std::nullopt);
    if (!cov.has_value()) {
      continue;
    }
    const auto& seg = net.wires[*cov];
    const Point proj = detail::projectOntoWireCenterline(seg, st.location);
    const std::size_t wire_node
        = detail::getOrCreateNode(context.net_grid, context.scratch, seg.layer_id, proj, false);
    detail::appendSegmentNode(context.scratch, *cov, wire_node);
    const double w_seam = static_cast<double>(st.seam->ov_hi - st.seam->ov_lo);
    const double r_sq = metalSheetResistance(technology, st.seam->layer_name, temperature_c);
    const double dist = std::hypot(static_cast<double>(proj.x) - static_cast<double>(st.location.x),
                                   static_cast<double>(proj.y) - static_cast<double>(st.location.y));
    const double len = std::max(dist, 0.25 * w_seam);
    addIOModelEdge(context.net_grid, st.node_id, wire_node, r_sq * len / w_seam, st.seam->layer_id,
                   st.seam->layer_name, w_seam, len);
  }

  // 2. Stitch per-terminal DEF landings (creating one shared core terminal C per hit core port).
  for (std::size_t local_idx = 0; local_idx < net_terminals.size(); ++local_idx) {
    const auto& landings = all_landings[local_idx];
    const std::size_t hub_node = term_hub_node[local_idx];
    if (landings.empty() || hub_node == kInvalidNode) {
      continue;
    }
    const auto& term = terminals[net_terminals[local_idx]];
    const auto& inst = design.io_instances[term.inst_idx];
    const auto& mpin = *term.master_pin;

    std::vector<std::size_t> core_terminal_nodes(mpin.core_ports.size(), kInvalidNode);
    for (const auto& l : landings) {
      if (l.core_port_idx != kNoCorePort && core_terminal_nodes[l.core_port_idx] == kInvalidNode) {
        const auto& cp = mpin.core_ports[l.core_port_idx];
        const Point core_pt = transformLocalPoint(cp.local_anchor, inst);
        const std::size_t c_node = addDistinctIONode(context.net_grid, mpin.primary_layer_id, core_pt, false);
        core_terminal_nodes[l.core_port_idx] = c_node;
        const double r_sq_ring = metalSheetResistance(technology, mpin.primary_layer_name, temperature_c);
        const double w_core = std::max(1.0, cp.width_dbu);
        const double l_common = std::max(0.25 * w_core, cp.near_dist_dbu);
        addIOModelEdge(context.net_grid, hub_node, c_node, r_sq_ring * l_common / w_core, mpin.primary_layer_id,
                       mpin.primary_layer_name, w_core, l_common);
      }
    }

    for (const auto& l : landings) {
      const std::size_t target_node
          = (l.core_port_idx != kNoCorePort) ? core_terminal_nodes[l.core_port_idx] : hub_node;
      const Point& p_def = context.net_grid.nodes[l.def_node].location;
      const Point& p_tgt = context.net_grid.nodes[target_node].location;
      const double dist = std::hypot(static_cast<double>(p_def.x) - static_cast<double>(p_tgt.x),
                                     static_cast<double>(p_def.y) - static_cast<double>(p_tgt.y));
      const double len = std::max(dist, 0.25 * l.contact_width);
      const double r_sq = metalSheetResistance(technology, l.layer_name, temperature_c);
      addIOModelEdge(context.net_grid, l.def_node, target_node, r_sq * len / l.contact_width, l.layer_id, l.layer_name,
                     l.contact_width, len);
    }
  }
}

}  // namespace

void IORingBuilder::Impl::assembleNet(const PhysicalNet& net, const Technology& technology, double temperature_c,
                                      IOGridContext& context) const
{
  std::vector<std::size_t> net_terminals;
  std::unordered_map<std::size_t, std::size_t> term_to_local_idx;
  for (const auto& term : terminals) {
    if (term.resolved_net == net.name) {
      term_to_local_idx.emplace(term.id, net_terminals.size());
      net_terminals.push_back(term.id);
    }
  }
  if (net_terminals.empty()) {
    return;
  }

  std::vector<NetSeamState> net_seams;
  std::vector<std::vector<IncidentSeam>> term_seams(net_terminals.size());
  for (const auto& seam : seams) {
    const auto it_a = term_to_local_idx.find(seam.term_a);
    if (it_a == term_to_local_idx.end()) {
      continue;
    }
    const auto it_b = term_to_local_idx.find(seam.term_b);
    if (it_b == term_to_local_idx.end()) {
      continue;
    }
    const int64_t mid_along = std::midpoint(seam.ov_lo, seam.ov_hi);
    const Point seam_pt = seam.is_vertical
                              ? Point{narrowToInt32(seam.coord, "seam.x"), narrowToInt32(mid_along, "seam.y")}
                              : Point{narrowToInt32(mid_along, "seam.x"), narrowToInt32(seam.coord, "seam.y")};
    const std::size_t ns_idx = net_seams.size();
    net_seams.push_back(NetSeamState{&seam, seam_pt, kInvalidNode, false, false, std::nullopt, std::nullopt});

    const double ov_w = static_cast<double>(seam.ov_hi - seam.ov_lo);
    const double local_mid_a = 0.5 * (seam.ov_local_lo_a + seam.ov_local_hi_a);
    const double local_mid_b = 0.5 * (seam.ov_local_lo_b + seam.ov_local_hi_b);
    term_seams[it_a->second].push_back(IncidentSeam{ns_idx, seam.side_a, seam.layer_id, seam.layer_name, ov_w,
                                                    seam.ov_local_lo_a, seam.ov_local_hi_a, local_mid_a});
    term_seams[it_b->second].push_back(IncidentSeam{ns_idx, seam.side_b, seam.layer_id, seam.layer_name, ov_w,
                                                    seam.ov_local_lo_b, seam.ov_local_hi_b, local_mid_b});
  }

  const auto ploc_assignments = assignPlocSources(design, terminals, inst_bboxes, net, net_terminals, net_seams, context);
  const auto def_landings = collectDefLandings(design, terminals, net, net_terminals, context);

  std::vector<bool> passive_needs_hub(net_terminals.size(), false);
  for (const auto& assign : ploc_assignments) {
    if (!assign.on_shared_seam) {
      passive_needs_hub[assign.local_idx] = true;
    }
  }
  for (std::size_t local_idx = 0; local_idx < net_terminals.size(); ++local_idx) {
    if (!def_landings[local_idx].empty()) {
      passive_needs_hub[local_idx] = true;
    }
  }

  std::vector<std::size_t> term_hub_node(net_terminals.size(), kInvalidNode);
  std::vector<std::size_t> wire_candidates;
  for (std::size_t local_idx = 0; local_idx < net_terminals.size(); ++local_idx) {
    const auto& term = terminals[net_terminals[local_idx]];
    const auto& inst = design.io_instances[term.inst_idx];
    const auto& mpin = *term.master_pin;
    const auto& inc = term_seams[local_idx];

    if (inst.role == IOMasterRole::kSpacer) {
      buildSpacerEdges(net, technology, temperature_c, term.id, inst, mpin, inc, passive_needs_hub[local_idx],
                       term_hub_node[local_idx], net_seams, context, wire_candidates);
    } else if (inst.role == IOMasterRole::kCorner) {
      buildCornerEdges(technology, temperature_c, term.id, inst, mpin, inc, passive_needs_hub[local_idx],
                       term_hub_node[local_idx], net_seams, context);
    } else {
      buildPadEdges(net, technology, temperature_c, term, inst, mpin, inc, term_hub_node[local_idx], net_seams, context,
                    wire_candidates);
    }
  }

  attachPlocSources(design, terminals, net, technology, temperature_c, net_terminals, term_hub_node, ploc_assignments,
                    net_seams, context);
  stitchDefConnections(design, terminals, net, technology, temperature_c, net_terminals, term_hub_node, def_landings,
                       net_seams, context);
}

IORingBuilder::IORingBuilder(const Design& design) : _impl(std::make_unique<Impl>(design))
{
  _impl->buildTopology();
}

IORingBuilder::~IORingBuilder() = default;
IORingBuilder::IORingBuilder(IORingBuilder&&) noexcept = default;
IORingBuilder& IORingBuilder::operator=(IORingBuilder&&) noexcept = default;

bool IORingBuilder::empty() const
{
  return !_impl || _impl->terminals.empty();
}

const std::unordered_set<uint64_t>& IORingBuilder::managedInstances() const
{
  return _impl->managed_instances;
}

void IORingBuilder::validate(const std::vector<PowerSource>& sources) const
{
  if (empty()) {
    return;
  }
  _impl->validateCrossNetOverlaps();
  _impl->validatePlocCrossNetShorts(sources);
  _impl->validateRingContinuity();
}

void IORingBuilder::assembleNet(const PhysicalNet& net, const Technology& technology, double temperature_c,
                                IOGridContext& context) const
{
  if (empty()) {
    return;
  }
  _impl->assembleNet(net, technology, temperature_c, context);
}

}  // namespace iemir
