// SPDX-License-Identifier: MulanPSL-2.0
#include "IORingInternal.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <map>
#include <numeric>
#include <set>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace iemir {
namespace {

using namespace io_detail;

struct ChipBoundaryInterval
{
  std::size_t inst_idx = 0;
  std::size_t terminal_id = 0;
  LocalSide local_side = LocalSide::kLeft;
  int32_t layer_id = -1;
  std::string layer_name;
  bool is_vertical = true;
  int64_t coord = 0;
  int normal_sign = 0;
  int64_t lo = 0;
  int64_t hi = 0;
};

struct DisjointSet
{
  std::vector<std::size_t> parent;

  explicit DisjointSet(std::size_t n) : parent(n) { std::iota(parent.begin(), parent.end(), 0); }

  std::size_t find(std::size_t x)
  {
    while (parent[x] != x) {
      parent[x] = parent[parent[x]];
      x = parent[x];
    }
    return x;
  }

  void unite(std::size_t a, std::size_t b)
  {
    const std::size_t ra = find(a);
    const std::size_t rb = find(b);
    if (ra != rb) {
      parent[rb] = ra;
    }
  }
};

}  // namespace

void IORingBuilder::Impl::buildTopology()
{
  const std::size_t inst_count = design.io_instances.size();
  if (inst_count == 0) {
    return;
  }

  for (const auto& net : design.nets) {
    net_types[net.name] = net.type;
  }

  // 1. Build cached MasterModels per unique IO master exposing >=1 boundary PG pin interface.
  for (const auto& inst : design.io_instances) {
    if (masters.contains(inst.master_name)) {
      continue;
    }
    const auto it = design.io_master_pins.find(inst.master_name);
    if (it == design.io_master_pins.end() || it->second.empty()) {
      continue;
    }
    MasterModel model = buildMasterModel(inst.master_name, inst.role, inst.master_width, inst.master_height, it->second);
    bool has_any_boundary_port = false;
    for (const auto& [pname, mpin] : model.pins) {
      if (!mpin.boundary_intervals.empty()) {
        has_any_boundary_port = true;
        break;
      }
    }
    if (!has_any_boundary_port) {
      continue;
    }
    masters.emplace(inst.master_name, std::move(model));
  }
  for (const auto& inst : design.io_instances) {
    if (inst.role == IOMasterRole::kCorner && masters.contains(inst.master_name)) {
      has_corners = true;
    }
  }

  inst_masters.assign(inst_count, nullptr);
  inst_bboxes.resize(inst_count);
  abutting_neighbors.resize(inst_count);

  // 2. Index explicit DEF PG pin membership for every net.
  struct DefOwnership
  {
    std::string net_name;
    NetType net_type = NetType::kPower;
    bool is_pg_use = true;
  };
  std::map<PinKey, DefOwnership> def_ownership;
  for (const auto& net : design.nets) {
    for (const auto& [pin_key, conn] : net.pin_connections) {
      auto [it, inserted] = def_ownership.emplace(pin_key, DefOwnership{net.name, net.type, conn.is_pg_use});
      if (!inserted && it->second.net_name != net.name) {
        throw std::runtime_error("[PG_CONNECTION_INVALID] Contradictory DEF net membership on "
                                 + design.formatInstance(pin_key.instance_id) + "/" + pin_key.pin_name + ": '"
                                 + it->second.net_name + "' vs '" + net.name + "'");
      }
    }
  }

  // 3. Allocate PlacedTerminals and validate explicit DEF PG polarity.
  for (std::size_t idx = 0; idx < inst_count; ++idx) {
    const auto& inst = design.io_instances[idx];
    inst_bboxes[idx] = transformLocalRect(Rect{0, 0, inst.master_width, inst.master_height}, inst);
    const auto mit = masters.find(inst.master_name);
    if (mit == masters.end()) {
      continue;
    }
    inst_masters[idx] = &mit->second;
    managed_instances.insert(inst.instance_id);

    for (const auto& [pin_name, mpin] : mit->second.pins) {
      PlacedTerminal term;
      term.id = terminals.size();
      term.inst_idx = idx;
      term.pin_name = pin_name;
      term.master_pin = &mpin;

      const PinKey key{inst.instance_id, pin_name};
      if (const auto oit = def_ownership.find(key); oit != def_ownership.end()) {
        if (!oit->second.is_pg_use || oit->second.net_type != mpin.pin_type) {
          throw std::runtime_error("[PG_CONNECTION_INVALID] [CROSS_NET_SHORT] Invalid PG polarity on IO pin "
                                   + inst.instance_name + "/" + pin_name + " connected to net '" + oit->second.net_name
                                   + "'");
        }
        term.explicit_net = oit->second.net_name;
        term.resolved_net = oit->second.net_name;
      }
      inst_pin_to_terminal.emplace(std::make_pair(idx, pin_name), term.id);
      terminals.push_back(std::move(term));
    }
  }

  if (terminals.empty()) {
    return;
  }

  // 4. Cell-level abutting neighbors (exact integer DBU face sweep).
  struct CellFace
  {
    std::size_t inst_idx = 0;
    LocalSide side = LocalSide::kLeft;
    int64_t lo = 0;
    int64_t hi = 0;
  };
  std::map<std::pair<bool, int64_t>, std::pair<std::vector<CellFace>, std::vector<CellFace>>> cell_faces;
  for (std::size_t idx = 0; idx < inst_count; ++idx) {
    if (inst_masters[idx] == nullptr) {
      continue;
    }
    const auto& inst = design.io_instances[idx];
    for (int s = 0; s < 4; ++s) {
      const auto side = static_cast<LocalSide>(s);
      const int32_t span_hi = (side == LocalSide::kLeft || side == LocalSide::kRight) ? inst.master_height
                                                                                       : inst.master_width;
      bool is_vert = true;
      int64_t coord = 0;
      int norm = 0;
      int64_t lo = 0;
      int64_t hi = 0;
      localSideToChipFace(side, inst, 0, span_hi, is_vert, coord, norm, lo, hi);
      auto& bucket = cell_faces[{is_vert, coord}];
      if (norm > 0) {
        bucket.first.push_back(CellFace{idx, side, lo, hi});
      } else {
        bucket.second.push_back(CellFace{idx, side, lo, hi});
      }
    }
  }
  for (auto& [key, pair_vecs] : cell_faces) {
    auto& pos = pair_vecs.first;
    auto& neg = pair_vecs.second;
    if (pos.empty() || neg.empty()) {
      continue;
    }
    auto cmp = [](const CellFace& a, const CellFace& b) { return a.lo != b.lo ? a.lo < b.lo : a.hi < b.hi; };
    std::sort(pos.begin(), pos.end(), cmp);
    std::sort(neg.begin(), neg.end(), cmp);
    std::size_t j_start = 0;
    for (const auto& a : pos) {
      while (j_start < neg.size() && neg[j_start].hi <= a.lo) {
        ++j_start;
      }
      for (std::size_t j = j_start; j < neg.size() && neg[j].lo < a.hi; ++j) {
        const auto& b = neg[j];
        if (a.inst_idx == b.inst_idx) {
          continue;
        }
        abutting_neighbors[a.inst_idx][static_cast<std::size_t>(a.side)].push_back(b.inst_idx);
        abutting_neighbors[b.inst_idx][static_cast<std::size_t>(b.side)].push_back(a.inst_idx);
      }
    }
  }

  // 5. Pin-level boundary seam sweep (exact integer DBU overlap, grouped by layer, axis, coord).
  using SeamBucketKey = std::tuple<int32_t, bool, int64_t>;
  std::map<SeamBucketKey, std::pair<std::vector<ChipBoundaryInterval>, std::vector<ChipBoundaryInterval>>> pin_buckets;

  for (const auto& term : terminals) {
    const auto& inst = design.io_instances[term.inst_idx];
    for (const auto& iv : term.master_pin->boundary_intervals) {
      ChipBoundaryInterval cbi;
      cbi.inst_idx = term.inst_idx;
      cbi.terminal_id = term.id;
      cbi.local_side = iv.side;
      cbi.layer_id = iv.layer_id;
      cbi.layer_name = iv.layer_name;
      localSideToChipFace(iv.side, inst, iv.lo, iv.hi, cbi.is_vertical, cbi.coord, cbi.normal_sign, cbi.lo, cbi.hi);
      auto& bucket = pin_buckets[{cbi.layer_id, cbi.is_vertical, cbi.coord}];
      if (cbi.normal_sign > 0) {
        bucket.first.push_back(std::move(cbi));
      } else {
        bucket.second.push_back(std::move(cbi));
      }
    }
  }

  DisjointSet dsu(terminals.size());
  for (auto& [bkey, pair_vecs] : pin_buckets) {
    auto& pos = pair_vecs.first;
    auto& neg = pair_vecs.second;
    if (pos.empty() || neg.empty()) {
      continue;
    }
    auto cmp = [](const ChipBoundaryInterval& a, const ChipBoundaryInterval& b) {
      return a.lo != b.lo ? a.lo < b.lo : a.hi < b.hi;
    };
    std::sort(pos.begin(), pos.end(), cmp);
    std::sort(neg.begin(), neg.end(), cmp);
    std::size_t j_start = 0;
    for (const auto& a : pos) {
      while (j_start < neg.size() && neg[j_start].hi <= a.lo) {
        ++j_start;
      }
      for (std::size_t j = j_start; j < neg.size() && neg[j].lo < a.hi; ++j) {
        const auto& b = neg[j];
        if (a.inst_idx == b.inst_idx) {
          continue;
        }
        const int64_t ov_lo = std::max(a.lo, b.lo);
        const int64_t ov_hi = std::min(a.hi, b.hi);
        if (ov_hi <= ov_lo) {
          continue;
        }
        const auto [ov_la, ov_ha] = chipOverlapToLocalInterval(design.io_instances[a.inst_idx], a.local_side,
                                                               a.is_vertical, a.coord, ov_lo, ov_hi);
        const auto [ov_lb, ov_hb] = chipOverlapToLocalInterval(design.io_instances[b.inst_idx], b.local_side,
                                                               b.is_vertical, b.coord, ov_lo, ov_hi);
        seams.push_back(PinSeam{
            a.inst_idx,
            a.terminal_id,
            a.local_side,
            ov_la,
            ov_ha,
            b.inst_idx,
            b.terminal_id,
            b.local_side,
            ov_lb,
            ov_hb,
            a.layer_id,
            a.layer_name,
            a.is_vertical,
            a.coord,
            ov_lo,
            ov_hi,
        });
        dsu.unite(a.terminal_id, b.terminal_id);
      }
    }
  }

  // 6. Propagate unambiguous net ownership, validate inferred PG polarity, and detect missing
  //    DEF connections on active pads touching live rails.
  std::map<std::size_t, std::string> comp_net;
  for (const auto& term : terminals) {
    if (term.explicit_net.empty()) {
      continue;
    }
    const std::size_t root = dsu.find(term.id);
    auto [it, inserted] = comp_net.emplace(root, term.explicit_net);
    if (!inserted && it->second != term.explicit_net) {
      throw std::runtime_error("[CROSS_NET_SHORT] IO ring seam connects conflicting PG nets '" + it->second + "' and '"
                               + term.explicit_net + "' via " + design.io_instances[term.inst_idx].instance_name + "/"
                               + term.pin_name);
    }
  }

  for (auto& term : terminals) {
    if (!term.resolved_net.empty()) {
      continue;
    }
    const auto it = comp_net.find(dsu.find(term.id));
    if (it == comp_net.end()) {
      continue;
    }
    const auto& inst = design.io_instances[term.inst_idx];
    if (inst.role == IOMasterRole::kPad) {
      throw std::runtime_error("[PG_CONNECTION_INVALID] Active IO pad pin " + inst.instance_name + "/" + term.pin_name
                               + " physically abuts live PG net '" + it->second
                               + "' on the IO ring without a DEF SPECIALNETS connection");
    }
    const auto nt_it = net_types.find(it->second);
    if (nt_it != net_types.end() && nt_it->second != term.master_pin->pin_type) {
      throw std::runtime_error("[PG_CONNECTION_INVALID] [CROSS_NET_SHORT] Passive IO pin " + inst.instance_name + "/"
                               + term.pin_name + " has conflicting LEF PG polarity for propagated net '" + it->second
                               + "'");
    }
    term.resolved_net = it->second;
  }
}

