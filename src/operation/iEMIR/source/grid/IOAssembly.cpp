// SPDX-License-Identifier: MulanPSL-2.0
#include "IOAssembly.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "SupplyBinding.hpp"

namespace iemir {
namespace {

constexpr double kOverlapMinDbu = 0.5;
constexpr double kOverlapMinAreaDbu2 = 0.25;
constexpr double kPointTolDbu = 0.5;
constexpr double kMinStitchResistanceOhm = 1.e-6;

struct ChipPort
{
  std::size_t inst_idx = 0;
  std::size_t tile_id = 0;
  std::size_t cond_id = 0;
  int32_t layer_id = -1;
  std::string layer_name;
  int normal_sign = 0;  // +1 or -1 along the perpendicular axis
  double coord = 0.0;   // Constant X (for vertical ports) or constant Y (for horizontal ports)
  double lo = 0.0;
  double hi = 0.0;
  bool horiz_in_local = false;  // True when port was Top/Bottom (horizontal interface in local frame)
};

Rect wireSegmentRect(const WireSegment& seg)
{
  const int32_t half_w = seg.width / 2;
  const bool horiz = seg.start.y == seg.end.y;
  const int32_t min_x = std::min(seg.start.x, seg.end.x);
  const int32_t max_x = std::max(seg.start.x, seg.end.x);
  const int32_t min_y = std::min(seg.start.y, seg.end.y);
  const int32_t max_y = std::max(seg.start.y, seg.end.y);
  if (horiz) {
    return Rect{min_x, min_y - half_w, max_x, max_y + half_w};
  }
  return Rect{min_x - half_w, min_y, max_x + half_w, max_y};
}

void addContactBridgeEdge(NetGrid& net_grid, const Technology& technology, double temperature_c,
                          std::size_t first_node, std::size_t second_node, int32_t layer_id,
                          const std::string& layer_name, double eff_width_dbu)
{
  if (first_node == second_node) {
    return;
  }
  const MetalRule* rule = technology.findMetal(layer_name);
  const double r_per_sq = (rule != nullptr && rule->resistance_per_square > 0.0)
                              ? rule->resistancePerSquareAt(temperature_c)
                              : 0.1;
  const Point& p0 = net_grid.nodes[first_node].location;
  const Point& p1 = net_grid.nodes[second_node].location;
  const double dist = std::hypot(static_cast<double>(p1.x) - p0.x, static_cast<double>(p1.y) - p0.y);
  const double width = std::max(eff_width_dbu, 1.0);
  const double resistance = std::max(kMinStitchResistanceOhm, r_per_sq * dist / width);

  GridEdge edge;
  edge.id = net_grid.edges.size();
  edge.kind = EdgeKind::kWire;
  edge.first_node = first_node;
  edge.second_node = second_node;
  edge.resistance_ohm = resistance;
  edge.em_checkable = false;
  edge.wire = WireGeometry{
      layer_id,
      layer_name,
      std::max<int32_t>(1, static_cast<int32_t>(std::llround(width))),
      std::max<int32_t>(1, static_cast<int32_t>(std::llround(dist))),
  };
  net_grid.edges.push_back(std::move(edge));
}

}  // namespace

IOAssembly IOAssembly::build(const Design& design, const Technology& technology, double temperature_c,
                             const std::map<std::string, RawMasterGeometry>& master_geometries,
                             const std::set<std::string>& sourced_nets)
{
  IOAssembly assembly;
  if (master_geometries.empty() || design.io_instances.empty()) {
    return assembly;
  }

  // 1. Build one cached MasterNetwork per unique extracted IO master.
  static const std::vector<LocalPinRect> kEmptyPins;
  for (const auto& [master_name, raw] : master_geometries) {
    const auto pin_it = design.io_master_pins.find(master_name);
    const auto& local_pins = (pin_it != design.io_master_pins.end()) ? pin_it->second : kEmptyPins;
    assembly._masters.emplace(master_name, buildMasterNetwork(raw, local_pins, design, technology, temperature_c));
  }

  // 2. Map placed IO instances to their MasterNetworks and allocate flat global conductor IDs.
  const std::size_t inst_count = design.io_instances.size();
  assembly._inst_masters.assign(inst_count, nullptr);
  assembly._inst_bboxes.resize(inst_count);
  assembly._inst_cond_offset.assign(inst_count, 0);

  std::size_t total_conductors = 0;
  for (std::size_t idx = 0; idx < inst_count; ++idx) {
    const auto& inst = design.io_instances[idx];
    assembly._inst_bboxes[idx] = transformLocalRect(Rect{0, 0, inst.master_width, inst.master_height}, inst);
    assembly._inst_cond_offset[idx] = total_conductors;
    const auto it = assembly._masters.find(inst.master_name);
    if (it != assembly._masters.end()) {
      assembly._inst_masters[idx] = &it->second;
      total_conductors += it->second.conductor_count;
    }
  }
  if (total_conductors == 0) {
    return assembly;
  }

  // 3. Transform boundary ports to chip coordinates and find all positive-overlap abutting seams.
  std::map<std::pair<std::string, int64_t>, std::vector<ChipPort>> vertical_pos;
  std::map<std::pair<std::string, int64_t>, std::vector<ChipPort>> vertical_neg;
  std::map<std::pair<std::string, int64_t>, std::vector<ChipPort>> horizontal_pos;
  std::map<std::pair<std::string, int64_t>, std::vector<ChipPort>> horizontal_neg;

  for (std::size_t idx = 0; idx < inst_count; ++idx) {
    const MasterNetwork* master = assembly._inst_masters[idx];
    if (master == nullptr) {
      continue;
    }
    const auto& inst = design.io_instances[idx];
    const double w = static_cast<double>(inst.master_width);
    const double h = static_cast<double>(inst.master_height);
    for (const auto& port : master->boundary_ports) {
      PointD lp0{};
      PointD lp1{};
      int lnx = 0;
      int lny = 0;
      bool horiz_local = false;
      switch (port.side) {
        case BoundarySide::kLeft:
          lp0 = {0.0, port.lo};
          lp1 = {0.0, port.hi};
          lnx = -1;
          horiz_local = false;
          break;
        case BoundarySide::kRight:
          lp0 = {w, port.lo};
          lp1 = {w, port.hi};
          lnx = 1;
          horiz_local = false;
          break;
        case BoundarySide::kBottom:
          lp0 = {port.lo, 0.0};
          lp1 = {port.hi, 0.0};
          lny = -1;
          horiz_local = true;
          break;
        case BoundarySide::kTop:
          lp0 = {port.lo, h};
          lp1 = {port.hi, h};
          lny = 1;
          horiz_local = true;
          break;
      }
      const PointD cp0 = transformLocalPointD(lp0, inst);
      const PointD cp1 = transformLocalPointD(lp1, inst);
      const auto [nx, ny] = transformLocalNormal(lnx, lny, inst.orient);

      if (nx != 0 && ny == 0) {
        const double x_mid = 0.5 * (cp0.x + cp1.x);
        const int64_t x_key = std::llround(x_mid);
        ChipPort cp{idx, port.tile_id, port.conductor_id, port.layer_id, port.layer_name,
                    nx, x_mid, std::min(cp0.y, cp1.y), std::max(cp0.y, cp1.y), horiz_local};
        if (nx > 0) {
          vertical_pos[{port.layer_name, x_key}].push_back(std::move(cp));
        } else {
          vertical_neg[{port.layer_name, x_key}].push_back(std::move(cp));
        }
      } else if (ny != 0 && nx == 0) {
        const double y_mid = 0.5 * (cp0.y + cp1.y);
        const int64_t y_key = std::llround(y_mid);
        ChipPort cp{idx, port.tile_id, port.conductor_id, port.layer_id, port.layer_name,
                    ny, y_mid, std::min(cp0.x, cp1.x), std::max(cp0.x, cp1.x), horiz_local};
        if (ny > 0) {
          horizontal_pos[{port.layer_name, y_key}].push_back(std::move(cp));
        } else {
          horizontal_neg[{port.layer_name, y_key}].push_back(std::move(cp));
        }
      }
    }
  }

  auto matchPortBuckets = [&](auto& pos_map, auto& neg_map, bool is_vertical_seam) {
    auto sortBucket = [](std::vector<ChipPort>& list) {
      std::sort(list.begin(), list.end(), [](const ChipPort& a, const ChipPort& b) {
        if (a.lo != b.lo) {
          return a.lo < b.lo;
        }
        if (a.inst_idx != b.inst_idx) {
          return a.inst_idx < b.inst_idx;
        }
        return a.tile_id < b.tile_id;
      });
    };
    for (auto& [key, pos_list] : pos_map) {
      auto neg_it = neg_map.find(key);
      if (neg_it == neg_map.end()) {
        continue;
      }
      auto& neg_list = neg_it->second;
      sortBucket(pos_list);
      sortBucket(neg_list);
      std::size_t j_start = 0;
      for (const auto& a : pos_list) {
        while (j_start < neg_list.size() && neg_list[j_start].hi <= a.lo + kOverlapMinDbu) {
          ++j_start;
        }
        for (std::size_t j = j_start; j < neg_list.size() && neg_list[j].lo < a.hi - kOverlapMinDbu; ++j) {
          const auto& b = neg_list[j];
          if (a.inst_idx == b.inst_idx) {
            continue;
          }
          const double ov_lo = std::max(a.lo, b.lo);
          const double ov_hi = std::min(a.hi, b.hi);
          const double ov = ov_hi - ov_lo;
          if (ov <= kOverlapMinDbu) {
            continue;
          }
          const double mid_axis = 0.5 * (ov_lo + ov_hi);
          const PointD seam_mid = is_vertical_seam ? PointD{0.5 * (a.coord + b.coord), mid_axis}
                                                   : PointD{mid_axis, 0.5 * (a.coord + b.coord)};
          assembly._seam_links.push_back(SeamLink{
              a.inst_idx,
              a.tile_id,
              a.cond_id,
              b.inst_idx,
              b.tile_id,
              b.cond_id,
              a.layer_id,
              a.layer_name,
              ov,
              seam_mid,
              a.horiz_in_local,
              b.horiz_in_local,
          });
        }
      }
    }
  };
  matchPortBuckets(vertical_pos, vertical_neg, true);
  matchPortBuckets(horizontal_pos, horizontal_neg, false);

  // 4. Bind conductors to actual DEF PG nets via PGConnectivityIndex and detect intra-master [CROSS_NET_SHORT].
  // Note: master->pin_bindings only contains LEF USE POWER / USE GROUND pins, so any DEF special-net
  // connection on these pins (even a swapped POWER-pin-to-GROUND-net hookup where is_pg_use==false)
  // MUST be bound so swapped PG shorts are never silently skipped.
  const PGConnectivityIndex conn = buildPGConnectivityIndex(design);
  std::vector<std::string> direct_net(total_conductors);
  std::vector<std::string> direct_pin(total_conductors);

  for (std::size_t idx = 0; idx < inst_count; ++idx) {
    const MasterNetwork* master = assembly._inst_masters[idx];
    if (master == nullptr) {
      continue;
    }
    const auto& inst = design.io_instances[idx];
    const std::size_t offset = assembly._inst_cond_offset[idx];
    for (const auto& [pin_name, pin_binding] : master->pin_bindings) {
      const PGPinBinding* def_binding = conn.findPin(PinKey{inst.instance_id, pin_name});
      if (def_binding == nullptr) {
        continue;
      }
      if (pin_binding.conductor_ids.empty() && sourced_nets.contains(def_binding->net_name)) {
        throw std::runtime_error("[RING_OPEN] IO instance " + design.formatInstance(inst.instance_id)
                                 + " declares DEF PG pin '" + pin_name + "' on net '" + def_binding->net_name
                                 + "' but extracted GDS has no metal overlapping that pin");
      }
      for (std::size_t cid : pin_binding.conductor_ids) {
        const std::size_t gid = offset + cid;
        if (direct_net[gid].empty()) {
          direct_net[gid] = def_binding->net_name;
          direct_pin[gid] = pin_name;
        } else if (direct_net[gid] != def_binding->net_name) {
          throw std::runtime_error("[CROSS_NET_SHORT] Intra-master GDS conductor short in "
                                   + design.formatInstance(inst.instance_id) + ": pins '" + direct_pin[gid]
                                   + "' (DEF net '" + direct_net[gid] + "') and '" + pin_name + "' (DEF net '"
                                   + def_binding->net_name + "') share the same extracted metal/via conductor");
        }
      }
    }
  }

  // 5. Propagate net ownership across stitched abutting seams and detect inter-instance [CROSS_NET_SHORT].
  DisjointSet dsu(total_conductors);
  for (const auto& link : assembly._seam_links) {
    const std::size_t ga = assembly._inst_cond_offset[link.inst_a] + link.cond_a;
    const std::size_t gb = assembly._inst_cond_offset[link.inst_b] + link.cond_b;
    if (!direct_net[ga].empty() && !direct_net[gb].empty() && direct_net[ga] != direct_net[gb]) {
      throw std::runtime_error("[CROSS_NET_SHORT] Inter-instance IO-ring metal short on layer " + link.layer_name
                               + " between " + design.formatInstance(design.io_instances[link.inst_a].instance_id)
                               + " (net '" + direct_net[ga] + "') and "
                               + design.formatInstance(design.io_instances[link.inst_b].instance_id) + " (net '"
                               + direct_net[gb] + "')");
    }
    dsu.unite(ga, gb);
  }

  std::unordered_map<std::size_t, std::pair<std::string, std::size_t>> root_net;
  for (std::size_t idx = 0; idx < inst_count; ++idx) {
    const MasterNetwork* master = assembly._inst_masters[idx];
    if (master == nullptr) {
      continue;
    }
    const std::size_t offset = assembly._inst_cond_offset[idx];
    for (std::size_t cid = 0; cid < master->conductor_count; ++cid) {
      const std::size_t gid = offset + cid;
      if (direct_net[gid].empty()) {
        continue;
      }
      const std::size_t root = dsu.find(gid);
      auto [it, inserted] = root_net.emplace(root, std::make_pair(direct_net[gid], idx));
      if (!inserted && it->second.first != direct_net[gid]) {
        throw std::runtime_error("[CROSS_NET_SHORT] Connected IO-ring conductor component shorts DEF net '"
                                 + it->second.first + "' ("
                                 + design.formatInstance(design.io_instances[it->second.second].instance_id)
                                 + ") to DEF net '" + direct_net[gid] + "' ("
                                 + design.formatInstance(design.io_instances[idx].instance_id) + ")");
      }
    }
  }

  assembly._cond_net.resize(total_conductors);
  for (std::size_t gid = 0; gid < total_conductors; ++gid) {
    const auto it = root_net.find(dsu.find(gid));
    if (it != root_net.end()) {
      assembly._cond_net[gid] = it->second.first;
    }
  }

  // 6. Independent per-net IO-ring continuity check ([RING_OPEN]).
  std::map<std::string, std::map<std::size_t, std::vector<std::size_t>>> net_components;
  for (std::size_t idx = 0; idx < inst_count; ++idx) {
    const MasterNetwork* master = assembly._inst_masters[idx];
    if (master == nullptr) {
      continue;
    }
    const std::size_t offset = assembly._inst_cond_offset[idx];
    for (std::size_t cid = 0; cid < master->conductor_count; ++cid) {
      const std::size_t gid = offset + cid;
      const std::string& net_name = assembly._cond_net[gid];
      if (net_name.empty() || !sourced_nets.contains(net_name)) {
        continue;
      }
      net_components[net_name][dsu.find(gid)].push_back(idx);
    }
  }

  for (const auto& [net_name, comps] : net_components) {
    if (comps.size() <= 1) {
      continue;
    }
    std::ostringstream msg;
    msg << "[RING_OPEN] IO-ring conductor network for net '" << net_name << "' is disconnected into " << comps.size()
        << " isolated components (";
    std::size_t shown = 0;
    for (const auto& [root, inst_indices] : comps) {
      if (shown > 0) {
        msg << "; ";
      }
      if (shown >= 5) {
        msg << "...";
        break;
      }
      std::set<std::size_t> unique_insts(inst_indices.begin(), inst_indices.end());
      const std::size_t sample_idx = *unique_insts.begin();
      msg << "component " << (shown + 1) << ": " << unique_insts.size() << " IO instance(s), e.g. "
          << design.formatInstance(design.io_instances[sample_idx].instance_id);
      ++shown;
    }
    msg << ")";
    throw std::runtime_error(msg.str());
  }

  return assembly;
}

IOAssemblyStats IOAssembly::stats() const
{
  std::size_t placed = 0;
  for (const auto* m : _inst_masters) {
    if (m != nullptr) {
      ++placed;
    }
  }
  return IOAssemblyStats{_masters.size(), placed, _seam_links.size()};
}

void IOAssembly::assembleNet(const PhysicalNet& phys_net, const Design& design, const Technology& technology,
                             double temperature_c, const detail::WireSpatialIndex& wire_index,
                             const detail::ViaSpatialIndex& via_index, const std::vector<PowerSource>& sources,
                             NetGrid& net_grid, detail::NetBuildScratch& scratch,
                             std::vector<SourceContactRecord>& source_records, std::vector<bool>& handled_sources,
                             IOAssemblyNetContext& ctx) const
{
  if (empty()) {
    return;
  }

  const std::size_t inst_count = design.io_instances.size();

  // 1. Instantiate all tiles and internal wire/via branches for conductors belonging to phys_net.name.
  for (std::size_t idx = 0; idx < inst_count; ++idx) {
    const MasterNetwork* master = _inst_masters[idx];
    if (master == nullptr) {
      continue;
    }
    const auto& inst = design.io_instances[idx];
    const std::size_t offset = _inst_cond_offset[idx];
    bool inst_has_net = false;

    for (std::size_t cid = 0; cid < master->conductor_count; ++cid) {
      if (_cond_net[offset + cid] != phys_net.name) {
        continue;
      }
      inst_has_net = true;
      for (std::size_t tid : master->conductor_tiles[cid]) {
        const MasterTile& tile = master->tiles[tid];
        const Point chip_pt = transformLocalPoint(tile.center, inst);
        const std::size_t node_id = net_grid.nodes.size();
        net_grid.nodes.push_back(GridNode{node_id, tile.layer_id, chip_pt, false});
        ctx.tile_to_node.emplace(std::make_pair(idx, tid), node_id);
      }
    }
    if (!inst_has_net) {
      continue;
    }

    for (const auto& branch : master->branches) {
      const std::size_t cid = master->tiles[branch.first_tile].conductor_id;
      if (_cond_net[offset + cid] != phys_net.name) {
        continue;
      }
      const std::size_t n0 = ctx.tile_to_node.at({idx, branch.first_tile});
      const std::size_t n1 = ctx.tile_to_node.at({idx, branch.second_tile});
      if (n0 == n1) {
        continue;
      }
      GridEdge edge;
      edge.id = net_grid.edges.size();
      edge.kind = branch.kind;
      edge.first_node = n0;
      edge.second_node = n1;
      edge.resistance_ohm = branch.resistance_ohm;
      edge.em_checkable = branch.em_checkable;
      if (branch.kind == EdgeKind::kWire) {
        edge.wire = WireGeometry{branch.layer_id, branch.layer_name, branch.width_dbu, branch.length_dbu};
      } else {
        const Point chip_via_center = transformLocalPoint(branch.via_center, inst);
        const Rect local_abs_box{
            branch.via_center.x + branch.cut_box.low_x,
            branch.via_center.y + branch.cut_box.low_y,
            branch.via_center.x + branch.cut_box.high_x,
            branch.via_center.y + branch.cut_box.high_y,
        };
        const Rect chip_abs_box = transformLocalRect(local_abs_box, inst);
        const Rect chip_rel_box{
            chip_abs_box.low_x - chip_via_center.x,
            chip_abs_box.low_y - chip_via_center.y,
            chip_abs_box.high_x - chip_via_center.x,
            chip_abs_box.high_y - chip_via_center.y,
        };
        edge.via = ViaGeometry{
            "IO_" + branch.cut_layer_name,
            branch.bottom_layer_name,
            branch.cut_layer_name,
            chip_via_center,
            branch.cut_count,
            branch.cut_area_um2,
            chip_rel_box,
        };
      }
      net_grid.edges.push_back(std::move(edge));
    }
  }

  // 2. Add inter-instance abutting seam edges for phys_net.name using the shared halfBranchSquares() model
  // so slanted (45-degree) strips across seams get the exact same resistance as internal branches.
  for (const auto& link : _seam_links) {
    const std::size_t ga = _inst_cond_offset[link.inst_a] + link.cond_a;
    const std::size_t gb = _inst_cond_offset[link.inst_b] + link.cond_b;
    if (_cond_net[ga] != phys_net.name || _cond_net[gb] != phys_net.name) {
      continue;
    }
    const std::size_t n0 = ctx.tile_to_node.at({link.inst_a, link.tile_a});
    const std::size_t n1 = ctx.tile_to_node.at({link.inst_b, link.tile_b});
    if (n0 == n1) {
      continue;
    }
    const MetalRule* rule = technology.findMetal(link.layer_name);
    if (rule == nullptr || rule->resistance_per_square <= 0.0) {
      throw std::runtime_error("The technology file has no sheet resistance for IO seam layer " + link.layer_name + "!");
    }
    const double r_per_sq = rule->resistancePerSquareAt(temperature_c);
    const MasterTile& tile_a = _inst_masters[link.inst_a]->tiles[link.tile_a];
    const MasterTile& tile_b = _inst_masters[link.inst_b]->tiles[link.tile_b];
    const PointD local_if_a = inverseTransformPointD(link.chip_if_mid, design.io_instances[link.inst_a]);
    const PointD local_if_b = inverseTransformPointD(link.chip_if_mid, design.io_instances[link.inst_b]);
    const double squares = halfBranchSquares(tile_a, local_if_a.x, local_if_a.y, link.overlap_dbu, link.horiz_in_a)
                           + halfBranchSquares(tile_b, local_if_b.x, local_if_b.y, link.overlap_dbu, link.horiz_in_b);
    const double resistance = std::max(kMinStitchResistanceOhm, r_per_sq * squares);
    const Point& p0 = net_grid.nodes[n0].location;
    const Point& p1 = net_grid.nodes[n1].location;
    const double dist = std::hypot(static_cast<double>(p1.x) - p0.x, static_cast<double>(p1.y) - p0.y);

    double em_w = link.overlap_dbu;
    if ((!tile_a.isRectangular() || !tile_b.isRectangular()) && dist > 1.e-6) {
      const double d_perp = link.horiz_in_a ? std::abs(local_if_a.y - tile_a.cy) : std::abs(local_if_a.x - tile_a.cx);
      const double d_tot = std::hypot(local_if_a.x - tile_a.cx, local_if_a.y - tile_a.cy);
      if (d_tot > 1.e-6) {
        em_w = std::max(1.0, link.overlap_dbu * d_perp / d_tot);
      }
    }

    GridEdge edge;
    edge.id = net_grid.edges.size();
    edge.kind = EdgeKind::kWire;
    edge.first_node = n0;
    edge.second_node = n1;
    edge.resistance_ohm = resistance;
    edge.em_checkable = true;
    edge.wire = WireGeometry{
        link.layer_id,
        link.layer_name,
        std::max<int32_t>(1, static_cast<int32_t>(std::llround(em_w))),
        std::max<int32_t>(1, static_cast<int32_t>(std::llround(dist))),
    };
    net_grid.edges.push_back(std::move(edge));
  }

  // 3. Spatial-indexed DEF wire overlap check ([CROSS_NET_SHORT]) and covered-span collection.
  // Query WireSpatialIndex per (IO instance, metal layer) instead of scanning all DEF wires.
  std::vector<std::size_t> candidate_wires;
  std::vector<std::size_t> candidate_tiles;
  for (std::size_t idx = 0; idx < inst_count; ++idx) {
    const MasterNetwork* master = _inst_masters[idx];
    if (master == nullptr) {
      continue;
    }
    const auto& inst = design.io_instances[idx];
    const Rect& inst_bbox = _inst_bboxes[idx];
    const std::size_t offset = _inst_cond_offset[idx];

    for (const auto& [layer_name, layer_id] : master->layer_ids) {
      if (layer_id < 0) {
        continue;
      }
      wire_index.queryBox(layer_id, inst_bbox.low_x, inst_bbox.low_y, inst_bbox.high_x, inst_bbox.high_y,
                          candidate_wires);
      for (std::size_t seg_idx : candidate_wires) {
        const WireSegment& seg = phys_net.wires[seg_idx];
        const Rect seg_rect = wireSegmentRect(seg);
        const Rect local_seg = inverseTransformRect(seg_rect, inst);
        const bool seg_horiz = seg.start.y == seg.end.y;
        const int32_t seg_axis_lo = seg_horiz ? std::min(seg.start.x, seg.end.x) : std::min(seg.start.y, seg.end.y);
        const int32_t seg_axis_hi = seg_horiz ? std::max(seg.start.x, seg.end.x) : std::max(seg.start.y, seg.end.y);

        master->queryLayerBox(layer_name, local_seg, candidate_tiles);
        for (std::size_t tid : candidate_tiles) {
          const MasterTile& tile = master->tiles[tid];
          const TileOverlapResult ov = exactTileRectOverlap(tile, local_seg);
          if (ov.area_dbu2 <= kOverlapMinAreaDbu2) {
            continue;
          }
          const std::string& tile_net = _cond_net[offset + tile.conductor_id];
          if (tile_net.empty()) {
            continue;
          }
          if (tile_net != phys_net.name) {
            throw std::runtime_error("[CROSS_NET_SHORT] DEF wire on net '" + phys_net.name + "' layer "
                                     + seg.layer_name + " overlaps IO-ring metal of net '" + tile_net + "' inside "
                                     + design.formatInstance(inst.instance_id));
          }

          const PointD c0 = transformLocalPointD(PointD{ov.min_x, ov.min_y}, inst);
          const PointD c1 = transformLocalPointD(PointD{ov.max_x, ov.max_y}, inst);
          const int32_t cov_lo = std::clamp(static_cast<int32_t>(std::llround(seg_horiz ? std::min(c0.x, c1.x)
                                                                                        : std::min(c0.y, c1.y))),
                                            seg_axis_lo, seg_axis_hi);
          const int32_t cov_hi = std::clamp(static_cast<int32_t>(std::llround(seg_horiz ? std::max(c0.x, c1.x)
                                                                                        : std::max(c0.y, c1.y))),
                                            seg_axis_lo, seg_axis_hi);
          const std::size_t io_node = ctx.tile_to_node.at({idx, tid});
          const double tile_w_eff = std::max(1.0, std::min(static_cast<double>(seg.width),
                                                           std::max(tile.averageWidth(), tile.height())));
          ctx.wire_covered_tiles[seg_idx].push_back(IOAssemblyNetContext::CoveredTileSpan{
              cov_lo,
              cov_hi,
              io_node,
              tile_w_eff,
          });
        }
      }
    }
  }

  // Merge covered longitudinal intervals per wire segment and stitch ONLY at merged entry/exit
  // boundary points (avoiding parallel double-conductance bridges across internal GDS tile seams).
  for (auto& [seg_idx, spans] : ctx.wire_covered_tiles) {
    if (spans.empty()) {
      continue;
    }
    const WireSegment& seg = phys_net.wires[seg_idx];
    const bool seg_horiz = seg.start.y == seg.end.y;
    std::sort(spans.begin(), spans.end(), [](const auto& a, const auto& b) {
      if (a.lo != b.lo) {
        return a.lo < b.lo;
      }
      return a.hi < b.hi;
    });

    auto& merged = scratch.gds_covered_intervals[seg_idx];
    struct MergedBoundary
    {
      int32_t lo = 0;
      int32_t hi = 0;
      std::size_t lo_io_node = 0;
      double lo_w = 0.0;
      std::size_t hi_io_node = 0;
      double hi_w = 0.0;
    };
    std::vector<MergedBoundary> merged_bounds;
    for (const auto& s : spans) {
      if (merged_bounds.empty() || s.lo > merged_bounds.back().hi + 1) {
        merged_bounds.push_back(MergedBoundary{s.lo, s.hi, s.io_node, s.tile_width_dbu, s.io_node, s.tile_width_dbu});
      } else if (s.hi > merged_bounds.back().hi) {
        merged_bounds.back().hi = s.hi;
        merged_bounds.back().hi_io_node = s.io_node;
        merged_bounds.back().hi_w = s.tile_width_dbu;
      }
    }

    auto makeSegPoint = [&](int32_t axis_coord) -> Point {
      return seg_horiz ? Point{axis_coord, seg.start.y} : Point{seg.start.x, axis_coord};
    };

    for (const auto& mb : merged_bounds) {
      merged.emplace_back(mb.lo, mb.hi);
      const std::size_t n_lo = detail::getOrCreateNode(net_grid, scratch, seg.layer_id, makeSegPoint(mb.lo), false);
      detail::appendSegmentNode(scratch, seg_idx, n_lo);
      addContactBridgeEdge(net_grid, technology, temperature_c, n_lo, mb.lo_io_node, seg.layer_id, seg.layer_name,
                           mb.lo_w);
      if (mb.hi > mb.lo) {
        const std::size_t n_hi = detail::getOrCreateNode(net_grid, scratch, seg.layer_id, makeSegPoint(mb.hi), false);
        detail::appendSegmentNode(scratch, seg_idx, n_hi);
        addContactBridgeEdge(net_grid, technology, temperature_c, n_hi, mb.hi_io_node, seg.layer_id, seg.layer_name,
                             mb.hi_w);
      }
    }
  }

  // 4. Spatial-indexed DEF via landing overlap check ([CROSS_NET_SHORT] across ALL IO instances) & stitching.
  std::vector<std::size_t> candidate_vias;
  std::vector<detail::Box64> landing_boxes;
  for (std::size_t idx = 0; idx < inst_count; ++idx) {
    const MasterNetwork* master = _inst_masters[idx];
    if (master == nullptr) {
      continue;
    }
    const auto& inst = design.io_instances[idx];
    const Rect& inst_bbox = _inst_bboxes[idx];
    const std::size_t offset = _inst_cond_offset[idx];

    for (const auto& [layer_name, layer_id] : master->layer_ids) {
      if (layer_id < 0) {
        continue;
      }
      via_index.queryBox(layer_id, inst_bbox.low_x, inst_bbox.low_y, inst_bbox.high_x, inst_bbox.high_y,
                         candidate_vias);
      for (std::size_t via_idx : candidate_vias) {
        const PhysicalVia& via = phys_net.vias[via_idx];
        auto processViaSide = [&](bool is_top, std::size_t via_node) {
          detail::collectViaLandingBoxes(via, is_top, landing_boxes);
          for (const detail::Box64& lbox : landing_boxes) {
            const Rect chip_lrect{
                static_cast<int32_t>(lbox.min_x),
                static_cast<int32_t>(lbox.min_y),
                static_cast<int32_t>(lbox.max_x),
                static_cast<int32_t>(lbox.max_y),
            };
            const Rect local_lrect = inverseTransformRect(chip_lrect, inst);
            master->queryLayerBox(layer_name, local_lrect, candidate_tiles);
            double best_area = 0.0;
            std::size_t best_same_net_tid = 0;
            for (std::size_t tid : candidate_tiles) {
              const MasterTile& tile = master->tiles[tid];
              const TileOverlapResult ov = exactTileRectOverlap(tile, local_lrect);
              if (ov.area_dbu2 <= kOverlapMinAreaDbu2) {
                continue;
              }
              const std::string& tile_net = _cond_net[offset + tile.conductor_id];
              if (tile_net.empty()) {
                continue;
              }
              if (tile_net != phys_net.name) {
                throw std::runtime_error("[CROSS_NET_SHORT] DEF via '" + via.name + "' on net '" + phys_net.name
                                         + "' layer " + layer_name + " lands on IO-ring metal of net '" + tile_net
                                         + "' inside " + design.formatInstance(inst.instance_id));
              }
              if (ov.area_dbu2 > best_area) {
                best_area = ov.area_dbu2;
                best_same_net_tid = tid;
              }
            }
            if (best_area > kOverlapMinAreaDbu2) {
              const std::size_t io_node = ctx.tile_to_node.at({idx, best_same_net_tid});
              const double eff_w = std::max(1.0, static_cast<double>(std::max(lbox.max_x - lbox.min_x,
                                                                              lbox.max_y - lbox.min_y)));
              addContactBridgeEdge(net_grid, technology, temperature_c, via_node, io_node, layer_id, layer_name, eff_w);
            }
          }
        };
        if (via.bottom_layer_id == layer_id) {
          processViaSide(false, scratch.via_bottom_nodes[via_idx]);
        }
        if (via.top_layer_id == layer_id) {
          processViaSide(true, scratch.via_top_nodes[via_idx]);
        }
      }
    }
  }

  // 5. Attach PLOC sources that fall inside an IO-master GDS metal polygon.
  // All tiles belonging to the containing same-layer merged polygon are clamped as an
  // equipotential source electrode so current does not crowd artificially into one mesh node.
  for (std::size_t src_idx = 0; src_idx < sources.size(); ++src_idx) {
    const PowerSource& source = sources[src_idx];
    if (source.net_name != phys_net.name) {
      continue;
    }
    const PointD chip_pt{static_cast<double>(source.location.x), static_cast<double>(source.location.y)};
    bool matched_io_polygon = false;

    for (std::size_t idx = 0; idx < inst_count; ++idx) {
      const MasterNetwork* master = _inst_masters[idx];
      if (master == nullptr) {
        continue;
      }
      const Rect& bbox = _inst_bboxes[idx];
      if (source.location.x < bbox.low_x - 1 || source.location.x > bbox.high_x + 1
          || source.location.y < bbox.low_y - 1 || source.location.y > bbox.high_y + 1) {
        continue;
      }
      const auto& inst = design.io_instances[idx];
      const PointD local_pt = inverseTransformPointD(chip_pt, inst);
      const Rect local_query{
          static_cast<int32_t>(std::floor(local_pt.x)) - 1,
          static_cast<int32_t>(std::floor(local_pt.y)) - 1,
          static_cast<int32_t>(std::ceil(local_pt.x)) + 1,
          static_cast<int32_t>(std::ceil(local_pt.y)) + 1,
      };
      const std::size_t offset = _inst_cond_offset[idx];

      master->queryLayerBox(source.layer_name, local_query, candidate_tiles);
      for (std::size_t tid : candidate_tiles) {
        const MasterTile& tile = master->tiles[tid];
        if (!tile.containsPoint(local_pt.x, local_pt.y, kPointTolDbu)) {
          continue;
        }
        const std::string& tile_net = _cond_net[offset + tile.conductor_id];
        if (tile_net.empty()) {
          continue;
        }
        if (tile_net != phys_net.name) {
          throw std::runtime_error("[CROSS_NET_SHORT] PLOC source '" + source.name + "' for net '" + phys_net.name
                                   + "' at " + source.layer_name + " (" + std::to_string(source.location.x) + ","
                                   + std::to_string(source.location.y) + ") DBU lands on IO metal of net '" + tile_net
                                   + "' inside " + design.formatInstance(inst.instance_id));
        }

        const auto poly_it = master->polygon_tiles.find({tile.layer_name, tile.polygon_id});
        if (poly_it != master->polygon_tiles.end()) {
          for (std::size_t ptid : poly_it->second) {
            const auto node_it = ctx.tile_to_node.find({idx, ptid});
            if (node_it != ctx.tile_to_node.end()) {
              net_grid.nodes[node_it->second].is_source = true;
              detail::markSourceNodeId(net_grid, scratch, node_it->second);
              ctx.source_electrode_nodes.insert(node_it->second);
            }
          }
        }
        const std::size_t primary_node = ctx.tile_to_node.at({idx, tile.id});
        net_grid.nodes[primary_node].is_source = true;
        detail::markSourceNodeId(net_grid, scratch, primary_node);
        ctx.source_electrode_nodes.insert(primary_node);

        const Point snapped = net_grid.nodes[primary_node].location;
        const double displacement = std::hypot(static_cast<double>(snapped.x) - source.location.x,
                                               static_cast<double>(snapped.y) - source.location.y);
        source_records.push_back(SourceContactRecord{
            source.name,
            phys_net.name,
            source.layer_name,
            source.location,
            primary_node,
            snapped,
            displacement,
            "io_pad_polygon",
            idx,
        });
        handled_sources[src_idx] = true;
        matched_io_polygon = true;
        break;
      }
      if (matched_io_polygon) {
        break;
      }
    }
  }
}

void IOAssembly::finalizeNetContacts(const PhysicalNet& phys_net, const Design& design, const Technology& technology,
                                     double temperature_c, const IOAssemblyNetContext& ctx, NetGrid& net_grid,
                                     detail::NetBuildScratch& scratch) const
{
  if (empty()) {
    return;
  }

  // 1. Stitch any intermediate DEF wire node (via/pin/crossing) that landed strictly inside a
  // GDS-covered interval directly to its covering GDS tile, so skipping duplicate DEF edges
  // inside covered intervals keeps every node electrically connected without parallel doubling.
  for (const auto& [seg_idx, tile_spans] : ctx.wire_covered_tiles) {
    const WireSegment& seg = phys_net.wires[seg_idx];
    const bool seg_horiz = seg.start.y == seg.end.y;
    const auto& merged = scratch.gds_covered_intervals[seg_idx];
    if (merged.empty()) {
      continue;
    }
    for (std::size_t node_id : scratch.segment_nodes[seg_idx]) {
      const Point& pt = net_grid.nodes[node_id].location;
      const int32_t axis = seg_horiz ? pt.x : pt.y;
      bool strictly_inside = false;
      for (const auto& [m_lo, m_hi] : merged) {
        if (axis > m_lo && axis < m_hi) {
          strictly_inside = true;
          break;
        }
      }
      if (!strictly_inside) {
        continue;
      }
      // Attach to the single GDS tile covering `axis` (nearest center if multiple cover).
      const IOAssemblyNetContext::CoveredTileSpan* best = nullptr;
      int64_t best_dist = std::numeric_limits<int64_t>::max();
      for (const auto& span : tile_spans) {
        if (axis >= span.lo && axis <= span.hi) {
          const int64_t mid = (static_cast<int64_t>(span.lo) + span.hi) / 2;
          const int64_t dist = std::abs(static_cast<int64_t>(axis) - mid);
          if (dist < best_dist) {
            best_dist = dist;
            best = &span;
          }
        }
      }
      if (best != nullptr) {
        addContactBridgeEdge(net_grid, technology, temperature_c, node_id, best->io_node, seg.layer_id, seg.layer_name,
                             best->tile_width_dbu);
      }
    }
  }

  // 2. Attach validated non-source GDS pin contacts for placed IO instances, and strictly scrub
  // source-electrode nodes from BOTH instance_pin_nodes and instance_nodes.
  // Never fall back to arbitrary remote conductor tiles if a pin's only terminal is clamped as a source.
  const std::size_t inst_count = design.io_instances.size();
  auto isSourceNode = [&](std::size_t nid) {
    return ctx.source_electrode_nodes.contains(nid) || net_grid.nodes[nid].is_source;
  };

  for (std::size_t idx = 0; idx < inst_count; ++idx) {
    const MasterNetwork* master = _inst_masters[idx];
    if (master == nullptr) {
      continue;
    }
    const auto& inst = design.io_instances[idx];
    const std::size_t offset = _inst_cond_offset[idx];

    for (const auto& [pin_name, pin_binding] : master->pin_bindings) {
      const PinKey pin_key{inst.instance_id, pin_name};
      const auto conn_it = phys_net.pin_connections.find(pin_key);
      if (conn_it == phys_net.pin_connections.end()) {
        continue;
      }

      std::vector<std::size_t> load_nodes;
      for (std::size_t tid : pin_binding.tile_ids) {
        const std::size_t cid = master->tiles[tid].conductor_id;
        if (_cond_net[offset + cid] != phys_net.name) {
          continue;
        }
        const auto node_it = ctx.tile_to_node.find({idx, tid});
        if (node_it == ctx.tile_to_node.end() || isSourceNode(node_it->second)) {
          continue;
        }
        load_nodes.push_back(node_it->second);
      }

      std::sort(load_nodes.begin(), load_nodes.end());
      load_nodes.erase(std::unique(load_nodes.begin(), load_nodes.end()), load_nodes.end());

      if (!load_nodes.empty()) {
        net_grid.instance_pin_nodes[pin_key] = load_nodes;
        auto& inst_nodes = net_grid.instance_nodes[inst.instance_id];
        inst_nodes.insert(inst_nodes.end(), load_nodes.begin(), load_nodes.end());
      } else if (auto pin_it = net_grid.instance_pin_nodes.find(pin_key); pin_it != net_grid.instance_pin_nodes.end()) {
        auto& list = pin_it->second;
        list.erase(std::remove_if(list.begin(), list.end(), isSourceNode), list.end());
        if (list.empty()) {
          net_grid.instance_pin_nodes.erase(pin_it);
        }
      }
    }

    if (auto it = net_grid.instance_nodes.find(inst.instance_id); it != net_grid.instance_nodes.end()) {
      auto& list = it->second;
      list.erase(std::remove_if(list.begin(), list.end(), isSourceNode), list.end());
      std::sort(list.begin(), list.end());
      list.erase(std::unique(list.begin(), list.end()), list.end());
      if (list.empty()) {
        net_grid.instance_nodes.erase(it);
      }
    }
  }

  connectDeviceLayerPins(phys_net, net_grid);
}

}  // namespace iemir
