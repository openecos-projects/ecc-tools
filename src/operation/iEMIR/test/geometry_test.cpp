// SPDX-License-Identifier: MulanPSL-2.0
#include <algorithm>
#include <chrono>
#include <cmath>
#include <iostream>
#include <limits>
#include <map>
#include <random>
#include <set>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

#include "Analysis.hpp"
#include "Design.hpp"
#include "GridBuilder.hpp"
#include "GridBuilderInternal.hpp"
#include "PowerSources.hpp"
#include "Technology.hpp"

namespace {
using namespace iemir;

void require(bool condition, const std::string& message)
{
  if (!condition) {
    throw std::runtime_error(message);
  }
}

// Exhaustive brute-force reference grid builder (oracle) sharing the exact geometric predicates.
PowerGrid buildPowerGridBruteForceOracle(const Design& design, const Technology& technology,
                                         const std::vector<PowerSource>& sources, double temperature_c)
{
  require(!sources.empty(), "oracle requires sources");
  validatePowerSources(sources, design);
  std::set<std::string> sourced_nets;
  for (const auto& s : sources) {
    sourced_nets.insert(s.net_name);
  }

  PowerGrid grid;
  for (const auto& phys_net : design.nets) {
    if (!sourced_nets.contains(phys_net.name)) {
      continue;
    }
    NetGrid net_grid;
    net_grid.net_name = phys_net.name;
    net_grid.net_type = phys_net.type;
    std::map<std::tuple<int32_t, int32_t, int32_t>, std::size_t> coord_to_node;
    std::map<std::size_t, std::vector<std::size_t>> seg_nodes;
    std::vector<detail::TransverseBridge> bridges;
    std::vector<std::size_t> via_bottom_nodes(phys_net.vias.size(), 0);
    std::vector<std::size_t> via_top_nodes(phys_net.vias.size(), 0);

    auto getNode = [&](int32_t layer_id, Point pt, bool is_source) -> std::size_t {
      const auto key = std::make_tuple(layer_id, pt.x, pt.y);
      if (auto it = coord_to_node.find(key); it != coord_to_node.end()) {
        if (is_source) net_grid.nodes[it->second].is_source = true;
        return it->second;
      }
      const std::size_t id = net_grid.nodes.size();
      net_grid.nodes.push_back(GridNode{id, layer_id, pt, is_source});
      coord_to_node.emplace(key, id);
      return id;
    };
    auto addUnique = [](std::vector<std::size_t>& list, std::size_t id) {
      if (std::find(list.begin(), list.end(), id) == list.end()) {
        list.push_back(id);
      }
    };

    const auto& wires = phys_net.wires;
    for (std::size_t i = 0; i < wires.size(); ++i) {
      addUnique(seg_nodes[i], getNode(wires[i].layer_id, wires[i].start, false));
      addUnique(seg_nodes[i], getNode(wires[i].layer_id, wires[i].end, false));
    }
    for (std::size_t i = 0; i < wires.size(); ++i) {
      for (std::size_t j = i + 1; j < wires.size(); ++j) {
        if (wires[i].layer_id != wires[j].layer_id) continue;
        auto tryPt = [&](Point pt) {
          if (!detail::isPointOnWireSegment(wires[i], pt) || !detail::isPointOnWireSegment(wires[j], pt)) {
            return;
          }
          const Point pi = detail::projectOntoWireCenterline(wires[i], pt);
          const Point pj = detail::projectOntoWireCenterline(wires[j], pt);
          const std::size_t ni = getNode(wires[i].layer_id, pi, false);
          addUnique(seg_nodes[i], ni);
          if (pi == pj) {
            addUnique(seg_nodes[j], ni);
            return;
          }
          const std::size_t nj = getNode(wires[j].layer_id, pj, false);
          addUnique(seg_nodes[j], nj);
          bridges.push_back({ni, nj, wires[i].layer_id, wires[i].layer_name, std::max(wires[i].width, wires[j].width)});
        };
        tryPt(wires[i].start);
        tryPt(wires[i].end);
        tryPt(wires[j].start);
        tryPt(wires[j].end);
        Point cross;
        if (detail::wireIntersectionPoint(wires[i], wires[j], cross)) {
          tryPt(cross);
        }
        Point pi_abut;
        Point pj_abut;
        int32_t abut_width = 0;
        if (detail::parallelWireAbutmentBridge(wires[i], wires[j], pi_abut, pj_abut, abut_width)) {
          const std::size_t ni = getNode(wires[i].layer_id, pi_abut, false);
          const std::size_t nj = getNode(wires[j].layer_id, pj_abut, false);
          addUnique(seg_nodes[i], ni);
          addUnique(seg_nodes[j], nj);
          if (ni != nj) {
            bridges.push_back({ni, nj, wires[i].layer_id, wires[i].layer_name, abut_width});
          }
        }
      }
    }

    auto attachViaSide = [&](int32_t layer_id, Point loc) -> std::size_t {
      struct Touch { std::size_t seg; Point proj; int64_t d2; };
      std::vector<Touch> touches;
      for (std::size_t i = 0; i < wires.size(); ++i) {
        if (wires[i].layer_id != layer_id || !detail::isPointOnWireSegment(wires[i], loc)) continue;
        const Point p = detail::projectOntoWireCenterline(wires[i], loc);
        const int64_t dx = static_cast<int64_t>(loc.x) - p.x;
        const int64_t dy = static_cast<int64_t>(loc.y) - p.y;
        touches.push_back({i, p, dx * dx + dy * dy});
      }
      if (touches.empty()) return getNode(layer_id, loc, false);
      const Touch* best = &touches.front();
      for (std::size_t k = 1; k < touches.size(); ++k) {
        if (touches[k].d2 < best->d2) best = &touches[k];
      }
      const std::size_t vnode = getNode(layer_id, best->proj, false);
      for (const auto& t : touches) {
        if (t.proj == best->proj) {
          addUnique(seg_nodes[t.seg], vnode);
        } else {
          const std::size_t onode = getNode(layer_id, t.proj, false);
          addUnique(seg_nodes[t.seg], onode);
          bridges.push_back({vnode, onode, layer_id, wires[t.seg].layer_name, wires[t.seg].width});
        }
      }
      return vnode;
    };

    for (std::size_t vi = 0; vi < phys_net.vias.size(); ++vi) {
      via_bottom_nodes[vi] = attachViaSide(phys_net.vias[vi].bottom_layer_id, phys_net.vias[vi].location);
      via_top_nodes[vi] = attachViaSide(phys_net.vias[vi].top_layer_id, phys_net.vias[vi].location);
    }

    for (const auto& source : sources) {
      if (source.net_name != phys_net.name) continue;
      bool connected = false;
      auto recordSrc = [&](std::size_t id, const char* kind, std::size_t elem_idx) {
        net_grid.nodes[id].is_source = true;
        addUnique(net_grid.source_node_ids, id);
        const Point snapped = net_grid.nodes[id].location;
        const double disp = std::hypot(static_cast<double>(snapped.x) - source.location.x,
                                       static_cast<double>(snapped.y) - source.location.y);
        grid.source_contacts.push_back({source.name, phys_net.name, source.layer_name, source.location, id, snapped,
                                        disp, kind, elem_idx});
        connected = true;
        return id;
      };
      for (std::size_t vi = 0; vi < phys_net.vias.size(); ++vi) {
        const auto& via = phys_net.vias[vi];
        if (via.bottom_layer_name == source.layer_name && via.location == source.location) {
          recordSrc(via_bottom_nodes[vi], "via_bottom", vi);
        }
        if (via.top_layer_name == source.layer_name && via.location == source.location) {
          recordSrc(via_top_nodes[vi], "via_top", vi);
        }
      }
      struct Cand { std::size_t idx; Point pt; double d2; };
      std::vector<Cand> cands;
      double best = connected ? 0.0 : std::numeric_limits<double>::max();
      for (std::size_t i = 0; i < wires.size(); ++i) {
        Point pt;
        if (wires[i].layer_name != source.layer_name || !detail::projectPointToWireSegment(wires[i], source.location, pt)) {
          continue;
        }
        const double dx = static_cast<double>(pt.x) - source.location.x;
        const double dy = static_cast<double>(pt.y) - source.location.y;
        const double d2 = dx * dx + dy * dy;
        best = std::min(best, d2);
        cands.push_back({i, pt, d2});
      }
      for (const auto& c : cands) {
        if (c.d2 != best) continue;
        const std::size_t id = getNode(wires[c.idx].layer_id, c.pt, true);
        recordSrc(id, "wire", c.idx);
        addUnique(seg_nodes[c.idx], id);
      }
      require(connected, "oracle source disconnected");
    }

    for (const auto& pin : phys_net.pin_shapes) {
      std::set<std::size_t> pin_nodes;
      for (std::size_t i = 0; i < wires.size(); ++i) {
        Point contact;
        if (wires[i].layer_id == pin.layer_id && detail::pinWireConnectionPoint(wires[i], pin, contact)) {
          const std::size_t id = getNode(pin.layer_id, contact, false);
          addUnique(seg_nodes[i], id);
          pin_nodes.insert(id);
        }
      }
      if (pin_nodes.empty()) {
        for (std::size_t vi = 0; vi < phys_net.vias.size(); ++vi) {
          const auto& via = phys_net.vias[vi];
          if (detail::pinViaLandingOverlaps(via, pin.layer_id, pin)) {
            const std::size_t id = (via.top_layer_id == pin.layer_id) ? via_top_nodes[vi] : via_bottom_nodes[vi];
            pin_nodes.insert(id);
          }
        }
      }
      for (std::size_t id : pin_nodes) {
        addUnique(net_grid.instance_nodes[pin.instance_id], id);
        addUnique(net_grid.instance_pin_nodes[PinKey{pin.instance_id, pin.pin_name}], id);
      }
    }
    connectDeviceLayerPins(phys_net, net_grid);

    auto hasWireEdge = [&](std::size_t n0, std::size_t n1) {
      for (const auto& e : net_grid.edges) {
        if (e.kind == EdgeKind::kWire
            && ((e.first_node == n0 && e.second_node == n1) || (e.first_node == n1 && e.second_node == n0))) {
          return true;
        }
      }
      return false;
    };

    for (std::size_t i = 0; i < wires.size(); ++i) {
      auto& ids = seg_nodes[i];
      const bool sort_x = std::abs(static_cast<int64_t>(wires[i].start.x) - wires[i].end.x)
                          >= std::abs(static_cast<int64_t>(wires[i].start.y) - wires[i].end.y);
      std::sort(ids.begin(), ids.end(), [&](std::size_t a, std::size_t b) {
        const int32_t ca = sort_x ? net_grid.nodes[a].location.x : net_grid.nodes[a].location.y;
        const int32_t cb = sort_x ? net_grid.nodes[b].location.x : net_grid.nodes[b].location.y;
        if (ca != cb) return ca < cb;
        return a < b;
      });
      const double r_sq = technology.findMetal(wires[i].layer_name)->resistancePerSquareAt(temperature_c);
      for (std::size_t k = 1; k < ids.size(); ++k) {
        const std::size_t n0 = ids[k - 1], n1 = ids[k];
        if (n0 == n1) continue;
        const int32_t len = static_cast<int32_t>(
            std::abs(static_cast<int64_t>(net_grid.nodes[n0].location.x) - net_grid.nodes[n1].location.x)
            + std::abs(static_cast<int64_t>(net_grid.nodes[n0].location.y) - net_grid.nodes[n1].location.y));
        if (len == 0 || hasWireEdge(n0, n1)) continue;
        GridEdge edge;
        edge.id = net_grid.edges.size();
        edge.kind = EdgeKind::kWire;
        edge.first_node = n0;
        edge.second_node = n1;
        edge.resistance_ohm = r_sq * static_cast<double>(len) / static_cast<double>(wires[i].width);
        edge.em_checkable = wires[i].em_checkable;
        edge.wire = WireGeometry{wires[i].layer_id, wires[i].layer_name, wires[i].width, len};
        net_grid.edges.push_back(std::move(edge));
      }
    }
    for (const auto& br : bridges) {
      if (br.first_node == br.second_node || hasWireEdge(br.first_node, br.second_node)) continue;
      const int32_t len = static_cast<int32_t>(
          std::abs(static_cast<int64_t>(net_grid.nodes[br.first_node].location.x) - net_grid.nodes[br.second_node].location.x)
          + std::abs(static_cast<int64_t>(net_grid.nodes[br.first_node].location.y) - net_grid.nodes[br.second_node].location.y));
      if (len == 0) continue;
      const double r_sq = technology.findMetal(br.layer_name)->resistancePerSquareAt(temperature_c);
      GridEdge edge;
      edge.id = net_grid.edges.size();
      edge.kind = EdgeKind::kWire;
      edge.first_node = br.first_node;
      edge.second_node = br.second_node;
      edge.resistance_ohm = r_sq * static_cast<double>(len) / static_cast<double>(br.width);
      edge.em_checkable = false;
      edge.wire = WireGeometry{br.layer_id, br.layer_name, br.width, len};
      net_grid.edges.push_back(std::move(edge));
    }

    for (std::size_t vi = 0; vi < phys_net.vias.size(); ++vi) {
      const auto& via = phys_net.vias[vi];
      const std::size_t b = via_bottom_nodes[vi];
      const std::size_t t = via_top_nodes[vi];
      if (b == t) continue;
      GridEdge edge;
      edge.id = net_grid.edges.size();
      edge.kind = EdgeKind::kVia;
      edge.first_node = b;
      edge.second_node = t;
      edge.resistance_ohm = technology.findVia(via.cut_layer_name)->resistance_per_cut / static_cast<double>(via.cut_count);
      edge.via = ViaGeometry{via.name, via.bottom_layer_name, via.cut_layer_name, via.location, via.cut_count,
                             via.cut_area_um2, via.cut_box};
      net_grid.edges.push_back(std::move(edge));
    }

    grid.nets.push_back(std::move(net_grid));
  }
  return grid;
}

void assertGridsIdentical(const PowerGrid& actual, const PowerGrid& expected, const std::string& label)
{
  require(actual.nets.size() == expected.nets.size(), label + ": net count mismatch");
  require(actual.source_contacts.size() == expected.source_contacts.size(), label + ": source contact count mismatch");
  for (std::size_t i = 0; i < actual.source_contacts.size(); ++i) {
    const auto& a = actual.source_contacts[i];
    const auto& e = expected.source_contacts[i];
    require(a.source_name == e.source_name && a.net_name == e.net_name && a.node_id == e.node_id
                && a.snapped == e.snapped && a.contact_kind == e.contact_kind && a.element_index == e.element_index,
            label + ": source contact mismatch at " + std::to_string(i));
  }
  for (std::size_t ni = 0; ni < actual.nets.size(); ++ni) {
    const auto& a = actual.nets[ni];
    const auto& e = expected.nets[ni];
    require(a.net_name == e.net_name, label + ": net name mismatch");
    require(a.nodes.size() == e.nodes.size(),
            label + ": node count mismatch: actual=" + std::to_string(a.nodes.size())
                + " expected=" + std::to_string(e.nodes.size()));
    require(a.edges.size() == e.edges.size(),
            label + ": edge count mismatch: actual=" + std::to_string(a.edges.size())
                + " expected=" + std::to_string(e.edges.size()));
    require(a.source_node_ids == e.source_node_ids, label + ": source_node_ids mismatch");
    require(a.instance_nodes == e.instance_nodes, label + ": instance_nodes mismatch");
    require(a.instance_pin_nodes == e.instance_pin_nodes, label + ": instance_pin_nodes mismatch");
    for (std::size_t k = 0; k < a.nodes.size(); ++k) {
      require(a.nodes[k].layer_id == e.nodes[k].layer_id && a.nodes[k].location == e.nodes[k].location
                  && a.nodes[k].is_source == e.nodes[k].is_source,
              label + ": node mismatch at " + std::to_string(k));
    }
    for (std::size_t k = 0; k < a.edges.size(); ++k) {
      require(a.edges[k].kind == e.edges[k].kind && a.edges[k].first_node == e.edges[k].first_node
                  && a.edges[k].second_node == e.edges[k].second_node
                  && std::abs(a.edges[k].resistance_ohm - e.edges[k].resistance_ohm) < 1e-12
                  && a.edges[k].via.cut_count == e.edges[k].via.cut_count,
              label + ": edge mismatch at " + std::to_string(k));
    }
  }
}

Technology makeMeshTech()
{
  Technology tech;
  for (const char* name : {"MET1", "MET2", "MET3"}) {
    MetalRule m;
    m.name = name;
    m.resistance_per_square = 0.1;
    m.has_em_rule = true;
    m.em_limit_ma_per_um = 1.5;
    tech.addMetalRule(m);
  }
  for (const char* name : {"VIA1", "VIA2"}) {
    ViaRule v;
    v.name = name;
    v.resistance_per_cut = 2.0;
    v.has_em_rule = true;
    v.em_limit_ma = 0.5;
    tech.addViaRule(v);
  }
  return tech;
}

void checkAdversarialAndRandomizedDifferential()
{
  const Technology tech = makeMeshTech();

  // 1. Adversarial width-touching, endpoint-projection, shared-endpoint tie, and parallel vias.
  {
    Design design;
    design.name = "adversarial";
    design.micron_dbu = 1000;
    design.layer_names = {{1, "MET1"}, {2, "MET2"}};
    PhysicalNet net;
    net.name = "VDD";
    net.type = NetType::kPower;
    net.wires.push_back(WireSegment{1, "MET1", {-10000, 0}, {10000, 0}, 1000, true});
    net.wires.push_back(WireSegment{1, "MET1", {2000, 400}, {2000, 5000}, 100, true});
    net.wires.push_back(WireSegment{2, "MET2", {-10000, 0}, {0, 0}, 400, true});
    net.wires.push_back(WireSegment{2, "MET2", {0, 0}, {10000, 0}, 400, true});
    net.wires.push_back(WireSegment{2, "MET2", {-5000, 0}, {5000, 0}, 400, true});
    net.vias.push_back(PhysicalVia{"V1_A", "MET1", "MET2", "VIA1", 1, 2, {0, 0}, 2, 0.02, {}});
    net.vias.push_back(PhysicalVia{"V1_B", "MET1", "MET2", "VIA1", 1, 2, {0, 0}, 4, 0.04, {}});
    net.pin_shapes.push_back(PinShape{1, "VP", 1, {2040, 3000}, {2030, 2900, 2060, 3100}});
    design.nets.push_back(std::move(net));

    std::vector<PowerSource> sources = {
        {"end_clamp", {10300, 100}, "MET1", "VDD"},
        {"shared_mid", {0, 150}, "MET2", "VDD"},
    };
    const auto fast = buildPowerGrid(design, tech, sources, 25.0);
    const auto oracle = buildPowerGridBruteForceOracle(design, tech, sources, 25.0);
    assertGridsIdentical(fast, oracle, "adversarial");
  }

  // 2. 20 randomized multi-layer grids verified against brute-force oracle.
  std::mt19937 rng(20261218);
  for (int trial = 0; trial < 20; ++trial) {
    Design design;
    design.name = "rand_" + std::to_string(trial);
    design.micron_dbu = 1000;
    design.layer_names = {{1, "MET1"}, {2, "MET2"}};
    PhysicalNet net;
    net.name = "VDD";
    net.type = NetType::kPower;

    const int rows = 5 + (trial % 4);
    const int cols = 5 + ((trial / 2) % 4);
    const int32_t pitch = 1000;
    const int32_t origin = -2000;

    for (int r = 0; r < rows; ++r) {
      const int32_t y = origin + r * pitch;
      const int32_t w = (r % 2 == 0) ? 200 : 350;
      net.wires.push_back(WireSegment{1, "MET1", {origin, y}, {origin + (cols - 1) * pitch, y}, w, true});
    }
    for (int c = 0; c < cols; ++c) {
      const int32_t x = origin + c * pitch;
      const int32_t w = (c % 2 == 0) ? 250 : 400;
      net.wires.push_back(WireSegment{2, "MET2", {x, origin}, {x, origin + (rows - 1) * pitch}, w, true});
      for (int r = 0; r < rows; ++r) {
        net.vias.push_back(PhysicalVia{"V_" + std::to_string(c) + "_" + std::to_string(r),
                                       "MET1", "MET2", "VIA1", 1, 2, {x, origin + r * pitch}, 1 + (r % 3), 0.01, {}});
      }
    }

    std::uniform_int_distribution<int> row_dist(0, rows - 1);
    std::uniform_int_distribution<int> col_dist(0, cols - 1);
    std::uniform_int_distribution<int32_t> jitter(-80, 80);
    for (int k = 0; k < 15; ++k) {
      const int r = row_dist(rng);
      const int c = col_dist(rng);
      const int32_t x = origin + c * pitch;
      const int32_t y = origin + r * pitch;
      if (k % 2 == 0) {
        net.wires.push_back(WireSegment{1, "MET1", {x, y + jitter(rng)}, {x, y + pitch / 2}, 120, true});
      } else {
        net.wires.push_back(WireSegment{2, "MET2", {x + jitter(rng), y}, {x + pitch / 2, y}, 140, true});
      }
    }

    for (int p = 0; p < 20; ++p) {
      const int32_t x = origin + col_dist(rng) * pitch + jitter(rng);
      const int32_t y = origin + row_dist(rng) * pitch + jitter(rng);
      net.pin_shapes.push_back(PinShape{static_cast<uint64_t>(p + 1), "VDD", 1, {x, y}, {x - 100, y - 100, x + 100, y + 100}});
    }

    std::vector<PowerSource> sources;
    for (int s = 0; s < 4; ++s) {
      const int32_t x = origin + col_dist(rng) * pitch + jitter(rng);
      const int32_t y = origin + row_dist(rng) * pitch + jitter(rng);
      sources.push_back({"S" + std::to_string(s), {x, y}, (s % 2 == 0) ? "MET1" : "MET2", "VDD"});
    }
    design.nets.push_back(std::move(net));

    const auto fast = buildPowerGrid(design, tech, sources, 25.0);
    const auto oracle = buildPowerGridBruteForceOracle(design, tech, sources, 25.0);
    assertGridsIdentical(fast, oracle, "random_" + std::to_string(trial));
  }
}

void checkOffCenterViaAndConflictingWidths()
{
  const Technology tech = makeMeshTech();

  // 1. Off-center unloaded via inside a wide wire must NOT inflate longitudinal wire resistance.
  {
    Design design;
    design.name = "off_center_via";
    design.micron_dbu = 1000;
    design.layer_names = {{1, "MET1"}, {2, "MET2"}};
    PhysicalNet net;
    net.name = "VDD";
    net.type = NetType::kPower;
    // Horizontal wire: 10000 DBU long, 200 DBU wide -> R to midpoint (5000, 0) = 0.1 * 5000 / 200 = 2.5 ohm.
    net.wires.push_back(WireSegment{1, "MET1", {0, 0}, {10000, 0}, 200, true});
    // Off-center via at (2000, 50) (within half-width 100): must project onto (2000, 0) with zero extra resistance.
    net.vias.push_back(PhysicalVia{"V_OFF", "MET1", "MET2", "VIA1", 1, 2, {2000, 50}, 1, 0.01, {},
                                   {{-40, -40, 40, 40}}, {{-40, -40, 40, 40}}, true});
    net.pin_connections[{1, "VDD"}] = {true, true, true};
    net.pin_shapes.push_back(PinShape{1, "VDD", 1, {5000, 0}, {4900, -100, 5100, 100}});
    design.nets.push_back(std::move(net));

    const PowerGrid grid = buildPowerGrid(design, tech, {{"S0", {0, 0}, "MET1", "VDD"}}, 25.0);
    // Physical via coordinate is preserved for EM reporting even though electrical terminal projects to centerline.
    bool found_via = false;
    for (const auto& edge : grid.nets[0].edges) {
      if (edge.kind == EdgeKind::kVia) {
        found_via = true;
        require(edge.via.physical_location == Point{2000, 50}, "via physical_location lost");
      }
    }
    require(found_via, "off-center via edge missing");

    FrameLoads loads;
    loads.instances[1] = GenericLoad{1.0, 0.002};
    PreparedIR prep = prepareIR(grid, SolverConfig{});
    const Snapshot snap = solveIRSnapshot(design, grid, prep, loads, false);
    // Expected exact IR drop = 2.5 ohm * 0.002 A = 5.0 mV (NOT 5.1 mV).
    require(std::abs(snap.nets[0].max_drop_v - 0.005) < 1e-12,
            "off-center via distorted wire resistance: got " + std::to_string(snap.nets[0].max_drop_v));
  }

  // 2. Overlapping segments with identical endpoints but conflicting widths must fail regardless of order.
  for (bool reverse_order : {false, true}) {
    Design design;
    design.name = "conflicting_width";
    design.micron_dbu = 1000;
    design.layer_names = {{1, "MET1"}};
    PhysicalNet net;
    net.name = "VDD";
    net.type = NetType::kPower;
    const WireSegment narrow{1, "MET1", {0, 0}, {1000, 0}, 100, true};
    const WireSegment wide{1, "MET1", {0, 0}, {1000, 0}, 200, true};
    net.wires.push_back(reverse_order ? wide : narrow);
    net.wires.push_back(reverse_order ? narrow : wide);
    design.nets.push_back(std::move(net));

    bool threw = false;
    try {
      (void) buildPowerGrid(design, tech, {{"S0", {0, 0}, "MET1", "VDD"}}, 25.0);
    } catch (const std::runtime_error& error) {
      threw = std::string(error.what()).find("Conflicting overlapping wire widths") != std::string::npos;
    }
    require(threw, "conflicting overlapping wire widths were silently accepted");
  }
}

void checkMacroViaOnlyPinContact()
{
  Technology tech;
  for (const char* name : {"MET4", "MET5"}) {
    MetalRule m;
    m.name = name;
    m.resistance_per_square = 0.1;
    m.has_em_rule = true;
    m.em_limit_ma_per_um = 1.0;
    tech.addMetalRule(m);
  }
  ViaRule v4;
  v4.name = "VIA4";
  v4.resistance_per_cut = 1.0;
  v4.has_em_rule = true;
  v4.em_limit_ma = 1.0;
  tech.addViaRule(v4);

  Design design;
  design.name = "macro_via_only";
  design.micron_dbu = 1000;
  design.layer_names = {{4, "MET4"}, {5, "MET5"}};
  design.instance_id_to_name[5458] = "u_fb.u_macro";
  design.instance_name_to_id["u_fb.u_macro"] = 5458;

  auto makeRail = [&](const std::string& name, NetType type, int32_t stripe_y, int32_t finger1_x, int32_t finger2_x) {
    PhysicalNet net;
    net.name = name;
    net.type = type;
    net.wires.push_back(WireSegment{5, "MET5", {0, stripe_y}, {20000, stripe_y}, 1000, true});
    net.vias.push_back(PhysicalVia{"V4_0", "MET4", "MET5", "VIA4", 4, 5, {finger1_x, stripe_y}, 2, 0.02, {},
                                   {{-50, -50, 50, 50}}, {{-50, -50, 50, 50}}, true});
    net.vias.push_back(PhysicalVia{"V4_1", "MET4", "MET5", "VIA4", 4, 5, {finger2_x, stripe_y}, 2, 0.02, {},
                                   {{-50, -50, 50, 50}}, {{-50, -50, 50, 50}}, true});
    net.vias.push_back(PhysicalVia{"V4_GAP", "MET4", "MET5", "VIA4", 4, 5, {(finger1_x + finger2_x) / 2, stripe_y}, 1, 0.01, {},
                                   {{-50, -50, 50, 50}}, {{-50, -50, 50, 50}}, true});
    net.vias.push_back(PhysicalVia{"V4_EDGE", "MET4", "MET5", "VIA4", 4, 5, {finger2_x + 230, stripe_y}, 2, 0.02, {},
                                   {{-50, -50, 50, 50}}, {{-50, -50, 50, 50}}, true});
    net.vias.push_back(PhysicalVia{"V4_MULTI_GAP", "MET4", "MET5", "VIA4", 4, 5, {finger1_x + 40, stripe_y}, 2, 0.02, {},
                                   {{-300, -50, -250, 50}, {250, -50, 300, 50}}, {{-50, -50, 50, 50}}, true});
    net.vias.push_back(PhysicalVia{"V4_EMPTY_BOT", "MET4", "MET5", "VIA4", 4, 5, {finger1_x + 50, stripe_y}, 2, 0.02, {},
                                   {}, {{-50, -50, 50, 50}}, true});

    net.pin_connections[{5458, name}] = {true, true, true};
    net.pin_shapes.push_back(PinShape{5458, name, 4, {finger1_x, 5000}, {finger1_x - 200, 0, finger1_x + 200, 10000}});
    net.pin_shapes.push_back(PinShape{5458, name, 4, {finger2_x, 5000}, {finger2_x - 200, 0, finger2_x + 200, 10000}});
    return net;
  };
  design.nets.push_back(makeRail("VDD", NetType::kPower, 3000, 2000, 8000));
  design.nets.push_back(makeRail("VSS", NetType::kGround, 7000, 3000, 9000));

  const std::vector<PowerSource> sources = {
      {"S_VDD", {0, 3000}, "MET5", "VDD"},
      {"S_VSS", {0, 7000}, "MET5", "VSS"},
  };

  const PowerGrid grid = buildPowerGrid(design, tech, sources, 25.0);
  const PowerGrid oracle = buildPowerGridBruteForceOracle(design, tech, sources, 25.0);
  assertGridsIdentical(grid, oracle, "macro_via_only");

  const NetGrid* vdd = grid.findNet("VDD");
  const NetGrid* vss = grid.findNet("VSS");
  require(vdd != nullptr && vss != nullptr, "macro_via_only nets missing");
  require(vdd->instance_pin_nodes.at({5458, "VDD"}).size() == 3U, "expected 3 VDD via contacts (gap via excluded)");
  require(vss->instance_pin_nodes.at({5458, "VSS"}).size() == 3U, "expected 3 VSS via contacts (gap via excluded)");

  FrameLoads loads;
  loads.instances[5458] = std::vector<SupplyLoad>{{"VDD", "VSS", 1.2, 0.006}};
  const SupplyCoverage cov = computeSupplyCoverage(design, grid, loads, false);
  require(cov.supplies_without_both_contacts == 0U && cov.gaps.empty(), "strict supply coverage must pass for via-only macro pins");

  PreparedIR prepared = prepareIR(grid, SolverConfig{});
  const Snapshot snap = solveIRSnapshot(design, grid, prepared, loads, false);
  const EMResult em = evaluateEM(design, grid, tech, snap, 100.0);
  require(snap.nets.size() == 2U && snap.nets[0].max_drop_v > 0.0, "via-only macro IR solve failed");
  require(em.nets.size() == 2U && em.summary.evaluated > 0U, "via-only macro EM evaluation failed");
  std::set<std::string> conducting_vias;
  for (std::size_t ei = 0; ei < vdd->edges.size(); ++ei) {
    if (vdd->edges[ei].kind == EdgeKind::kVia && em.nets[0].edges[ei].current_a > 1e-9) {
      require(std::abs(em.nets[0].edges[ei].current_a - 0.002) < 1e-9, "unexpected VIA4 current share on macro pin");
      conducting_vias.insert(vdd->edges[ei].via.via_name);
    }
  }
  require(conducting_vias == std::set<std::string>({"V4_0", "V4_1", "V4_EDGE"}),
          "conducting via set mismatch (gap/multi-gap/empty-bottom vias must not conduct)");

  // On a wire-connected pin, a nearby dangling via inside the pin rectangle must not distort IR drop.
  {
    Design rail_design;
    rail_design.name = "wire_first_no_via_skew";
    rail_design.micron_dbu = 1000;
    rail_design.layer_names = {{1, "MET4"}, {2, "MET5"}};
    PhysicalNet rnet;
    rnet.name = "VDD";
    rnet.type = NetType::kPower;
    rnet.wires.push_back(WireSegment{1, "MET4", {0, 0}, {10000, 0}, 200, true});
    rnet.vias.push_back(PhysicalVia{"V_DANGLING", "MET4", "MET5", "VIA4", 1, 2, {2000, 0}, 1, 0.01, {},
                                    {{-50, -50, 50, 50}}, {{-50, -50, 50, 50}}, true});
    rnet.pin_connections[{1, "VDD"}] = {true, true, true};
    rnet.pin_shapes.push_back(PinShape{1, "VDD", 1, {5000, 0}, {0, -100, 10000, 100}});
    rail_design.nets.push_back(std::move(rnet));
    const PowerGrid rgrid = buildPowerGrid(rail_design, tech, {{"S0", {0, 0}, "MET4", "VDD"}}, 25.0);
    const auto& contacts = rgrid.nets[0].instance_pin_nodes.at({1, "VDD"});
    require(contacts.size() == 1U && rgrid.nets[0].nodes[contacts[0]].location == Point{5000, 0},
            "wire-connected pin must not double-attach overlapping dangling via");
    FrameLoads rloads;
    rloads.instances[1] = GenericLoad{1.0, 0.002};
    PreparedIR rprep = prepareIR(rgrid, SolverConfig{});
    const Snapshot rsnap = solveIRSnapshot(rail_design, rgrid, rprep, rloads, false);
    require(std::abs(rsnap.nets[0].max_drop_v - 0.005) < 1e-12, "dangling via distorted wire-connected pin IR drop");
  }

  // Top-layer via landing contacted from MET4 below with PLOC source on MET5 via top.
  Design top_design;
  top_design.name = "via_top_and_source";
  top_design.micron_dbu = 1000;
  top_design.layer_names = {{4, "MET4"}, {5, "MET5"}};
  PhysicalNet tnet;
  tnet.name = "VDD";
  tnet.type = NetType::kPower;
  tnet.wires.push_back(WireSegment{4, "MET4", {0, 0}, {4000, 0}, 500, true});
  tnet.vias.push_back(PhysicalVia{"V_SRC", "MET4", "MET5", "VIA4", 4, 5, {0, 0}, 2, 0.02, {}});
  tnet.vias.push_back(PhysicalVia{"V_LOAD", "MET4", "MET5", "VIA4", 4, 5, {4000, 0}, 2, 0.02, {}});
  tnet.pin_connections[{1, "VDD"}] = {true, true, true};
  tnet.pin_shapes.push_back(PinShape{1, "VDD", 5, {4000, 0}, {3900, -100, 4100, 100}});
  top_design.nets.push_back(std::move(tnet));
  const PowerGrid top_grid = buildPowerGrid(top_design, tech, {{"S_TOP", {0, 0}, "MET5", "VDD"}}, 25.0);
  require(top_grid.nets.size() == 1 && top_grid.nets[0].source_node_ids.size() == 1U, "via-contacted PLOC source missing");
  require(top_grid.nets[0].instance_pin_nodes.at({1, "VDD"}).size() == 1U, "top-layer via-contacted load pin missing");
}

void checkLargeMeshScale()
{
  const Technology tech = makeMeshTech();
  Design design;
  design.name = "scale_100x100";
  design.micron_dbu = 1000;
  design.layer_names = {{1, "MET1"}, {2, "MET2"}};
  PhysicalNet net;
  net.name = "VDD";
  net.type = NetType::kPower;

  constexpr int kStripes = 100;
  constexpr int32_t kPitch = 1000;
  for (int i = 0; i < kStripes; ++i) {
    const int32_t coord = i * kPitch;
    net.wires.push_back(WireSegment{1, "MET1", {0, coord}, {(kStripes - 1) * kPitch, coord}, 200, true});
    net.wires.push_back(WireSegment{2, "MET2", {coord, 0}, {coord, (kStripes - 1) * kPitch}, 200, true});
  }
  for (int x = 0; x < kStripes; ++x) {
    for (int y = 0; y < kStripes; ++y) {
      net.vias.push_back(PhysicalVia{"V", "MET1", "MET2", "VIA1", 1, 2, {x * kPitch, y * kPitch}, 1, 0.01, {}});
    }
  }
  for (int p = 0; p < 500; ++p) {
    const int32_t x = (p * 19 % kStripes) * kPitch;
    const int32_t y = (p * 37 % kStripes) * kPitch;
    net.pin_shapes.push_back(PinShape{static_cast<uint64_t>(p + 1), "VDD", 1, {x, y}, {x - 50, y - 50, x + 50, y + 50}});
  }
  std::vector<PowerSource> sources;
  for (int s = 0; s < 50; ++s) {
    sources.push_back({"S" + std::to_string(s), {(s * 2) * kPitch, 0}, "MET2", "VDD"});
  }
  design.nets.push_back(std::move(net));

  const auto start = std::chrono::steady_clock::now();
  const auto grid = buildPowerGrid(design, tech, sources, 25.0);
  const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();

  require(grid.nets.size() == 1 && grid.nets[0].nodes.size() == 2 * kStripes * kStripes,
          "100x100 mesh node count wrong");
  require(grid.nets[0].edges.size() == 2 * kStripes * (kStripes - 1) + kStripes * kStripes,
          "100x100 mesh edge count wrong");
  std::cout << "100x100 PDN grid (20,000 nodes, 29,800 edges, 500 pins, 50 sources) built in "
            << elapsed << " s\n";
  require(elapsed < 5.0, "indexed 100x100 grid build unexpectedly slow");
}

}  // namespace

int main()
{
  try {
    checkAdversarialAndRandomizedDifferential();
    checkOffCenterViaAndConflictingWidths();
    checkMacroViaOnlyPinContact();
    checkLargeMeshScale();
    std::cout << "All geometry differential and electrical correctness tests passed\n";
    return 0;
  } catch (const std::exception& error) {
    std::cerr << "geometry_test failed: " << error.what() << "\n";
    return 1;
  }
}