void IORingBuilder::Impl::validateCrossNetOverlaps() const
{
  const std::size_t inst_count = design.io_instances.size();

  // 1a. Intra-instance shorts: distinct pins on the same IO instance with different nets overlapping on same layer.
  for (std::size_t a = 0; a < inst_count; ++a) {
    if (inst_masters[a] == nullptr) {
      continue;
    }
    const auto& ia = design.io_instances[a];
    const auto& pins = inst_masters[a]->pins;
    for (auto it1 = pins.begin(); it1 != pins.end(); ++it1) {
      const std::string& net1 = terminals[inst_pin_to_terminal.at({a, it1->first})].resolved_net;
      if (net1.empty()) {
        continue;
      }
      for (auto it2 = std::next(it1); it2 != pins.end(); ++it2) {
        const std::string& net2 = terminals[inst_pin_to_terminal.at({a, it2->first})].resolved_net;
        if (net2.empty() || net1 == net2) {
          continue;
        }
        for (const auto& r1 : it1->second.rects) {
          for (const auto& r2 : it2->second.rects) {
            if (r1.layer_id == r2.layer_id && rectsOverlapPositiveArea(r1.box, r2.box)) {
              throw std::runtime_error("[CROSS_NET_SHORT] Intra-instance IO PG pin metal overlap in " + ia.instance_name
                                       + ": '" + it1->first + "' (" + net1 + ") and '" + it2->first + "' (" + net2
                                       + ") on layer " + r1.layer_name);
            }
          }
        }
      }
    }
  }

  // 1b. Inter-instance shorts: overlapping distinct IO instances with same-layer different-net PG pin rects.
  for (std::size_t a = 0; a < inst_count; ++a) {
    if (inst_masters[a] == nullptr) {
      continue;
    }
    for (std::size_t b = a + 1; b < inst_count; ++b) {
      if (inst_masters[b] == nullptr || !rectsOverlapPositiveArea(inst_bboxes[a], inst_bboxes[b])) {
        continue;
      }
      const auto& ia = design.io_instances[a];
      const auto& ib = design.io_instances[b];
      for (const auto& [pa_name, pa] : inst_masters[a]->pins) {
        const std::string& net_a = terminals[inst_pin_to_terminal.at({a, pa_name})].resolved_net;
        if (net_a.empty()) {
          continue;
        }
        for (const auto& [pb_name, pb] : inst_masters[b]->pins) {
          const std::string& net_b = terminals[inst_pin_to_terminal.at({b, pb_name})].resolved_net;
          if (net_b.empty() || net_a == net_b) {
            continue;
          }
          for (const auto& ra : pa.rects) {
            const Rect chip_a = transformLocalRect(ra.box, ia);
            for (const auto& rb : pb.rects) {
              if (ra.layer_id != rb.layer_id) {
                continue;
              }
              const Rect chip_b = transformLocalRect(rb.box, ib);
              if (rectsOverlapPositiveArea(chip_a, chip_b)) {
                throw std::runtime_error("[CROSS_NET_SHORT] Overlapping IO PG pin metal between " + ia.instance_name
                                         + "/" + pa_name + " (" + net_a + ") and " + ib.instance_name + "/" + pb_name
                                         + " (" + net_b + ") on layer " + ra.layer_name);
              }
            }
          }
        }
      }
    }
  }

  // 2. DEF wires and vias of any PG net touching a different-net IO PG pin rect.
  std::vector<std::size_t> candidates;
  std::vector<detail::Box64> via_boxes;
  for (const auto& phys_net : design.nets) {
    if (phys_net.wires.empty() && phys_net.vias.empty()) {
      continue;
    }
    const detail::WireSpatialIndex wire_index(phys_net.wires);
    const detail::ViaSpatialIndex via_index(phys_net.vias);

    for (const auto& term : terminals) {
      if (term.resolved_net.empty() || term.resolved_net == phys_net.name) {
        continue;
      }
      const auto& inst = design.io_instances[term.inst_idx];
      for (const auto& r : term.master_pin->rects) {
        const Rect chip_rect = transformLocalRect(r.box, inst);
        wire_index.queryBox(r.layer_id, chip_rect.low_x, chip_rect.low_y, chip_rect.high_x, chip_rect.high_y,
                            candidates);
        for (std::size_t seg_idx : candidates) {
          if (wireOverlapsRect(phys_net.wires[seg_idx], chip_rect)) {
            throw std::runtime_error("[CROSS_NET_SHORT] DEF wire on net '" + phys_net.name + "' overlaps IO PG pin "
                                     + inst.instance_name + "/" + term.pin_name + " (net '" + term.resolved_net
                                     + "') on layer " + r.layer_name);
          }
        }
        via_index.queryBox(r.layer_id, chip_rect.low_x, chip_rect.low_y, chip_rect.high_x, chip_rect.high_y,
                           candidates);
        for (std::size_t via_idx : candidates) {
          const auto& via = phys_net.vias[via_idx];
          for (bool is_top : {false, true}) {
            const int32_t side_layer = is_top ? via.top_layer_id : via.bottom_layer_id;
            if (side_layer == r.layer_id && viaSideOverlapsRect(via, is_top, chip_rect, via_boxes)) {
              throw std::runtime_error("[CROSS_NET_SHORT] DEF via on net '" + phys_net.name + "' overlaps IO PG pin "
                                       + inst.instance_name + "/" + term.pin_name + " (net '" + term.resolved_net
                                       + "') on layer " + r.layer_name);
            }
          }
        }
      }
    }
  }
}

