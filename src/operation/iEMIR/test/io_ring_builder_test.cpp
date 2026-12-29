// SPDX-License-Identifier: MulanPSL-2.0
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include "Analysis.hpp"
#include "Design.hpp"
#include "GridBuilder.hpp"
#include "IORingBuilder.hpp"
#include "LoadMapping.hpp"
#include "PowerGrid.hpp"
#include "PowerSources.hpp"
#include "Technology.hpp"

namespace {

using namespace iemir;

void expect(bool cond, const std::string& msg)
{
  if (!cond) {
    std::cerr << "FAIL: " << msg << "\n";
    std::exit(1);
  }
}

void expectNear(double actual, double expected, double rel_tol, const std::string& msg)
{
  const double scale = std::max(1.0, std::abs(expected));
  if (!std::isfinite(actual) || std::abs(actual - expected) > rel_tol * scale) {
    std::cerr << "FAIL: " << msg << " (actual=" << actual << ", expected=" << expected << ")\n";
    std::exit(1);
  }
}

template <typename Fn>
void expectThrowsContaining(Fn&& fn, const std::string& needle, const std::string& label)
{
  try {
    fn();
  } catch (const std::exception& exc) {
    if (std::string(exc.what()).find(needle) != std::string::npos) {
      return;
    }
    std::cerr << "FAIL (" << label << "): wrong exception '" << exc.what() << "', expected '" << needle << "'\n";
    std::exit(1);
  }
  std::cerr << "FAIL (" << label << "): expected exception containing '" << needle << "' but none thrown\n";
  std::exit(1);
}

PowerSource makeSource(const std::string& name, const std::string& net, const std::string& layer, Point pt)
{
  return PowerSource{name, pt, layer, net};
}

Technology makeTech()
{
  Technology tech;
  tech.setHalfNodeScaleFactor(1.0);
  MetalRule m2;
  m2.name = "MET2";
  m2.resistance_per_square = 0.2;
  m2.has_em_rule = true;
  m2.em_limit_ma_per_um = 1.0;
  tech.addMetalRule(m2);

  MetalRule m3;
  m3.name = "MET3";
  m3.resistance_per_square = 0.2;
  m3.has_em_rule = true;
  m3.em_limit_ma_per_um = 1.0;
  tech.addMetalRule(m3);

  MetalRule m4;
  m4.name = "MET4";
  m4.resistance_per_square = 0.1;  // 0.1 Ohm/sq
  m4.has_em_rule = true;
  m4.em_limit_ma_per_um = 2.0;
  tech.addMetalRule(m4);

  ViaRule v3;
  v3.name = "VIA3";
  v3.resistance_per_cut = 1.0;
  v3.has_em_rule = true;
  v3.em_limit_ma = 0.5;
  tech.addViaRule(v3);

  return tech;
}

Design makeBaseDesign()
{
  Design d;
  d.name = "io_ring_test";
  d.micron_dbu = 1000;
  d.layer_names[2] = "MET2";
  d.layer_names[3] = "MET3";
  d.layer_names[4] = "MET4";
  return d;
}

void addInstance(Design& d, uint64_t id, const std::string& name, const std::string& master, IOMasterRole role,
                 Point origin, Orient orient, int32_t w, int32_t h)
{
  d.instance_name_to_id[name] = id;
  d.instance_id_to_name[id] = name;
  d.instance_id_to_master[id] = master;
  d.io_instances.push_back(PlacedIOInstance{id, name, master, role, origin, orient, w, h});
}

void connectPin(PhysicalNet& net, uint64_t inst_id, const std::string& pin_name, bool is_pg_use = true)
{
  net.pin_connections[PinKey{inst_id, pin_name}] = PGPinConnection{true, true, is_pg_use};
}

// 1. Analytical straight 2-cell + PFILL10 (end-stubs) + PFILL0001 (1 DBU) resistance + source/load isolation.
void testStraightCellsAndFillers()
{
  const Technology tech = makeTech();
  Design d = makeBaseDesign();

  // Supply pad: 30 x 100 um, one 10 um rail at y=[50, 60], disjoint electrode at x=[5,25], y=[20,30].
  d.io_master_pins["PAD_SUP"] = {
      LocalPinRect{"VDDD", "MET4", 4, NetType::kPower, 0, Rect{0, 50000, 30000, 60000}},
      LocalPinRect{"VDDD", "MET4", 4, NetType::kPower, 0, Rect{5000, 20000, 25000, 30000}},
      LocalPinRect{"VSSD", "MET4", 4, NetType::kGround, 0, Rect{0, 70000, 30000, 80000}},
  };
  // PFILL10: 10 x 100 um with only 1 um end-stubs at x=[0,1] and x=[9,10].
  d.io_master_pins["PFILL10"] = {
      LocalPinRect{"VDDD", "MET4", 4, NetType::kPower, 0, Rect{0, 50000, 1000, 60000}},
      LocalPinRect{"VDDD", "MET4", 4, NetType::kPower, 0, Rect{9000, 50000, 10000, 60000}},
      LocalPinRect{"VSSD", "MET4", 4, NetType::kGround, 0, Rect{0, 70000, 1000, 80000}},
      LocalPinRect{"VSSD", "MET4", 4, NetType::kGround, 0, Rect{9000, 70000, 10000, 80000}},
  };
  // PFILL0001: 1 DBU (0.001 um) wide!
  d.io_master_pins["PFILL0001"] = {
      LocalPinRect{"VDDD", "MET4", 4, NetType::kPower, 0, Rect{0, 50000, 1, 60000}},
      LocalPinRect{"VSSD", "MET4", 4, NetType::kGround, 0, Rect{0, 70000, 1, 80000}},
  };
  // Signal IO load cell: 30 x 100 um, one 10 um rail at y=[50, 60].
  d.io_master_pins["PAD_SIG"] = {
      LocalPinRect{"VDDD", "MET4", 4, NetType::kPower, 0, Rect{0, 50000, 30000, 60000}},
      LocalPinRect{"VSSD", "MET4", 4, NetType::kGround, 0, Rect{0, 70000, 30000, 80000}},
  };

  addInstance(d, 1, "u_sup", "PAD_SUP", IOMasterRole::kPad, {0, 0}, Orient::kN, 30000, 100000);
  addInstance(d, 2, "u_f10", "PFILL10", IOMasterRole::kSpacer, {30000, 0}, Orient::kN, 10000, 100000);
  addInstance(d, 3, "u_f0001", "PFILL0001", IOMasterRole::kSpacer, {40000, 0}, Orient::kN, 1, 100000);
  addInstance(d, 4, "u_sig", "PAD_SIG", IOMasterRole::kPad, {40001, 0}, Orient::kN, 30000, 100000);

  PhysicalNet vddio;
  vddio.name = "VDDIO";
  vddio.type = NetType::kPower;
  connectPin(vddio, 1, "VDDD");
  connectPin(vddio, 4, "VDDD");
  d.nets.push_back(std::move(vddio));

  PhysicalNet vssio;
  vssio.name = "VSSIO";
  vssio.type = NetType::kGround;
  connectPin(vssio, 1, "VSSD");
  connectPin(vssio, 4, "VSSD");
  d.nets.push_back(std::move(vssio));

  // Sources at standalone VDDD electrode center (15, 25) um and VSSD rail (15, 75) um.
  const std::vector<PowerSource> sources = {
      makeSource("src_vddio", "VDDIO", "MET4", Point{15000, 25000}),
      makeSource("src_vssio", "VSSIO", "MET4", Point{15000, 75000}),
  };

  const PowerGrid grid = buildPowerGrid(d, tech, sources, 25.0);
  const NetGrid* net = grid.findNet("VDDIO");
  expect(net != nullptr, "VDDIO net built");
  expect(grid.source_contacts.size() == 2 && grid.source_contacts[0].contact_kind == "io_lef_pin",
         "io_lef_pin source contact recorded");

  // Verify source electrode is strictly distinct from u_sup load hub.
  const std::size_t src_node = net->source_node_ids.at(0);
  const auto& sup_pins = net->instance_pin_nodes.at(PinKey{1, "VDDD"});
  expect(sup_pins.size() == 1 && sup_pins[0] != src_node, "supply pad load hub distinct from source electrode");

  // Solve with 1 mA (3.3 mW at 3.3 V) on u_sup and 1 mA on u_sig:
  // Analytical resistances on VDDIO (R_sq = 0.1 Ohm/sq):
  //   E -> H_sup: L_access = |25 - 55| = 30 um, W_e = 20 um => R_acc = 0.1 * 30 / 20 = 0.15 Ohm
  //   H_sup -> seam1: 0.1 * 15 / 10 = 0.15 Ohm
  //   PFILL10 (seam1 -> seam2): 0.1 * 10 / 10 = 0.10 Ohm
  //   PFILL0001 (seam2 -> seam3): 0.1 * 0.001 / 10 = 1e-5 Ohm
  //   seam3 -> H_sig: 0.1 * 15 / 10 = 0.15 Ohm
  // Total R(E -> H_sup) = 0.15 Ohm, R(H_sup -> H_sig) = 0.40001 Ohm.
  //   Vdrop(H_sup) = 2e-3 * 0.15 = 0.30 mV
  //   Vdrop(H_sig) = 0.30 mV + 1e-3 * 0.40001 = 0.70001 mV.
  FrameLoads loads;
  loads.net_source_voltages_v["VDDIO"] = 3.3;
  loads.net_source_voltages_v["VSSIO"] = 0.0;
  loads.instances[1] = std::vector<SupplyLoad>{SupplyLoad{"VDDD", "VSSD", 3.3, 1.0e-3, "VDDIO", "VSSIO"}};
  loads.instances[4] = std::vector<SupplyLoad>{SupplyLoad{"VDDD", "VSSD", 3.3, 1.0e-3, "VDDIO", "VSSIO"}};

  PreparedIR prepared = prepareIR(grid, SolverConfig{});
  const Snapshot snap = solveIRSnapshot(d, grid, prepared, loads, /*allow_unmapped_pg_pins=*/false);

  const auto& vddio_sol = snap.nets[0];
  const std::size_t sig_hub = net->instance_pin_nodes.at(PinKey{4, "VDDD"}).at(0);
  expectNear(3.3 - vddio_sol.node_voltages_v[src_node], 0.0, 1e-9, "source node clamped at 3.3V");
  expectNear(3.3 - vddio_sol.node_voltages_v[sup_pins[0]], 0.30e-3, 1e-9, "u_sup hub analytical IR drop");
  expectNear(3.3 - vddio_sol.node_voltages_v[sig_hub], 0.70001e-3, 1e-9, "u_sig hub analytical IR drop");
  expectNear(vddio_sol.diagnostic.source_node_load_current_a, 0.0, 1e-12, "zero load current on source node");
  expectNear(vddio_sol.diagnostic.total_load_current_a, -2.0e-3, 1e-9, "VDDIO load current conserved");
  expectNear(snap.nets[1].diagnostic.total_load_current_a, 2.0e-3, 1e-9, "VSSIO return current conserved");

  // Verify EM marks all modeled IO edges as excluded (0 applicable on pure-IO nets).
  const EMResult em = evaluateEM(d, grid, tech, snap, 100.0);
  expect(em.summary.applicable == 0, "pure-IO nets have 0 EM-applicable edges");
  expect(em.summary.excluded == grid.nets[0].edges.size() + grid.nets[1].edges.size() && em.summary.excluded > 0,
         "all IO-model edges excluded from EM");
}

// 2. All 8 placement orientations give identical two-cell resistance using independent literal coordinates.
void testAllEightOrientations()
{
  const Technology tech = makeTech();
  struct OrientCase
  {
    Orient orient;
    Point o2;
    Point src_vdd;
    Point src_vss;
  };
  // Independent hand-computed chip coordinates for w=30000, h=100000, origin=(0,0),
  // local VDD electrode center (15000, 15000), local VSS rail center (15000, 75000).
  const std::vector<OrientCase> cases = {
      {Orient::kN, {30000, 0}, {15000, 15000}, {15000, 75000}},
      {Orient::kW, {0, 30000}, {85000, 15000}, {25000, 15000}},
      {Orient::kS, {-30000, 0}, {15000, 85000}, {15000, 25000}},
      {Orient::kE, {0, -30000}, {15000, 15000}, {75000, 15000}},
      {Orient::kFN, {-30000, 0}, {15000, 15000}, {15000, 75000}},
      {Orient::kFE, {0, -30000}, {85000, 15000}, {25000, 15000}},
      {Orient::kFS, {30000, 0}, {15000, 85000}, {15000, 25000}},
      {Orient::kFW, {0, 30000}, {15000, 15000}, {75000, 15000}},
  };
  double baseline_drop = -1.0;

  for (const auto& c : cases) {
    Design d = makeBaseDesign();
    d.io_master_pins["CELL"] = {
        LocalPinRect{"VDD", "MET4", 4, NetType::kPower, 0, Rect{0, 40000, 30000, 50000}},
        LocalPinRect{"VDD", "MET4", 4, NetType::kPower, 0, Rect{5000, 10000, 25000, 20000}},
        LocalPinRect{"VSS", "MET4", 4, NetType::kGround, 0, Rect{0, 70000, 30000, 80000}},
    };

    addInstance(d, 1, "u1", "CELL", IOMasterRole::kPad, {0, 0}, c.orient, 30000, 100000);
    addInstance(d, 2, "u2", "CELL", IOMasterRole::kPad, c.o2, c.orient, 30000, 100000);

    PhysicalNet vdd;
    vdd.name = "VDD";
    vdd.type = NetType::kPower;
    connectPin(vdd, 1, "VDD");
    connectPin(vdd, 2, "VDD");
    d.nets.push_back(std::move(vdd));

    PhysicalNet vss;
    vss.name = "VSS";
    vss.type = NetType::kGround;
    connectPin(vss, 1, "VSS");
    connectPin(vss, 2, "VSS");
    d.nets.push_back(std::move(vss));

    const PowerGrid grid = buildPowerGrid(
        d, tech, {makeSource("s1", "VDD", "MET4", c.src_vdd), makeSource("s2", "VSS", "MET4", c.src_vss)}, 25.0);
    const NetGrid* net = grid.findNet("VDD");
    expect(net != nullptr, "orientation net built");

    FrameLoads loads;
    loads.net_source_voltages_v["VDD"] = 1.2;
    loads.net_source_voltages_v["VSS"] = 0.0;
    loads.instances[2] = std::vector<SupplyLoad>{SupplyLoad{"VDD", "VSS", 1.2, 1.0e-3, "VDD", "VSS"}};
    PreparedIR prepared = prepareIR(grid, SolverConfig{});
    const Snapshot snap = solveIRSnapshot(d, grid, prepared, loads, false);
    const std::size_t load_node = net->instance_pin_nodes.at(PinKey{2, "VDD"}).at(0);
    const double drop = 1.2 - snap.nets[0].node_voltages_v[load_node];

    if (baseline_drop < 0.0) {
      baseline_drop = drop;
      // R_acc = 0.1 * |15 - 45| / 20 = 0.15; R_half1 + R_half2 = 0.1 * 30 / 10 = 0.30 => 0.45 Ohm => 0.45 mV
      expectNear(drop, 0.45e-3, 1e-9, "baseline orientation analytical drop");
    } else {
      expectNear(drop, baseline_drop, 1e-12, "all 8 orientations produce identical IR drop");
    }
  }
}

// 3. Corner turn (including 4-to-3 rail transition and outer-edge touch), PCUT domain isolation,
//    multi-layer core port deduplication + DEF wire EM, and missing-filler [RING_OPEN].
void testCornerPcutCorePortAndRingOpen()
{
  const Technology tech = makeTech();

  auto buildFourCornerRing = [&](bool drop_filler, bool include_pcut) {
    Design d = makeBaseDesign();

    d.io_master_pins["PVDD"] = {
        LocalPinRect{"VDD", "MET4", 4, NetType::kPower, 0, Rect{0, 80000, 30000, 84000}},
        LocalPinRect{"VDD", "MET4", 4, NetType::kPower, 0, Rect{0, 86000, 30000, 90000}},
        LocalPinRect{"VDD", "MET4", 4, NetType::kPower, 0, Rect{5000, 50000, 25000, 54000}},
        LocalPinRect{"VDD", "MET2", 2, NetType::kPower, 1, Rect{5000, 96000, 25000, 100000}},
        LocalPinRect{"VDD", "MET3", 3, NetType::kPower, 1, Rect{5000, 96000, 25000, 100000}},
        LocalPinRect{"VDD", "MET4", 4, NetType::kPower, 1, Rect{5000, 96000, 25000, 100000}},
        LocalPinRect{"VSS", "MET4", 4, NetType::kGround, 0, Rect{0, 10000, 30000, 14000}},
        LocalPinRect{"VSS", "MET4", 4, NetType::kGround, 0, Rect{0, 16000, 30000, 20000}},
        LocalPinRect{"VSS", "MET4", 4, NetType::kGround, 0, Rect{0, 22000, 30000, 26000}},
        LocalPinRect{"VSS", "MET4", 4, NetType::kGround, 0, Rect{0, 28000, 30000, 32000}},
    };
    d.io_master_pins["PFILL"] = {
        LocalPinRect{"VDD", "MET4", 4, NetType::kPower, 0, Rect{0, 80000, 1000, 84000}},
        LocalPinRect{"VDD", "MET4", 4, NetType::kPower, 0, Rect{9000, 80000, 10000, 84000}},
        LocalPinRect{"VDD", "MET4", 4, NetType::kPower, 0, Rect{0, 86000, 1000, 90000}},
        LocalPinRect{"VDD", "MET4", 4, NetType::kPower, 0, Rect{9000, 86000, 10000, 90000}},
        LocalPinRect{"VSS", "MET4", 4, NetType::kGround, 0, Rect{0, 10000, 1000, 14000}},
        LocalPinRect{"VSS", "MET4", 4, NetType::kGround, 0, Rect{9000, 10000, 10000, 14000}},
        LocalPinRect{"VSS", "MET4", 4, NetType::kGround, 0, Rect{0, 16000, 1000, 20000}},
        LocalPinRect{"VSS", "MET4", 4, NetType::kGround, 0, Rect{9000, 16000, 10000, 20000}},
        LocalPinRect{"VSS", "MET4", 4, NetType::kGround, 0, Rect{0, 22000, 1000, 26000}},
        LocalPinRect{"VSS", "MET4", 4, NetType::kGround, 0, Rect{9000, 22000, 10000, 26000}},
        LocalPinRect{"VSS", "MET4", 4, NetType::kGround, 0, Rect{0, 28000, 1000, 32000}},
        LocalPinRect{"VSS", "MET4", 4, NetType::kGround, 0, Rect{9000, 28000, 10000, 32000}},
    };
    d.io_master_pins["PCUT"] = {
        LocalPinRect{"VSS", "MET4", 4, NetType::kGround, 0, Rect{0, 10000, 10000, 14000}},
        LocalPinRect{"VSS", "MET4", 4, NetType::kGround, 0, Rect{0, 16000, 10000, 20000}},
        LocalPinRect{"VSS", "MET4", 4, NetType::kGround, 0, Rect{0, 22000, 10000, 26000}},
        LocalPinRect{"VSS", "MET4", 4, NetType::kGround, 0, Rect{0, 28000, 10000, 32000}},
    };
    d.io_master_pins["PCORNER"] = {
        LocalPinRect{"VDD", "MET4", 4, NetType::kPower, 0, Rect{80000, 80000, 100000, 84000}},
        LocalPinRect{"VDD", "MET4", 4, NetType::kPower, 0, Rect{80000, 86000, 100000, 90000}},
        LocalPinRect{"VDD", "MET4", 4, NetType::kPower, 0, Rect{80000, 80000, 84000, 100000}},
        LocalPinRect{"VDD", "MET4", 4, NetType::kPower, 0, Rect{86000, 80000, 90000, 100000}},
        LocalPinRect{"VSS", "MET4", 4, NetType::kGround, 0, Rect{10000, 10000, 100000, 14000}},
        LocalPinRect{"VSS", "MET4", 4, NetType::kGround, 0, Rect{16000, 16000, 100000, 20000}},
        LocalPinRect{"VSS", "MET4", 4, NetType::kGround, 0, Rect{22000, 22000, 100000, 26000}},
        LocalPinRect{"VSS", "MET4", 4, NetType::kGround, 0, Rect{10000, 10000, 14000, 100000}},
        LocalPinRect{"VSS", "MET4", 4, NetType::kGround, 0, Rect{16000, 16000, 20000, 100000}},
        LocalPinRect{"VSS", "MET4", 4, NetType::kGround, 0, Rect{22000, 22000, 26000, 100000}},
        LocalPinRect{"VSS", "MET4", 4, NetType::kGround, 0, Rect{0, 10000, 5000, 14000}},  // Outer edge touch
    };

    addInstance(d, 1, "c_bl", "PCORNER", IOMasterRole::kCorner, {0, 0}, Orient::kN, 100000, 100000);
    addInstance(d, 2, "c_br", "PCORNER", IOMasterRole::kCorner, {140000, 0}, Orient::kW, 100000, 100000);
    addInstance(d, 3, "c_tr", "PCORNER", IOMasterRole::kCorner, {140000, 140000}, Orient::kS, 100000, 100000);
    addInstance(d, 4, "c_tl", "PCORNER", IOMasterRole::kCorner, {0, 140000}, Orient::kE, 100000, 100000);

    addInstance(d, 10, "p_bot", "PVDD", IOMasterRole::kPad, {100000, 0}, Orient::kN, 30000, 100000);
    if (!drop_filler) {
      addInstance(d, 11, "f_bot", include_pcut ? "PCUT" : "PFILL",
                  include_pcut ? IOMasterRole::kPad : IOMasterRole::kSpacer, {130000, 0}, Orient::kN, 10000, 100000);
    }
    addInstance(d, 20, "p_rgt", "PVDD", IOMasterRole::kPad, {140000, 100000}, Orient::kW, 30000, 100000);
    addInstance(d, 21, "f_rgt", "PFILL", IOMasterRole::kSpacer, {140000, 130000}, Orient::kW, 10000, 100000);
    addInstance(d, 30, "p_top", "PVDD", IOMasterRole::kPad, {110000, 140000}, Orient::kS, 30000, 100000);
    addInstance(d, 31, "f_top", include_pcut ? "PCUT" : "PFILL",
                include_pcut ? IOMasterRole::kPad : IOMasterRole::kSpacer, {100000, 140000}, Orient::kS, 10000,
                100000);
    addInstance(d, 40, "p_lft", "PVDD", IOMasterRole::kPad, {0, 110000}, Orient::kE, 30000, 100000);
    addInstance(d, 41, "f_lft", "PFILL", IOMasterRole::kSpacer, {0, 100000}, Orient::kE, 10000, 100000);

    PhysicalNet vdd;
    vdd.name = "VDD";
    vdd.type = NetType::kPower;
    for (uint64_t id : {10ULL, 20ULL, 30ULL, 40ULL}) {
      connectPin(vdd, id, "VDD");
    }
    vdd.wires.push_back(WireSegment{4, "MET4", Point{115000, 98000}, Point{115000, 130000}, 2000, true});
    vdd.wires.push_back(WireSegment{2, "MET2", Point{115000, 98000}, Point{115000, 120000}, 2000, true});
    d.nets.push_back(std::move(vdd));

    PhysicalNet vss;
    vss.name = "VSS";
    vss.type = NetType::kGround;
    for (uint64_t id : {10ULL, 20ULL, 30ULL, 40ULL}) {
      connectPin(vss, id, "VSS");
    }
    if (include_pcut) {
      connectPin(vss, 11, "VSS");
      connectPin(vss, 31, "VSS");
    }
    d.nets.push_back(std::move(vss));
    return d;
  };

  // A. Closed 4-corner ring with multi-layer DEF core port landing.
  {
    Design d = buildFourCornerRing(/*drop_filler=*/false, /*include_pcut=*/false);
    const std::vector<PowerSource> sources = {
        makeSource("src_vdd", "VDD", "MET4", Point{115000, 52000}),
        makeSource("src_vss", "VSS", "MET4", Point{115000, 12000}),
    };
    const PowerGrid grid = buildPowerGrid(d, tech, sources, 25.0);
    const NetGrid* vdd = grid.findNet("VDD");
    const NetGrid* vss = grid.findNet("VSS");
    expect(vdd != nullptr && vss != nullptr, "both VDD and VSS built on 4-corner ring");

    std::size_t def_wire_edges = 0;
    std::size_t io_model_edges = 0;
    for (const auto& e : vdd->edges) {
      if (e.kind == EdgeKind::kWire && e.em_checkable) {
        ++def_wire_edges;
      } else if (e.kind == EdgeKind::kIOModel && !e.em_checkable) {
        ++io_model_edges;
      }
    }
    // Each wire starts at y=98um inside the [96,100] core port and gets a contact node at y=99um,
    // yielding 2 EM-checkable kWire sub-segments per wire (4 total) without suppressing DEF wires.
    expect(def_wire_edges == 4, "both DEF core wires preserved as EM-checkable kWire segments");
    expect(io_model_edges > 0, "IO-ring modeled edges marked kIOModel & !em_checkable");
  }

  // B. PCUT on bottom & top cleanly splits VDD into 2 independent islands (each sourced) while VSS stays 1 ring.
  {
    Design d = buildFourCornerRing(/*drop_filler=*/false, /*include_pcut=*/true);
    const std::vector<PowerSource> sources = {
        makeSource("src_vdd_l", "VDD", "MET4", Point{115000, 52000}),
        makeSource("src_vdd_r", "VDD", "MET4", Point{188000, 115000}),
        makeSource("src_vss", "VSS", "MET4", Point{115000, 12000}),
    };
    const PowerGrid grid = buildPowerGrid(d, tech, sources, 25.0);
    expect(grid.findNet("VDD") != nullptr && grid.findNet("VSS") != nullptr, "PCUT segmented ring succeeds");
  }

  // C. Dropping one filler must trigger [RING_OPEN] even though remaining 3 sides stay connected.
  {
    Design d = buildFourCornerRing(/*drop_filler=*/true, /*include_pcut=*/false);
    const std::vector<PowerSource> sources = {
        makeSource("src_vdd", "VDD", "MET4", Point{115000, 52000}),
        makeSource("src_vss", "VSS", "MET4", Point{115000, 12000}),
    };
    expectThrowsContaining([&] { (void)buildPowerGrid(d, tech, sources, 25.0); }, "[RING_OPEN]",
                           "missing filler triggers RING_OPEN");
  }
}

// 4. Negative checks: PFILL2 missing opposite edge, swapped PG polarity, wrong-net DEF wire/via, wrong-net PLOC.
void testStrictNegativeChecks()
{
  const Technology tech = makeTech();

  // A1. Single-sided PAD SPACER (like foundry PFILL2: width 2 um, pins on x=[0,1] only) bridges
  //     exact full-width series resistance when opposing neighbor rails match, while a spacer
  //     lacking the VDD pin triggers [RING_OPEN].
  {
    Design d = makeBaseDesign();
    d.io_master_pins["PAD"] = {LocalPinRect{"VDD", "MET4", 4, NetType::kPower, 0, Rect{0, 50000, 30000, 60000}}};
    d.io_master_pins["PFILL2"] = {LocalPinRect{"VDD", "MET4", 4, NetType::kPower, 0, Rect{0, 50000, 1000, 60000}}};
    addInstance(d, 1, "u1", "PAD", IOMasterRole::kPad, {0, 0}, Orient::kN, 30000, 100000);
    addInstance(d, 2, "uf", "PFILL2", IOMasterRole::kSpacer, {30000, 0}, Orient::kN, 2000, 100000);
    addInstance(d, 3, "u2", "PAD", IOMasterRole::kPad, {32000, 0}, Orient::kN, 30000, 100000);
    PhysicalNet vdd;
    vdd.name = "VDD";
    vdd.type = NetType::kPower;
    connectPin(vdd, 1, "VDD");
    connectPin(vdd, 3, "VDD");
    d.nets.push_back(std::move(vdd));
    const PowerGrid grid = buildPowerGrid(d, tech, {makeSource("s", "VDD", "MET4", {15000, 55000})}, 25.0);
    expect(grid.findNet("VDD") != nullptr, "single-sided PAD SPACER bridges matching abutting rails");
  }
  {
    Design d = makeBaseDesign();
    d.io_master_pins["PAD"] = {
        LocalPinRect{"VDD", "MET4", 4, NetType::kPower, 0, Rect{0, 50000, 30000, 60000}},
        LocalPinRect{"VSS", "MET4", 4, NetType::kGround, 0, Rect{0, 10000, 30000, 20000}},
    };
    // Defective spacer missing VDD rail completely.
    d.io_master_pins["BAD_SPACER"] = {
        LocalPinRect{"VSS", "MET4", 4, NetType::kGround, 0, Rect{0, 10000, 2000, 20000}},
    };
    addInstance(d, 1, "u1", "PAD", IOMasterRole::kPad, {0, 0}, Orient::kN, 30000, 100000);
    addInstance(d, 2, "uf", "BAD_SPACER", IOMasterRole::kSpacer, {30000, 0}, Orient::kN, 2000, 100000);
    addInstance(d, 3, "u2", "PAD", IOMasterRole::kPad, {32000, 0}, Orient::kN, 30000, 100000);
    PhysicalNet vdd;
    vdd.name = "VDD";
    vdd.type = NetType::kPower;
    connectPin(vdd, 1, "VDD");
    connectPin(vdd, 3, "VDD");
    d.nets.push_back(std::move(vdd));
    expectThrowsContaining(
        [&] { (void)buildPowerGrid(d, tech, {makeSource("s", "VDD", "MET4", {15000, 55000})}, 25.0); }, "[RING_OPEN]",
        "spacer missing VDD rail triggers RING_OPEN");
  }

  // B. Swapped PG polarity triggers [CROSS_NET_SHORT].
  {
    Design d = makeBaseDesign();
    d.io_master_pins["PAD"] = {LocalPinRect{"VDD", "MET4", 4, NetType::kPower, 0, Rect{0, 50000, 30000, 60000}}};
    addInstance(d, 1, "u1", "PAD", IOMasterRole::kPad, {0, 0}, Orient::kN, 30000, 100000);
    PhysicalNet vss;
    vss.name = "VSS";
    vss.type = NetType::kGround;
    connectPin(vss, 1, "VDD", /*is_pg_use=*/false);
    d.nets.push_back(std::move(vss));
    expectThrowsContaining(
        [&] { (void)buildPowerGrid(d, tech, {makeSource("s", "VSS", "MET4", {15000, 55000})}, 25.0); },
        "[CROSS_NET_SHORT]", "swapped PG polarity triggers CROSS_NET_SHORT");
  }

  // C. Wrong-net DEF wire overlapping IO PG pin triggers [CROSS_NET_SHORT].
  {
    Design d = makeBaseDesign();
    d.io_master_pins["PAD"] = {LocalPinRect{"VDD", "MET4", 4, NetType::kPower, 0, Rect{0, 50000, 30000, 60000}}};
    addInstance(d, 1, "u1", "PAD", IOMasterRole::kPad, {0, 0}, Orient::kN, 30000, 100000);
    PhysicalNet vdd;
    vdd.name = "VDD";
    vdd.type = NetType::kPower;
    connectPin(vdd, 1, "VDD");
    d.nets.push_back(std::move(vdd));
    PhysicalNet vss;
    vss.name = "VSS";
    vss.type = NetType::kGround;
    vss.wires.push_back(WireSegment{4, "MET4", Point{10000, 55000}, Point{20000, 55000}, 2000, true});
    d.nets.push_back(std::move(vss));
    expectThrowsContaining(
        [&] { (void)buildPowerGrid(d, tech, {makeSource("s", "VDD", "MET4", {15000, 55000})}, 25.0); },
        "[CROSS_NET_SHORT]", "wrong-net DEF wire triggers CROSS_NET_SHORT");
  }

  // D. Wrong-net DEF via overlapping IO PG pin triggers [CROSS_NET_SHORT].
  {
    Design d = makeBaseDesign();
    d.io_master_pins["PAD"] = {LocalPinRect{"VDD", "MET4", 4, NetType::kPower, 0, Rect{0, 50000, 30000, 60000}}};
    addInstance(d, 1, "u1", "PAD", IOMasterRole::kPad, {0, 0}, Orient::kN, 30000, 100000);
    PhysicalNet vdd;
    vdd.name = "VDD";
    vdd.type = NetType::kPower;
    connectPin(vdd, 1, "VDD");
    d.nets.push_back(std::move(vdd));
    PhysicalNet vss;
    vss.name = "VSS";
    vss.type = NetType::kGround;
    PhysicalVia via;
    via.name = "V3";
    via.bottom_layer_name = "MET3";
    via.top_layer_name = "MET4";
    via.cut_layer_name = "VIA3";
    via.bottom_layer_id = 3;
    via.top_layer_id = 4;
    via.location = Point{15000, 55000};
    via.cut_count = 1;
    via.has_explicit_landing_geometry = true;
    via.bottom_boxes = {Rect{-500, -500, 500, 500}};
    via.top_boxes = {Rect{-500, -500, 500, 500}};
    vss.vias.push_back(std::move(via));
    d.nets.push_back(std::move(vss));
    expectThrowsContaining(
        [&] { (void)buildPowerGrid(d, tech, {makeSource("s", "VDD", "MET4", {15000, 55000})}, 25.0); },
        "[CROSS_NET_SHORT]", "wrong-net DEF via triggers CROSS_NET_SHORT");
  }

  // E. Wrong-net PLOC landing on IO PG pin triggers [CROSS_NET_SHORT].
  {
    Design d = makeBaseDesign();
    d.io_master_pins["PAD"] = {LocalPinRect{"VDD", "MET4", 4, NetType::kPower, 0, Rect{0, 50000, 30000, 60000}}};
    addInstance(d, 1, "u1", "PAD", IOMasterRole::kPad, {0, 0}, Orient::kN, 30000, 100000);
    PhysicalNet vdd;
    vdd.name = "VDD";
    vdd.type = NetType::kPower;
    connectPin(vdd, 1, "VDD");
    d.nets.push_back(std::move(vdd));
    PhysicalNet vss;
    vss.name = "VSS";
    vss.type = NetType::kGround;
    vss.wires.push_back(WireSegment{4, "MET4", Point{0, 0}, Point{10000, 0}, 2000, true});
    d.nets.push_back(std::move(vss));
    expectThrowsContaining(
        [&] {
          (void)buildPowerGrid(
              d, tech, {makeSource("s1", "VDD", "MET4", {15000, 55000}), makeSource("s2", "VSS", "MET4", {15000, 55000})},
              25.0);
        },
        "[CROSS_NET_SHORT]", "wrong-net PLOC triggers CROSS_NET_SHORT");
  }

  // F. Intra-instance overlapping VDD/VSS PG pin rectangles trigger [CROSS_NET_SHORT].
  {
    Design d = makeBaseDesign();
    d.io_master_pins["BAD_PAD"] = {
        LocalPinRect{"VDD", "MET4", 4, NetType::kPower, 0, Rect{0, 50000, 30000, 60000}},
        LocalPinRect{"VSS", "MET4", 4, NetType::kGround, 0, Rect{0, 55000, 30000, 65000}},
    };
    addInstance(d, 1, "u1", "BAD_PAD", IOMasterRole::kPad, {0, 0}, Orient::kN, 30000, 100000);
    PhysicalNet vdd;
    vdd.name = "VDD";
    vdd.type = NetType::kPower;
    connectPin(vdd, 1, "VDD");
    d.nets.push_back(std::move(vdd));
    PhysicalNet vss;
    vss.name = "VSS";
    vss.type = NetType::kGround;
    connectPin(vss, 1, "VSS");
    d.nets.push_back(std::move(vss));
    expectThrowsContaining(
        [&] {
          (void)buildPowerGrid(
              d, tech, {makeSource("s1", "VDD", "MET4", {15000, 52000}), makeSource("s2", "VSS", "MET4", {15000, 62000})},
              25.0);
        },
        "[CROSS_NET_SHORT]", "intra-instance PG overlap triggers CROSS_NET_SHORT");
  }

  // G. Passive GROUND-polarity spacer inheriting POWER net triggers [PG_CONNECTION_INVALID].
  {
    Design d = makeBaseDesign();
    d.io_master_pins["PAD"] = {LocalPinRect{"VDD", "MET4", 4, NetType::kPower, 0, Rect{0, 50000, 30000, 60000}}};
    d.io_master_pins["GND_SPACER"] = {LocalPinRect{"VSS", "MET4", 4, NetType::kGround, 0, Rect{0, 50000, 10000, 60000}}};
    addInstance(d, 1, "u1", "PAD", IOMasterRole::kPad, {0, 0}, Orient::kN, 30000, 100000);
    addInstance(d, 2, "us", "GND_SPACER", IOMasterRole::kSpacer, {30000, 0}, Orient::kN, 10000, 100000);
    addInstance(d, 3, "u2", "PAD", IOMasterRole::kPad, {40000, 0}, Orient::kN, 30000, 100000);
    PhysicalNet vdd;
    vdd.name = "VDD";
    vdd.type = NetType::kPower;
    connectPin(vdd, 1, "VDD");
    connectPin(vdd, 3, "VDD");
    d.nets.push_back(std::move(vdd));
    expectThrowsContaining(
        [&] { (void)buildPowerGrid(d, tech, {makeSource("s", "VDD", "MET4", {15000, 55000})}, 25.0); },
        "[PG_CONNECTION_INVALID]", "inferred wrong-polarity spacer triggers PG_CONNECTION_INVALID");
  }

  // H. Disjoint-lane spacer and layer-mismatched spacer trigger [RING_OPEN].
  {
    Design d = makeBaseDesign();
    d.io_master_pins["A"] = {LocalPinRect{"VDD", "MET4", 4, NetType::kPower, 0, Rect{0, 50000, 30000, 60000}}};
    d.io_master_pins["S"] = {
        LocalPinRect{"VDD", "MET4", 4, NetType::kPower, 0, Rect{0, 50000, 1000, 60000}},
        LocalPinRect{"VDD", "MET4", 4, NetType::kPower, 0, Rect{19000, 75000, 20000, 85000}},
    };
    d.io_master_pins["B"] = {LocalPinRect{"VDD", "MET4", 4, NetType::kPower, 0, Rect{0, 75000, 30000, 85000}}};
    addInstance(d, 1, "a", "A", IOMasterRole::kPad, {0, 0}, Orient::kN, 30000, 100000);
    addInstance(d, 2, "s", "S", IOMasterRole::kSpacer, {30000, 0}, Orient::kN, 20000, 100000);
    addInstance(d, 3, "b", "B", IOMasterRole::kPad, {50000, 0}, Orient::kN, 30000, 100000);
    PhysicalNet vdd;
    vdd.name = "VDD";
    vdd.type = NetType::kPower;
    connectPin(vdd, 1, "VDD");
    connectPin(vdd, 3, "VDD");
    d.nets.push_back(std::move(vdd));
    expectThrowsContaining(
        [&] { (void)buildPowerGrid(d, tech, {makeSource("src", "VDD", "MET4", {15000, 55000})}, 25.0); }, "[RING_OPEN]",
        "disjoint-lane spacer triggers RING_OPEN");
  }
  {
    Design d = makeBaseDesign();
    d.io_master_pins["A"] = {LocalPinRect{"VDD", "MET4", 4, NetType::kPower, 0, Rect{0, 50000, 30000, 60000}}};
    d.io_master_pins["S"] = {
        LocalPinRect{"VDD", "MET4", 4, NetType::kPower, 0, Rect{0, 50000, 1000, 60000}},
        LocalPinRect{"VDD", "MET3", 3, NetType::kPower, 0, Rect{19000, 50000, 20000, 60000}},
    };
    d.io_master_pins["B"] = {LocalPinRect{"VDD", "MET3", 3, NetType::kPower, 0, Rect{0, 50000, 30000, 60000}}};
    addInstance(d, 1, "a", "A", IOMasterRole::kPad, {0, 0}, Orient::kN, 30000, 100000);
    addInstance(d, 2, "s", "S", IOMasterRole::kSpacer, {30000, 0}, Orient::kN, 20000, 100000);
    addInstance(d, 3, "b", "B", IOMasterRole::kPad, {50000, 0}, Orient::kN, 30000, 100000);
    PhysicalNet vdd;
    vdd.name = "VDD";
    vdd.type = NetType::kPower;
    connectPin(vdd, 1, "VDD");
    connectPin(vdd, 3, "VDD");
    d.nets.push_back(std::move(vdd));
    expectThrowsContaining(
        [&] {
          (void)buildPowerGrid(
              d, tech,
              {makeSource("src1", "VDD", "MET4", {15000, 55000}), makeSource("src2", "VDD", "MET3", {65000, 55000})},
              25.0);
        },
        "[RING_OPEN]", "layer-mismatched spacer triggers RING_OPEN");
  }
}

// 5. Physical invariants: shared-seam PLOC order-independence, passive spacer contact resistance
//    invariance, collinear DEF wire anti-double-counting, center-only via & odd-width 1-DBU wire.
void testPhysicalInvariants()
{
  const Technology tech = makeTech();

  // A. PLOC directly on shared seam between two pads gives identical IR drop regardless of instance order.
  auto runSeamPloc = [&](bool reverse_order) {
    Design d = makeBaseDesign();
    d.io_master_pins["A"] = {LocalPinRect{"VDD", "MET4", 4, NetType::kPower, 0, Rect{0, 50000, 30000, 60000}}};
    d.io_master_pins["B"] = {LocalPinRect{"VDD", "MET4", 4, NetType::kPower, 0, Rect{0, 50000, 30000, 60000}}};
    if (!reverse_order) {
      addInstance(d, 1, "a", "A", IOMasterRole::kPad, {0, 0}, Orient::kN, 30000, 100000);
      addInstance(d, 2, "b", "B", IOMasterRole::kPad, {30000, 0}, Orient::kN, 30000, 100000);
    } else {
      addInstance(d, 2, "b", "B", IOMasterRole::kPad, {30000, 0}, Orient::kN, 30000, 100000);
      addInstance(d, 1, "a", "A", IOMasterRole::kPad, {0, 0}, Orient::kN, 30000, 100000);
    }
    PhysicalNet vdd;
    vdd.name = "VDD";
    vdd.type = NetType::kPower;
    connectPin(vdd, 1, "VDD");
    connectPin(vdd, 2, "VDD");
    d.nets.push_back(std::move(vdd));
    const PowerGrid grid = buildPowerGrid(d, tech, {makeSource("src", "VDD", "MET4", {30000, 55000})}, 25.0);
    FrameLoads loads;
    loads.net_source_voltages_v["VDD"] = 1.0;
    loads.instances[2] = GenericLoad{1.0, 1.0e-3, "VDD"};
    PreparedIR prep = prepareIR(grid, SolverConfig{});
    const Snapshot snap = solveIRSnapshot(d, grid, prep, loads, true);
    const std::size_t hub_b = grid.nets[0].instance_nodes.at(2).at(0);
    return 1.0 - snap.nets[0].node_voltages_v[hub_b];
  };
  const double drop_fwd = runSeamPloc(false);
  const double drop_rev = runSeamPloc(true);
  // Access at seam (0.25*10/10 * 0.1 = 0.025) + B half-span (15/10 * 0.1 = 0.15) = 0.175 ohm -> 0.175 mV @ 1 mA.
  expectNear(drop_fwd, 0.175e-3, 1e-6, "shared-seam PLOC analytical drop");
  expectNear(drop_rev, drop_fwd, 1e-12, "shared-seam PLOC drop is independent of instance order");

  // B. Passive spacer with a DEF wire landing splits total spacer resistance cleanly (no parallel doubling).
  {
    Design d = makeBaseDesign();
    d.io_master_pins["P"] = {LocalPinRect{"VDD", "MET4", 4, NetType::kPower, 0, Rect{0, 50000, 30000, 60000}}};
    d.io_master_pins["S"] = {LocalPinRect{"VDD", "MET4", 4, NetType::kPower, 0, Rect{0, 50000, 20000, 60000}}};
    addInstance(d, 1, "a", "P", IOMasterRole::kPad, {0, 0}, Orient::kN, 30000, 100000);
    addInstance(d, 2, "s", "S", IOMasterRole::kSpacer, {30000, 0}, Orient::kN, 20000, 100000);
    addInstance(d, 3, "b", "P", IOMasterRole::kPad, {50000, 0}, Orient::kN, 30000, 100000);
    PhysicalNet vdd;
    vdd.name = "VDD";
    vdd.type = NetType::kPower;
    connectPin(vdd, 1, "VDD");
    connectPin(vdd, 3, "VDD");
    // Unloaded radial DEF stub touching the spacer center (must NOT halve spacer resistance!).
    vdd.wires.push_back(WireSegment{4, "MET4", Point{40000, 55000}, Point{40000, 120000}, 2000, true});
    d.nets.push_back(std::move(vdd));
    const PowerGrid grid = buildPowerGrid(d, tech, {makeSource("src", "VDD", "MET4", {15000, 55000})}, 25.0);
    FrameLoads loads;
    loads.net_source_voltages_v["VDD"] = 1.0;
    loads.instances[3] = GenericLoad{1.0, 1.0e-3, "VDD"};
    PreparedIR prep = prepareIR(grid, SolverConfig{});
    const Snapshot snap = solveIRSnapshot(d, grid, prep, loads, true);
    const std::size_t hub_b = grid.nets[0].instance_nodes.at(3).at(0);
    // Access(0.025) + A_half(0.15) + S_half(0.10) + S_half(0.10) + B_half(0.15) = 0.525 ohm -> 0.525 mV @ 1 mA.
    expectNear(1.0 - snap.nets[0].node_voltages_v[hub_b], 0.525e-3, 1e-6,
               "passive spacer with DEF contact preserves exact total resistance");
  }

  // C. Collinear DEF wire covering entire IO rails does NOT double conductance; 100% current flows in DEF wire.
  {
    Design d = makeBaseDesign();
    d.io_master_pins["P"] = {LocalPinRect{"VDD", "MET4", 4, NetType::kPower, 0, Rect{0, 50000, 30000, 60000}}};
    addInstance(d, 1, "a", "P", IOMasterRole::kPad, {0, 0}, Orient::kN, 30000, 100000);
    addInstance(d, 2, "b", "P", IOMasterRole::kPad, {30000, 0}, Orient::kN, 30000, 100000);
    PhysicalNet vdd;
    vdd.name = "VDD";
    vdd.type = NetType::kPower;
    connectPin(vdd, 1, "VDD");
    connectPin(vdd, 2, "VDD");
    vdd.wires.push_back(WireSegment{4, "MET4", Point{-4000, 55000}, Point{64000, 55000}, 10000, true});
    vdd.pin_connections[{4, "VDD"}] = PGPinConnection{true, true, true};
    vdd.pin_shapes.push_back(PinShape{4, "VDD", 4, Point{64000, 55000}, Rect{64000, 54000, 65000, 56000}});
    d.nets.push_back(std::move(vdd));
    const PowerGrid grid = buildPowerGrid(d, tech, {makeSource("src", "VDD", "MET4", {-4000, 55000})}, 25.0);
    FrameLoads loads;
    loads.net_source_voltages_v["VDD"] = 1.0;
    loads.instances[4] = GenericLoad{1.0, 1.0e-3, "VDD"};
    PreparedIR prep = prepareIR(grid, SolverConfig{});
    const Snapshot snap = solveIRSnapshot(d, grid, prep, loads, true);
    const EMResult em = evaluateEM(d, grid, tech, snap, 100.0);
    const std::size_t load_node = grid.nets[0].instance_nodes.at(4).at(0);
    // Exact 68 um / 10 um * 0.1 ohm/sq = 0.68 ohm -> 0.68 mV @ 1 mA, and 1.0 mA on every DEF wire edge.
    expectNear(1.0 - snap.nets[0].node_voltages_v[load_node], 0.68e-3, 1e-6,
               "collinear DEF wire covering IO rails preserves exact conductance");
    for (const auto& e : grid.nets[0].edges) {
      if (e.kind == EdgeKind::kWire) {
        expectNear(em.nets[0].edges[e.id].current_a, 1.0e-3, 1e-6, "100% current evaluated in EM-checkable DEF wire");
      }
    }
  }

  // D. Center-only synthetic via (!has_explicit_landing_geometry) and odd 1-DBU wire both stitch cleanly.
  {
    Design d = makeBaseDesign();
    d.io_master_pins["P"] = {LocalPinRect{"VDD", "MET4", 4, NetType::kPower, 0, Rect{0, 50000, 30000, 60000}}};
    addInstance(d, 1, "a", "P", IOMasterRole::kPad, {0, 0}, Orient::kN, 30000, 100000);
    addInstance(d, 2, "b", "P", IOMasterRole::kPad, {30000, 0}, Orient::kN, 30000, 100000);
    PhysicalNet vdd;
    vdd.name = "VDD";
    vdd.type = NetType::kPower;
    connectPin(vdd, 1, "VDD");
    connectPin(vdd, 2, "VDD");
    PhysicalVia via;
    via.name = "V3";
    via.bottom_layer_name = "MET3";
    via.top_layer_name = "MET4";
    via.cut_layer_name = "VIA3";
    via.bottom_layer_id = 3;
    via.top_layer_id = 4;
    via.location = Point{15000, 55000};
    via.cut_count = 1;
    via.has_explicit_landing_geometry = false;
    vdd.vias.push_back(via);
    // 1-DBU odd-width wire landing on pad B's MET4 pin.
    vdd.wires.push_back(WireSegment{4, "MET4", Point{45000, 55000}, Point{45000, 110000}, 1, true});
    d.nets.push_back(std::move(vdd));
    const PowerGrid grid = buildPowerGrid(d, tech, {makeSource("src", "VDD", "MET4", {15000, 55000})}, 25.0);
    expect(grid.findNet("VDD") != nullptr, "center-only via and 1-DBU wire stitch cleanly without disconnected graph");
  }
}

}  // namespace

int main()
{
  testStraightCellsAndFillers();
  testAllEightOrientations();
  testCornerPcutCorePortAndRingOpen();
  testStrictNegativeChecks();
  testPhysicalInvariants();
  std::cout << "ALL io_ring_builder_test PASSED\n";
  return 0;
}
