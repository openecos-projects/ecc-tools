// SPDX-License-Identifier: MulanPSL-2.0
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <random>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

#include "Analysis.hpp"
#include "Design.hpp"
#include "GridBuilder.hpp"
#include "PowerSources.hpp"
#include "Reports.hpp"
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
  validatePowerSources(sources, design);
  std::set<std::string> sourced_nets;
  for (const auto& s : sources) {
    sourced_nets.insert(s.net_name);
  }

  PowerGrid grid;
  for (const auto& phys_net : design.nets) {
    if (!sources.empty() && !sourced_nets.contains(phys_net.name)) {
      continue;
    }
    NetGrid net_grid;
    net_grid.net_name = phys_net.name;
    net_grid.net_type = phys_net.type;
    std::map<std::tuple<int32_t, int32_t, int32_t>, std::size_t> coord_to_node;
    std::map<std::size_t, std::vector<std::size_t>> seg_nodes;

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
          if (detail::isPointOnWireSegment(wires[i], pt) && detail::isPointOnWireSegment(wires[j], pt)) {
            const std::size_t id = getNode(wires[i].layer_id, pt, false);
            addUnique(seg_nodes[i], id);
            addUnique(seg_nodes[j], id);
          }
        };
        tryPt(wires[i].start);
        tryPt(wires[i].end);
        tryPt(wires[j].start);
        tryPt(wires[j].end);
        Point cross;
        if (detail::wireIntersectionPoint(wires[i], wires[j], cross)) {
          tryPt(cross);
        }
      }
    }

    for (const auto& via : phys_net.vias) {
      const std::size_t b = getNode(via.bottom_layer_id, via.location, false);
      const std::size_t t = getNode(via.top_layer_id, via.location, false);
      for (std::size_t i = 0; i < wires.size(); ++i) {
        if (wires[i].layer_id == via.bottom_layer_id && detail::isPointOnWireSegment(wires[i], via.location)) {
          addUnique(seg_nodes[i], b);
        }
        if (wires[i].layer_id == via.top_layer_id && detail::isPointOnWireSegment(wires[i], via.location)) {
          addUnique(seg_nodes[i], t);
        }
      }
    }

    for (const auto& source : sources) {
      if (source.net_name != phys_net.name) continue;
      bool connected = false;
      auto markSrc = [&](int32_t layer_id, Point snapped, const char* kind, std::size_t elem_idx) {
        const std::size_t id = getNode(layer_id, snapped, true);
        addUnique(net_grid.source_node_ids, id);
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
          markSrc(via.bottom_layer_id, via.location, "via_bottom", vi);
        }
        if (via.top_layer_name == source.layer_name && via.location == source.location) {
          markSrc(via.top_layer_id, via.location, "via_top", vi);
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
        addUnique(seg_nodes[c.idx], markSrc(wires[c.idx].layer_id, c.pt, "wire", c.idx));
      }
      require(connected, "oracle source disconnected");
    }

    for (const auto& pin : phys_net.pin_shapes) {
      std::set<std::size_t> pin_nodes;
      for (std::size_t i = 0; i < wires.size(); ++i) {
        Point contact;
        if (wires[i].layer_id == pin.layer_id && detail::pinWireConnectionPoint(wires[i], pin, contact)) {
          const std::size_t id = getNode(pin.layer_id, contact, pin.is_source);
          addUnique(seg_nodes[i], id);
          pin_nodes.insert(id);
        }
      }
      if (pin_nodes.empty()) {
        for (const auto& via : phys_net.vias) {
          if (detail::pinViaLandingOverlaps(via, pin.layer_id, pin)) {
            const std::size_t id = getNode(pin.layer_id, via.location, pin.is_source);
            pin_nodes.insert(id);
          }
        }
      }
      for (std::size_t id : pin_nodes) {
        if (pin.is_source) {
          addUnique(net_grid.source_node_ids, id);
        } else {
          addUnique(net_grid.instance_nodes[pin.instance_id], id);
          addUnique(net_grid.instance_pin_nodes[PinKey{pin.instance_id, pin.pin_name}], id);
        }
      }
    }
    connectDeviceLayerPins(phys_net, net_grid);

    for (std::size_t i = 0; i < wires.size(); ++i) {
      auto& ids = seg_nodes[i];
      const bool sort_x = std::abs(wires[i].start.x - wires[i].end.x) >= std::abs(wires[i].start.y - wires[i].end.y);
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
        const int32_t len = std::abs(net_grid.nodes[n0].location.x - net_grid.nodes[n1].location.x)
                            + std::abs(net_grid.nodes[n0].location.y - net_grid.nodes[n1].location.y);
        if (len == 0) continue;
        bool dup = false;
        for (const auto& e : net_grid.edges) {
          if (e.kind == EdgeKind::kWire
              && ((e.first_node == n0 && e.second_node == n1) || (e.first_node == n1 && e.second_node == n0))) {
            dup = true;
            break;
          }
        }
        if (dup) continue;
        GridEdge edge;
        edge.id = net_grid.edges.size();
        edge.kind = EdgeKind::kWire;
        edge.first_node = n0;
        edge.second_node = n1;
        edge.resistance_ohm = r_sq * static_cast<double>(len) / static_cast<double>(wires[i].width);
        edge.wire = WireGeometry{wires[i].layer_id, wires[i].layer_name, wires[i].width, len};
        net_grid.edges.push_back(std::move(edge));
      }
    }

    for (const auto& via : phys_net.vias) {
      const std::size_t b = getNode(via.bottom_layer_id, via.location, false);
      const std::size_t t = getNode(via.top_layer_id, via.location, false);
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
    // Wide horizontal stripe (width 1000 -> half_width 500)
    net.wires.push_back(WireSegment{1, "MET1", {-10000, 0}, {10000, 0}, 1000, true});
    // Narrow vertical segment starting at y=400 (within half_width 500 of stripe, NOT touching centerline!)
    net.wires.push_back(WireSegment{1, "MET1", {2000, 400}, {2000, 5000}, 100, true});
    // Collinear split horizontal wires meeting at x=0 on MET2
    net.wires.push_back(WireSegment{2, "MET2", {-10000, 0}, {0, 0}, 400, true});
    net.wires.push_back(WireSegment{2, "MET2", {0, 0}, {10000, 0}, 400, true});
    // Duplicate collinear overlap
    net.wires.push_back(WireSegment{2, "MET2", {-5000, 0}, {5000, 0}, 400, true});
    // Two parallel vias with unequal cut counts at (0, 0)
    net.vias.push_back(PhysicalVia{"V1_A", "MET1", "MET2", "VIA1", 1, 2, {0, 0}, 2, 0.02, {}});
    net.vias.push_back(PhysicalVia{"V1_B", "MET1", "MET2", "VIA1", 1, 2, {0, 0}, 4, 0.04, {}});
    // Pin touching narrow wire edge within half-width
    net.pin_shapes.push_back(PinShape{1, "VP", 1, {2040, 3000}, {2030, 2900, 2060, 3100}, false});
    design.nets.push_back(std::move(net));

    // PLOC slightly past endpoint x=10000 (within half_width=500 -> clamped projection to (10000, 0))
    // plus PLOC tied on both MET2 segments meeting at (0, 0) (offset y=150 within half_width=200).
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

    // Connected base mesh on MET1 (horizontal) and MET2 (vertical)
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

    // Add random extra crossing/overlapping/stub segments connected to the mesh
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

    // Add random pins
    for (int p = 0; p < 20; ++p) {
      const int32_t x = origin + col_dist(rng) * pitch + jitter(rng);
      const int32_t y = origin + row_dist(rng) * pitch + jitter(rng);
      net.pin_shapes.push_back(PinShape{static_cast<uint64_t>(p + 1), "VDD", 1, {x, y}, {x - 100, y - 100, x + 100, y + 100}, false});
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

void checkBoundedTopKReports(const std::filesystem::path& workdir)
{
  std::filesystem::create_directories(workdir);
  Design design;
  design.name = "topk_test";
  design.micron_dbu = 1000;
  design.layer_names = {{1, "MET1"}};

  PowerGrid grid;
  Snapshot snap;
  EMResult em;
  em.summary.threshold_percent = 100.0;

  // Two nets, 1,500 nodes and 1,499 edges each -> exceeds both 1,000-per-net IR and 1,000-global EM limits.
  for (int n_idx = 0; n_idx < 2; ++n_idx) {
    const std::string net_name = n_idx == 0 ? "VDD" : "VSS";
    const NetType net_type = n_idx == 0 ? NetType::kPower : NetType::kGround;
    NetGrid ng;
    ng.net_name = net_name;
    ng.net_type = net_type;
    ng.source_node_ids = {0};

    NetIRSolution sol;
    sol.net_name = net_name;
    sol.net_type = net_type;
    sol.source_voltage_v = n_idx == 0 ? 1.0 : 0.0;

    NetEMResult nem;
    nem.net_name = net_name;

    for (std::size_t i = 0; i < 1500; ++i) {
      ng.nodes.push_back(GridNode{i, 1, {static_cast<int32_t>(i * 100), n_idx * 1000}, i == 0});
      // VDD drop up to 0.15 V; VSS bounce up to 0.015 V (smaller than all top-1000 VDD nodes!)
      const double drop = (n_idx == 0 ? 1e-4 : 1e-5) * static_cast<double>(i);
      sol.node_voltages_v.push_back(n_idx == 0 ? (1.0 - drop) : drop);
      sol.node_currents_a.push_back(0.0);
      if (i > 0) {
        GridEdge edge;
        edge.id = i - 1;
        edge.kind = EdgeKind::kWire;
        edge.first_node = i - 1;
        edge.second_node = i;
        edge.resistance_ohm = 1.0;
        edge.em_checkable = true;
        edge.wire = WireGeometry{1, "MET1", 1000, 100};
        ng.edges.push_back(edge);

        EdgeEMEvaluation ev;
        ev.status = EMEvalStatus::kEvaluated;
        ev.match = EMRuleMatch::kExact;
        ev.rule_name = "MET1";
        ev.current_a = 1e-4 * static_cast<double>(i);
        ev.em_limit_a = 0.1;
        ev.em_ratio_percent = 100.0 * ev.current_a / ev.em_limit_a + (n_idx == 0 ? 10.0 : 0.0);
        ev.is_violation = ev.em_ratio_percent > 100.0;
        nem.edges.push_back(ev);
        ++em.summary.applicable;
        ++em.summary.evaluated;
        if (ev.is_violation) ++em.summary.violations;
      }
    }
    grid.nets.push_back(std::move(ng));
    snap.nets.push_back(std::move(sol));
    em.nets.push_back(std::move(nem));
  }

  const auto ir_path = workdir / "ir.rpt";
  const auto em_path = workdir / "em.rpt";
  const auto em_sum = workdir / "em_summary.csv";
  writeIRReport(ir_path, design, grid, snap);
  writeEMReport(em_path, design, grid, snap, em);
  writeEMSummary(em_sum, em);

  std::size_t vdd_rows = 0, vss_rows = 0;
  double first_vdd = -1.0, first_vss = -1.0;
  {
    std::ifstream in(ir_path);
    std::string line;
    while (std::getline(in, line)) {
      if (line.empty() || line[0] == '#' || line.starts_with("Design")) continue;
      std::istringstream iss(line);
      double v = 0.0, ideal = 0.0;
      std::string net;
      if (iss >> v >> ideal >> net) {
        if (net == "VDD") {
          if (first_vdd < 0.0) first_vdd = std::abs(ideal - v);
          ++vdd_rows;
        } else if (net == "VSS") {
          if (first_vss < 0.0) first_vss = std::abs(ideal - v);
          ++vss_rows;
        }
      }
    }
  }
  require(vdd_rows == 1000 && vss_rows == 1000, "per-net IR top-1000 truncation failed");
  require(std::abs(first_vdd - 1499e-4) < 1e-8 && std::abs(first_vss - 1499e-5) < 1e-8,
          "worst per-net IR node lost in bounded heap");

  std::size_t em_rows = 0;
  double first_em_ratio = -1.0;
  {
    std::ifstream in(em_path);
    std::string line;
    while (std::getline(in, line)) {
      if (line.empty() || line[0] == '#' || line.starts_with("Design")) continue;
      ++em_rows;
      if (first_em_ratio < 0.0) {
        const auto pct = line.find('%');
        const auto tab = line.find('\t');
        require(pct != std::string::npos && tab != std::string::npos, "malformed EM row");
        first_em_ratio = std::stod(line.substr(tab + 1, pct - tab - 1));
      }
    }
  }
  require(em_rows == 1000, "global EM top-1000 truncation failed");
  require(std::abs(first_em_ratio - 159.9) < 1e-4, "worst global EM edge lost in bounded heap");
  std::ifstream sum_in(em_sum);
  std::string sum_text((std::istreambuf_iterator<char>(sum_in)), {});
  require(sum_text.find("2998,2998,0,0,0,") != std::string::npos, "EM summary must count all untruncated edges");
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

  // Macro exposes MET4 pin fingers; PDN delivers MET5 stripes with VIA4 drops directly onto MET4 pins (no MET4 wires).
  auto makeRail = [&](const std::string& name, NetType type, int32_t stripe_y, int32_t finger1_x, int32_t finger2_x) {
    PhysicalNet net;
    net.name = name;
    net.type = type;
    net.wires.push_back(WireSegment{5, "MET5", {0, stripe_y}, {20000, stripe_y}, 1000, true});
    // Two VIA4 drops landing directly inside the two MET4 pin fingers.
    net.vias.push_back(PhysicalVia{"V4_0", "MET4", "MET5", "VIA4", 4, 5, {finger1_x, stripe_y}, 2, 0.02, {},
                                   {{-50, -50, 50, 50}}, {{-50, -50, 50, 50}}, true});
    net.vias.push_back(PhysicalVia{"V4_1", "MET4", "MET5", "VIA4", 4, 5, {finger2_x, stripe_y}, 2, 0.02, {},
                                   {{-50, -50, 50, 50}}, {{-50, -50, 50, 50}}, true});
    // Via in the gap between finger1 and finger2: must NOT attach to the pin.
    net.vias.push_back(PhysicalVia{"V4_GAP", "MET4", "MET5", "VIA4", 4, 5, {(finger1_x + finger2_x) / 2, stripe_y}, 1, 0.01, {},
                                   {{-50, -50, 50, 50}}, {{-50, -50, 50, 50}}, true});
    // Via whose bottom enclosure touches finger2's right edge even though its center is 30 DBU outside.
    net.vias.push_back(PhysicalVia{"V4_EDGE", "MET4", "MET5", "VIA4", 4, 5, {finger2_x + 230, stripe_y}, 2, 0.02, {},
                                   {{-50, -50, 50, 50}}, {{-50, -50, 50, 50}}, true});
    // Multi-rect via whose two bottom metal rectangles straddle finger1 without touching it.
    net.vias.push_back(PhysicalVia{"V4_MULTI_GAP", "MET4", "MET5", "VIA4", 4, 5, {finger1_x + 40, stripe_y}, 2, 0.02, {},
                                   {{-300, -50, -250, 50}, {250, -50, 300, 50}}, {{-50, -50, 50, 50}}, true});
    // Explicit-geometry via with empty bottom metal shapes must not create a point contact at origin.
    net.vias.push_back(PhysicalVia{"V4_EMPTY_BOT", "MET4", "MET5", "VIA4", 4, 5, {finger1_x + 50, stripe_y}, 2, 0.02, {},
                                   {}, {{-50, -50, 50, 50}}, true});

    net.pin_has_geometry[{5458, name}] = true;
    net.pin_shapes.push_back(PinShape{5458, name, 4, {finger1_x, 5000}, {finger1_x - 200, 0, finger1_x + 200, 10000}, false});
    net.pin_shapes.push_back(PinShape{5458, name, 4, {finger2_x, 5000}, {finger2_x - 200, 0, finger2_x + 200, 10000}, false});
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
  // Exactly 3 vias contact VDD (V4_0, V4_1, V4_EDGE); V4_GAP is excluded.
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
  // Each of V4_0, V4_1, V4_EDGE carries exactly 0.006 / 3 = 0.002 A; V4_GAP, V4_MULTI_GAP, V4_EMPTY_BOT carry 0 A.
  std::set<std::string> conducting_vias;
  for (std::size_t ei = 0; ei < vdd->edges.size(); ++ei) {
    if (vdd->edges[ei].kind == EdgeKind::kVia && em.nets[0].edges[ei].current_a > 1e-9) {
      require(std::abs(em.nets[0].edges[ei].current_a - 0.002) < 1e-9, "unexpected VIA4 current share on macro pin");
      conducting_vias.insert(vdd->edges[ei].via.via_name);
    }
  }
  require(conducting_vias == std::set<std::string>({"V4_0", "V4_1", "V4_EDGE"}),
          "conducting via set mismatch (gap/multi-gap/empty-bottom vias must not conduct)");

  // On a wire-connected pin (e.g. standard cell M1 rail), a nearby/dangling via
  // inside the pin rectangle must not inject current or distort IR drop.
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
    rnet.pin_has_geometry[{1, "VDD"}] = true;
    rnet.pin_shapes.push_back(PinShape{1, "VDD", 1, {5000, 0}, {0, -100, 10000, 100}, false});
    rail_design.nets.push_back(std::move(rnet));
    const PowerGrid rgrid = buildPowerGrid(rail_design, tech, {{"S0", {0, 0}, "MET4", "VDD"}}, 25.0);
    const auto& contacts = rgrid.nets[0].instance_pin_nodes.at({1, "VDD"});
    require(contacts.size() == 1U && rgrid.nets[0].nodes[contacts[0]].location == Point{5000, 0},
            "wire-connected pin must not double-attach overlapping dangling via");
    FrameLoads rloads;
    rloads.instances[1] = GenericLoad{1.0, 0.002};
    PreparedIR rprep = prepareIR(rgrid, SolverConfig{});
    const Snapshot rsnap = solveIRSnapshot(rail_design, rgrid, rprep, rloads, false);
    // R = 0.1 * (5000 / 200) = 2.5 ohm; drop = 2.5 * 0.002 = 5.0 mV (must NOT drop to 3.5 mV).
    require(std::abs(rsnap.nets[0].max_drop_v - 0.005) < 1e-12, "dangling via distorted wire-connected pin IR drop");
  }

  // Also verify top-layer via landing (e.g., MET5 pin contacted from MET4 below) and source pin via contact.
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
  tnet.pin_shapes.push_back(PinShape{0, "PVDD", 5, {0, 0}, {-100, -100, 100, 100}, true});
  tnet.pin_has_geometry[{1, "VDD"}] = true;
  tnet.pin_shapes.push_back(PinShape{1, "VDD", 5, {4000, 0}, {3900, -100, 4100, 100}, false});
  top_design.nets.push_back(std::move(tnet));
  const PowerGrid top_grid = buildPowerGrid(top_design, tech, {}, 25.0);
  require(top_grid.nets.size() == 1 && top_grid.nets[0].source_node_ids.size() == 1U, "via-contacted source pin missing");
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
    net.pin_shapes.push_back(PinShape{static_cast<uint64_t>(p + 1), "VDD", 1, {x, y}, {x - 50, y - 50, x + 50, y + 50}, false});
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
  const auto workdir = std::filesystem::temp_directory_path() / ("iemir_geom_test_" + std::to_string(getpid()));
  std::filesystem::remove_all(workdir);
  int status = 0;
  try {
    checkAdversarialAndRandomizedDifferential();
    checkMacroViaOnlyPinContact();
    checkBoundedTopKReports(workdir);
    checkLargeMeshScale();
    std::cout << "All geometry differential and top-k report tests passed\n";
  } catch (const std::exception& error) {
    std::cerr << "geometry_test failed: " << error.what() << "\n";
    status = 1;
  }
  std::filesystem::remove_all(workdir);
  return status;
}