void IORingBuilder::Impl::validatePlocCrossNetShorts(const std::vector<PowerSource>& sources) const
{
  for (const auto& source : sources) {
    for (const auto& term : terminals) {
      if (term.resolved_net.empty() || term.resolved_net == source.net_name) {
        continue;
      }
      const auto& inst = design.io_instances[term.inst_idx];
      if (!rectContainsPoint(inst_bboxes[term.inst_idx], source.location)) {
        continue;
      }
      for (const auto& r : term.master_pin->rects) {
        if (r.layer_name == source.layer_name && rectContainsPoint(transformLocalRect(r.box, inst), source.location)) {
          throw std::runtime_error("[CROSS_NET_SHORT] PLOC source '" + source.name + "' for net '" + source.net_name
                                   + "' lands on IO PG pin " + inst.instance_name + "/" + term.pin_name
                                   + " belonging to net '" + term.resolved_net + "' on layer " + source.layer_name);
        }
      }
    }
  }
}

void IORingBuilder::Impl::validateRingContinuity() const
{
  std::map<std::tuple<std::size_t, LocalSide, std::string>, std::set<std::size_t>> side_seams;
  std::map<std::pair<std::size_t, std::string>, std::set<LocalSide>> inst_net_seam_sides;
  std::vector<std::vector<std::size_t>> term_seam_indices(terminals.size());

  for (std::size_t sidx = 0; sidx < seams.size(); ++sidx) {
    const auto& seam = seams[sidx];
    const std::string& net = terminals[seam.term_a].resolved_net;
    if (net.empty()) {
      continue;
    }
    side_seams[{seam.inst_a, seam.side_a, net}].insert(seam.inst_b);
    side_seams[{seam.inst_b, seam.side_b, net}].insert(seam.inst_a);
    inst_net_seam_sides[{seam.inst_a, net}].insert(seam.side_a);
    inst_net_seam_sides[{seam.inst_b, net}].insert(seam.side_b);
    term_seam_indices[seam.term_a].push_back(sidx);
    term_seam_indices[seam.term_b].push_back(sidx);
  }

  auto instHasNet = [&](std::size_t inst_idx, const std::string& net_name) -> bool {
    const MasterModel* m = inst_masters[inst_idx];
    if (m == nullptr) {
      return false;
    }
    for (const auto& [pname, unused] : m->pins) {
      if (terminals[inst_pin_to_terminal.at({inst_idx, pname})].resolved_net == net_name) {
        return true;
      }
    }
    return false;
  };

  const std::size_t inst_count = design.io_instances.size();
  for (std::size_t idx = 0; idx < inst_count; ++idx) {
    const MasterModel* m = inst_masters[idx];
    if (m == nullptr) {
      continue;
    }
    const auto& inst = design.io_instances[idx];

    if (inst.role == IOMasterRole::kCorner) {
      std::vector<LocalSide> active_faces;
      for (int s = 0; s < 4; ++s) {
        if (!abutting_neighbors[idx][static_cast<std::size_t>(s)].empty()) {
          active_faces.push_back(static_cast<LocalSide>(s));
        }
      }
      LocalSide adj_a = LocalSide::kLeft;
      LocalSide adj_b = LocalSide::kTop;
      if (!findAdjacentSidePair(active_faces, adj_a, adj_b)) {
        throw std::runtime_error("[RING_OPEN] Corner cell " + inst.instance_name + " (" + inst.master_name
                                 + ") does not abut IO cells on two adjacent faces");
      }
      for (const auto& [pname, mpin] : m->pins) {
        const std::size_t tid = inst_pin_to_terminal.at({idx, pname});
        const std::string& net = terminals[tid].resolved_net;
        if (net.empty()) {
          continue;
        }
        const auto sit = inst_net_seam_sides.find({idx, net});
        if (sit == inst_net_seam_sides.end() || sit->second.empty()) {
          continue;
        }
        for (LocalSide face : active_faces) {
          for (std::size_t nbr : abutting_neighbors[idx][static_cast<std::size_t>(face)]) {
            const bool intentional_cut = (design.io_instances[nbr].role == IOMasterRole::kPad && !instHasNet(nbr, net));
            if (intentional_cut) {
              continue;
            }
            const auto it = side_seams.find({idx, face, net});
            if (it == side_seams.end() || !it->second.contains(nbr)) {
              throw std::runtime_error("[RING_OPEN] Broken corner seam on net '" + net + "' between "
                                       + inst.instance_name + " and " + design.io_instances[nbr].instance_name);
            }
          }
        }
        std::set<int32_t> layers_a;
        std::set<int32_t> layers_b;
        for (std::size_t sidx : term_seam_indices[tid]) {
          const auto& s = seams[sidx];
          const LocalSide side = (s.term_a == tid) ? s.side_a : s.side_b;
          if (side == adj_a) {
            layers_a.insert(s.layer_id);
          } else if (side == adj_b) {
            layers_b.insert(s.layer_id);
          }
        }
        if (!layers_a.empty() && !layers_b.empty() && layers_a != layers_b) {
          throw std::runtime_error("[RING_OPEN] Layer mismatch across corner cell " + inst.instance_name + " on net '"
                                   + net + "'");
        }
      }
      continue;
    }

    const std::array<LocalSide, 2> ring_faces = m->master_vertical_ring_axis
                                                    ? std::array<LocalSide, 2>{LocalSide::kBottom, LocalSide::kTop}
                                                    : std::array<LocalSide, 2>{LocalSide::kLeft, LocalSide::kRight};
    if (has_corners) {
      for (LocalSide face : ring_faces) {
        if (abutting_neighbors[idx][static_cast<std::size_t>(face)].empty()) {
          throw std::runtime_error("[RING_OPEN] Missing adjacent IO cell / filler on ring boundary of "
                                   + inst.instance_name + " (" + inst.master_name + ")");
        }
      }
    }

    for (const auto& [pname, mpin] : m->pins) {
      const std::size_t tid = inst_pin_to_terminal.at({idx, pname});
      const std::string& net = terminals[tid].resolved_net;
      if (net.empty()) {
        continue;
      }
      for (LocalSide face : ring_faces) {
        if (!mpin.has_side_port[static_cast<std::size_t>(face)]) {
          continue;
        }
        for (std::size_t nbr : abutting_neighbors[idx][static_cast<std::size_t>(face)]) {
          const bool intentional_cut = (design.io_instances[nbr].role == IOMasterRole::kPad && !instHasNet(nbr, net));
          if (intentional_cut) {
            continue;
          }
          const auto it = side_seams.find({idx, face, net});
          if (it == side_seams.end() || !it->second.contains(nbr)) {
            throw std::runtime_error("[RING_OPEN] Missing IO-ring seam on net '" + net + "' between "
                                     + inst.instance_name + " (" + inst.master_name + ") and "
                                     + design.io_instances[nbr].instance_name + " ("
                                     + design.io_instances[nbr].master_name + ")");
          }
        }
      }

      if (inst.role == IOMasterRole::kSpacer) {
        std::vector<SpacerLane> lanes_a;
        std::vector<SpacerLane> lanes_b;
        for (std::size_t sidx : term_seam_indices[tid]) {
          const auto& s = seams[sidx];
          const bool is_a = (s.term_a == tid);
          const LocalSide side = is_a ? s.side_a : s.side_b;
          const double lo = is_a ? s.ov_local_lo_a : s.ov_local_lo_b;
          const double hi = is_a ? s.ov_local_hi_a : s.ov_local_hi_b;
          if (side == ring_faces[0]) {
            lanes_a.push_back(SpacerLane{s.layer_id, lo, hi});
          } else if (side == ring_faces[1]) {
            lanes_b.push_back(SpacerLane{s.layer_id, lo, hi});
          }
        }
        if (!lanes_a.empty() && !lanes_b.empty() && pairSpacerLanes(lanes_a, lanes_b).empty()) {
          throw std::runtime_error("[RING_OPEN] Disjoint or layer-mismatched lanes across spacer " + inst.instance_name
                                   + " (" + inst.master_name + ") on net '" + net + "'");
        }
      }
    }
  }
}

}  // namespace iemir
