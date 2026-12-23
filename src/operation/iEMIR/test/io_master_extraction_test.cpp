// SPDX-License-Identifier: MulanPSL-2.0
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

#include <gdstk/gdstk.hpp>

#include "Analysis.hpp"
#include "Design.hpp"
#include "GdsMasterReader.hpp"
#include "GridBuilder.hpp"
#include "MasterNetwork.hpp"
#include "PowerSources.hpp"
#include "Technology.hpp"

namespace {

using namespace iemir;

void expect(bool condition, const std::string& message)
{
  if (!condition) {
    throw std::runtime_error("TEST FAILED: " + message);
  }
}

template <typename Fn>
void expectThrowsContaining(Fn&& fn, const std::string& expected_substring, const std::string& label)
{
  try {
    fn();
  } catch (const std::exception& err) {
    const std::string what = err.what();
    if (what.find(expected_substring) == std::string::npos) {
      throw std::runtime_error("TEST FAILED (" + label + "): expected '" + expected_substring + "' in error: " + what);
    }
    return;
  }
  throw std::runtime_error("TEST FAILED (" + label + "): expected exception containing '" + expected_substring
                           + "' but succeeded");
}

Technology makeTestTech()
{
  Technology tech;
  for (const char* name : {"MET1", "MET2", "MET3", "MET4"}) {
    MetalRule m;
    m.name = name;
    m.resistance_per_square = 0.1;
    m.has_em_rule = true;
    m.em_limit_ma_per_um = 1.0;
    tech.addMetalRule(m);
  }
  auto addVia = [&](const char* name, const char* lo, const char* hi) {
    ViaRule v;
    v.name = name;
    v.resistance_per_cut = 1.0;
    v.has_em_rule = true;
    v.em_limit_ma = 1.0;
    v.lower_layer = lo;
    v.upper_layer = hi;
    tech.addViaRule(v);
  };
  addVia("VIA1", "MET1", "MET2");
  addVia("VIA2", "MET2", "MET3");
  addVia("VIA3", "MET3", "MET4");
  return tech;
}

Design makeBaseDesign()
{
  Design d;
  d.name = "io_test";
  d.micron_dbu = 1000;
  d.layer_names = {{1, "MET1"}, {2, "MET2"}, {3, "MET3"}, {4, "MET4"}};
  return d;
}

Polygon2D rectPoly(int32_t x0, int32_t y0, int32_t x1, int32_t y1)
{
  return Polygon2D{{{x0, y0}, {x1, y0}, {x1, y1}, {x0, y1}}};
}

// 1. 45-degree diagonal strip decomposition, point-in-trapezoid, exact internal AND cross-seam resistance.
void testDiagonalPolygonInternalAndSeamResistance()
{
  const Technology tech = makeTestTech();
  Design design = makeBaseDesign();

  // Internal 45-degree strip split horizontally at y=5000: R_center_to_center must equal R_sq = 0.10 Ohm.
  RawMasterGeometry diag_internal;
  diag_internal.master_name = "DIAG_INT";
  diag_internal.width = 20000;
  diag_internal.height = 10000;
  diag_internal.metal_polygons["MET4"] = {
      Polygon2D{{{0, 0}, {10000, 0}, {15000, 5000}, {5000, 5000}}},
      Polygon2D{{{5000, 5000}, {15000, 5000}, {20000, 10000}, {10000, 10000}}},
  };
  const MasterNetwork net = buildMasterNetwork(diag_internal, {}, design, tech, 25.0);
  expect(net.tiles.size() == 2 && net.conductor_count == 1 && net.branches.size() == 1,
         "expected 2 stitched diagonal trapezoids");
  expect(std::abs(net.branches[0].resistance_ohm - 0.1) < 1.e-6,
         "45-degree internal resistance mismatch: " + std::to_string(net.branches[0].resistance_ohm));
  expect(net.tiles[0].containsPoint(7500.0, 2500.0), "interior point must be inside 45-degree trapezoid");
  expect(!net.tiles[0].containsPoint(1000.0, 4000.0), "outside point left of 45-degree edge must be rejected");
  expect(!net.tiles[0].containsPoint(14000.0, 1000.0), "outside point right of 45-degree edge must be rejected");

  // Exact analytical overlap: thin diagonal overlap must be detected, corner-only touch must be rejected.
  const TileOverlapResult diag_ov = exactTileRectOverlap(net.tiles[0], Rect{12400, 4800, 12600, 5000});
  expect(diag_ov.area_dbu2 > 100.0, "exact diagonal overlap must be detected");
  const TileOverlapResult corner_ov = exactTileRectOverlap(net.tiles[0], Rect{15000, 5000, 16000, 6000});
  expect(corner_ov.area_dbu2 == 0.0, "corner-only touch must have zero overlap area");

  // Same 45-degree strip split across an inter-instance seam (y=5000): must ALSO produce 0.10 Ohm!
  RawMasterGeometry bot_master;
  bot_master.master_name = "DIAG_BOT";
  bot_master.width = 20000;
  bot_master.height = 5000;
  bot_master.metal_polygons["MET4"] = {Polygon2D{{{0, 0}, {10000, 0}, {15000, 5000}, {5000, 5000}}}};

  RawMasterGeometry top_master;
  top_master.master_name = "DIAG_TOP";
  top_master.width = 20000;
  top_master.height = 5000;
  top_master.metal_polygons["MET4"] = {Polygon2D{{{5000, 0}, {15000, 0}, {20000, 5000}, {10000, 5000}}}};

  design.io_master_pins["DIAG_BOT"] = {LocalPinRect{"VDD", "MET4", 4, Rect{0, 0, 10000, 1000}}};
  design.io_master_pins["DIAG_TOP"] = {LocalPinRect{"VDD", "MET4", 4, Rect{10000, 4000, 20000, 5000}}};
  design.io_instances = {
      PlacedIOInstance{1, "u_bot", "DIAG_BOT", Point{0, 0}, Orient::kN, 20000, 5000, 0, 0},
      PlacedIOInstance{2, "u_top", "DIAG_TOP", Point{0, 5000}, Orient::kN, 20000, 5000, 0, 0},
  };
  PhysicalNet vdd;
  vdd.name = "VDD";
  vdd.type = NetType::kPower;
  vdd.pin_connections[{1, "VDD"}] = PGPinConnection{true, true, true};
  vdd.pin_connections[{2, "VDD"}] = PGPinConnection{true, true, true};
  design.nets = {std::move(vdd)};

  const std::vector<PowerSource> sources = {PowerSource{"src", Point{7500, 2500}, "MET4", "VDD"}};
  const PowerGrid grid = buildPowerGrid(design, tech, sources, 25.0,
                                        {{"DIAG_BOT", bot_master}, {"DIAG_TOP", top_master}});
  const NetGrid* vdd_grid = grid.findNet("VDD");
  expect(vdd_grid != nullptr && vdd_grid->edges.size() == 1, "expected 1 seam edge between diagonal instances");
  expect(std::abs(vdd_grid->edges[0].resistance_ohm - 0.1) < 1.e-6,
         "45-degree seam resistance must match internal 0.10 Ohm; got "
             + std::to_string(vdd_grid->edges[0].resistance_ohm));
}

// 2. Shared-edge polygon stitching (gdstk split quirk) vs corner-only isolation, plus polygon with keyhole hole.
void testSharedEdgeStitchingAndHolePolygon()
{
  const Technology tech = makeTestTech();
  const Design design = makeBaseDesign();

  RawMasterGeometry raw;
  raw.master_name = "EDGE_STITCH";
  raw.width = 20000;
  raw.height = 20000;
  raw.metal_polygons["MET2"] = {
      rectPoly(2000, 0, 10000, 1000),
      rectPoly(10000, 0, 18000, 1000),
      rectPoly(0, 1000, 2000, 3000),  // Corner-only touch at (2000, 1000)
  };
  // Keyhole-bridged donut on MET3: outer [0,10000]x[0,10000], inner hole [3000,7000]x[3000,7000].
  raw.metal_polygons["MET3"] = {Polygon2D{{
      {0, 0},
      {10000, 0},
      {10000, 10000},
      {0, 10000},
      {0, 3000},
      {3000, 3000},
      {3000, 7000},
      {7000, 7000},
      {7000, 3000},
      {0, 3000},
  }}};

  const MasterNetwork net = buildMasterNetwork(raw, {}, design, tech, 25.0);
  // 2 conductors on MET2 + 1 ring conductor on MET3 = 3 conductors total.
  expect(net.conductor_count == 3,
         "expected 2 MET2 conductors + 1 MET3 keyhole-donut conductor; got " + std::to_string(net.conductor_count));
  double met3_area = 0.0;
  for (const auto& t : net.tiles) {
    if (t.layer_name == "MET3") {
      met3_area += t.area_dbu2;
      expect(!t.containsPoint(5000.0, 5000.0), "hole interior must not be covered by any tile");
    }
  }
  const double expected_donut_area = 10000.0 * 10000.0 - 4000.0 * 4000.0;
  expect(std::abs(met3_area - expected_donut_area) < 1.0, "keyhole-bridged donut area mismatch");
}

// 3. Via cut deduplication & aggregation preserving exact cut_count and R_via / cut_count.
void testViaCutDeduplicationAndAggregation()
{
  const Technology tech = makeTestTech();
  const Design design = makeBaseDesign();

  RawMasterGeometry raw;
  raw.master_name = "VIA_AGG";
  raw.width = 4000;
  raw.height = 4000;
  raw.metal_polygons["MET1"] = {rectPoly(0, 0, 4000, 4000)};
  raw.metal_polygons["MET2"] = {rectPoly(0, 0, 4000, 4000)};
  raw.via_cuts["VIA1"] = {
      RawViaCut{Rect{500, 500, 700, 700}, Point{600, 600}, 0.04},
      RawViaCut{Rect{500, 500, 700, 700}, Point{600, 600}, 0.04},  // Duplicate coincident cut!
      RawViaCut{Rect{1500, 500, 1700, 700}, Point{1600, 600}, 0.04},
      RawViaCut{Rect{500, 1500, 700, 1700}, Point{600, 1600}, 0.04},
      RawViaCut{Rect{1500, 1500, 1700, 1700}, Point{1600, 1600}, 0.04},
  };

  const MasterNetwork net = buildMasterNetwork(raw, {}, design, tech, 25.0);
  expect(net.conductor_count == 1, "4 unique VIA1 cuts must join MET1 and MET2 into 1 conductor");
  int via_branches = 0;
  for (const auto& b : net.branches) {
    if (b.kind == EdgeKind::kVia) {
      ++via_branches;
      expect(b.cut_count == 4, "duplicate physical cut must be deduplicated to cut_count == 4");
      expect(std::abs(b.resistance_ohm - 0.25) < 1.e-9, "R_via must equal 1.0 / 4 = 0.25 Ohm");
      expect(b.via_center == Point{1100, 1100}, "aggregated via centroid mismatch");
    }
  }
  expect(via_branches == 1, "4 parallel cuts between same tile pair must aggregate into 1 branch");
}

// 4. Overlapping DEF wire + GDS metal must NOT double conductance (exact 0.50 Ohm, not 0.25 Ohm).
void testOverlappingDefAndGdsNoConductanceDoubling()
{
  const Technology tech = makeTestTech();
  Design design = makeBaseDesign();

  // Single master [0, 20 um] x [0, 4 um] on MET4: R_sq = 0.1, L = 20 um, W = 4 um -> exact R = 0.1 * 20 / 4 = 0.50 Ohm.
  RawMasterGeometry bar;
  bar.master_name = "BAR";
  bar.width = 20000;
  bar.height = 4000;
  bar.metal_polygons["MET4"] = {rectPoly(0, 0, 20000, 4000)};

  design.instance_name_to_id["u_bar"] = 1;
  design.instance_id_to_name[1] = "u_bar";
  design.instance_id_to_master[1] = "BAR";
  design.instance_name_to_id["u_load"] = 2;
  design.instance_id_to_name[2] = "u_load";
  design.io_master_pins["BAR"] = {LocalPinRect{"VDD", "MET4", 4, Rect{0, 0, 20000, 4000}}};
  design.io_instances = {PlacedIOInstance{1, "u_bar", "BAR", Point{0, 0}, Orient::kN, 20000, 4000, 0, 0}};

  // Identical overlapping DEF wire on [0, 20 um] at y=2 um, width=4 um, plus a short core stub [20, 24 um] (R=0.10 Ohm).
  // Total exact resistance from x=0 to x=24 um = 0.50 + 0.10 = 0.60 Ohm!
  PhysicalNet vdd;
  vdd.name = "VDD";
  vdd.type = NetType::kPower;
  vdd.wires.push_back(WireSegment{4, "MET4", Point{0, 2000}, Point{24000, 2000}, 4000, true});
  vdd.pin_connections[{1, "VDD"}] = PGPinConnection{true, true, true};
  vdd.pin_connections[{2, "VDD"}] = PGPinConnection{true, true, true};
  vdd.pin_shapes.push_back(PinShape{2, "VDD", 4, Point{24000, 2000}, Rect{23900, 1900, 24100, 2100}});
  design.nets = {std::move(vdd)};

  // Place source at x=0 (on DEF wire / left edge of GDS) — wait: place source on a left extension wire [-4, 0]
  // so PLOC does NOT clamp the whole [0, 20] GDS polygon!
  // Extension wire [-4, 0] (R=0.10) + GDS [0, 20] (R=0.50) + extension [20, 24] (R=0.10) = 0.70 Ohm!
  design.nets[0].wires[0] = WireSegment{4, "MET4", Point{-4000, 2000}, Point{24000, 2000}, 4000, true};

  const std::vector<PowerSource> sources = {PowerSource{"src_ext", Point{-4000, 2000}, "MET4", "VDD"}};
  const PowerGrid grid = buildPowerGrid(design, tech, sources, 25.0, {{"BAR", bar}});

  // Solve IR with 1.0 A load at u_load (x=24 um): drop must equal 0.70 V (NOT 0.45 V from doubled conductance!).
  FrameLoads loads;
  loads.net_source_voltages_v["VDD"] = 1.0;
  loads.instances[2] = GenericLoad{1.0, 1.0, "VDD"};

  PreparedIR prepared = prepareIR(grid, SolverConfig{SolverMethod::kHierarchical, 1.e-10, 2000});
  const Snapshot snap = solveIRSnapshot(design, grid, prepared, loads, true);
  const double max_drop = snap.maxDrop();
  expect(std::abs(max_drop - 0.70) < 0.02,
         "overlapping DEF+GDS wire must preserve single-sheet resistance 0.70 Ohm (no doubling); got "
             + std::to_string(max_drop));
}

// Helper to construct a 3-instance IO ring (PAD_L -- PFILL -- PAD_R) with optional faults.
struct SyntheticRingFixture
{
  Technology tech = makeTestTech();
  Design design = makeBaseDesign();
  std::map<std::string, RawMasterGeometry> masters;
  std::vector<PowerSource> sources;
};

SyntheticRingFixture makeRingFixture(bool break_middle_filler, bool source_both_halves, bool omit_landing_via)
{
  SyntheticRingFixture f;

  RawMasterGeometry pad_sup;
  pad_sup.master_name = "PAD_SUP";
  pad_sup.width = 30000;
  pad_sup.height = 100000;
  pad_sup.metal_polygons["MET4"] = {
      rectPoly(0, 80000, 30000, 84000),
      rectPoly(4000, 40000, 26000, 44000),
      rectPoly(0, 10000, 30000, 14000),
  };
  pad_sup.metal_polygons["MET3"] = {rectPoly(10000, 40000, 20000, 84000)};
  if (!omit_landing_via) {
    pad_sup.via_cuts["VIA3"].push_back(RawViaCut{Rect{14000, 41500, 16000, 42500}, Point{15000, 42000}, 2.0});
  }
  pad_sup.via_cuts["VIA3"].push_back(RawViaCut{Rect{14000, 81500, 16000, 82500}, Point{15000, 82000}, 2.0});
  f.masters["PAD_SUP"] = std::move(pad_sup);

  RawMasterGeometry pfill;
  pfill.master_name = "PFILL";
  pfill.width = 10000;
  pfill.height = 100000;
  if (!break_middle_filler) {
    pfill.metal_polygons["MET4"] = {
        rectPoly(0, 80000, 10000, 84000),
        rectPoly(0, 10000, 10000, 14000),
    };
  } else {
    pfill.metal_polygons["MET4"] = {rectPoly(0, 10000, 10000, 14000)};
  }
  f.masters["PFILL"] = std::move(pfill);

  f.design.io_master_pins["PAD_SUP"] = {
      LocalPinRect{"VDD", "MET4", 4, Rect{0, 80000, 30000, 84000}},
      LocalPinRect{"VDD", "MET4", 4, Rect{4000, 40000, 26000, 44000}},
      LocalPinRect{"VSS", "MET4", 4, Rect{0, 10000, 30000, 14000}},
  };
  f.design.io_master_pins["PFILL"] = {
      LocalPinRect{"VDD", "MET4", 4, Rect{0, 80000, 5000, 84000}},
      LocalPinRect{"VSS", "MET4", 4, Rect{0, 10000, 5000, 14000}},
  };

  auto addInst = [&](uint64_t id, const std::string& name, const std::string& master, int32_t ox, int32_t w,
                     Orient orient = Orient::kN) {
    f.design.instance_name_to_id[name] = id;
    f.design.instance_id_to_name[id] = name;
    f.design.instance_id_to_master[id] = master;
    f.design.io_instances.push_back(PlacedIOInstance{id, name, master, Point{ox, 0}, orient, w, 100000, 0, 0});
  };
  addInst(1, "u_pad_l", "PAD_SUP", 0, 30000, Orient::kN);
  addInst(2, "u_fill_m", "PFILL", 30000, 10000, Orient::kN);
  // Place right pad mirrored (kFN = MY) to exercise non-identity orientation transforms!
  addInst(3, "u_pad_r", "PAD_SUP", 40000, 30000, Orient::kFN);

  PhysicalNet vdd;
  vdd.name = "VDD";
  vdd.type = NetType::kPower;
  PhysicalNet vss;
  vss.name = "VSS";
  vss.type = NetType::kGround;
  for (uint64_t id : {1ULL, 2ULL, 3ULL}) {
    vdd.pin_connections[{id, "VDD"}] = PGPinConnection{true, true, true};
    vss.pin_connections[{id, "VSS"}] = PGPinConnection{true, true, true};
  }
  f.design.nets = {std::move(vdd), std::move(vss)};

  f.sources.push_back(PowerSource{"src_vdd_l", Point{15000, 42000}, "MET4", "VDD"});
  f.sources.push_back(PowerSource{"src_vss_l", Point{15000, 12000}, "MET4", "VSS"});
  if (source_both_halves) {
    f.sources.push_back(PowerSource{"src_vdd_r", Point{55000, 42000}, "MET4", "VDD"});
    f.sources.push_back(PowerSource{"src_vss_r", Point{55000, 12000}, "MET4", "VSS"});
  }
  return f;
}

// 5. Full landing-polygon PLOC electrode + strict source scrubbing + real IR solve with current conservation.
void testLandingElectrodeAndRingSolve()
{
  auto f = makeRingFixture(false, false, false);
  const PowerGrid grid = buildPowerGrid(f.design, f.tech, f.sources, 25.0, f.masters);
  const NetGrid* vdd = grid.findNet("VDD");
  const NetGrid* vss = grid.findNet("VSS");
  expect(vdd != nullptr && vss != nullptr, "VDD and VSS net grids must exist");
  expect(vdd->source_node_ids.size() >= 2, "PLOC landing polygon must clamp all tiles of containing polygon");

  bool saw_io_pad_polygon = false;
  for (const auto& rec : grid.source_contacts) {
    if (rec.source_name == "src_vdd_l") {
      expect(rec.contact_kind == "io_pad_polygon", "expected io_pad_polygon contact kind");
      saw_io_pad_polygon = true;
    }
  }
  expect(saw_io_pad_polygon, "missing source contact record for src_vdd_l");

  // Verify strict source-electrode exclusion on BOTH instance_pin_nodes and instance_nodes.
  const auto pin_it = vdd->instance_pin_nodes.find(PinKey{1, "VDD"});
  expect(pin_it != vdd->instance_pin_nodes.end() && !pin_it->second.empty(), "u_pad_l/VDD must have non-source load nodes");
  for (std::size_t nid : pin_it->second) {
    expect(!vdd->nodes[nid].is_source, "internal load contact must never be a source-electrode node");
  }
  // On u_pad_l/VSS, the ONLY VSS polygon IS the clamped MET4 ring bar -> must NOT retain any source node or fallback!
  const auto vss_pin_it = vss->instance_pin_nodes.find(PinKey{1, "VSS"});
  expect(vss_pin_it == vss->instance_pin_nodes.end(),
         "pin whose only exposed terminal is clamped as source must not retain source nodes or remote fallback nodes");

  // Run an actual IR solve with 1 mA load on mirrored u_pad_r (VDD -> VSS) and check positive IR drop & balance.
  FrameLoads loads;
  loads.net_source_voltages_v["VDD"] = 1.2;
  loads.net_source_voltages_v["VSS"] = 0.0;
  loads.instances[3] = std::vector<SupplyLoad>{SupplyLoad{"VDD", "VSS", 1.2, 1.e-3, "VDD", "VSS"}};

  PreparedIR prepared = prepareIR(grid, SolverConfig{SolverMethod::kHierarchical, 1.e-10, 2000});
  const Snapshot snap = solveIRSnapshot(f.design, grid, prepared, loads, false);
  expect(snap.coverage.incomplete_supply_power_w == 0.0, "strict IR solve must have 0 W incomplete power");
  expect(snap.coverage.supplies_without_both_contacts == 0, "strict IR solve must have 0 unmapped supplies");
  expect(snap.maxDrop() > 1.e-4 && snap.maxDrop() < 0.05,
         "expected physically realistic non-zero IR drop across IO ring; got " + std::to_string(snap.maxDrop()));
}

// 6. [RING_OPEN] regressions: missing PFILL, broken seam with sources on BOTH halves, floating landing, missing end-pad metal.
void testRingOpenRegressions()
{
  // Case A: broken filler, single source on left.
  {
    auto f = makeRingFixture(true, false, false);
    expectThrowsContaining([&]() { (void)buildPowerGrid(f.design, f.tech, f.sources, 25.0, f.masters); },
                           "[RING_OPEN]", "missing PFILL metal");
  }
  // Case B: broken filler, PLOC sources on BOTH left and right halves.
  {
    auto f = makeRingFixture(true, true, false);
    expectThrowsContaining([&]() { (void)buildPowerGrid(f.design, f.tech, f.sources, 25.0, f.masters); },
                           "[RING_OPEN]", "broken seam with independently sourced halves");
  }
  // Case C: floating MET4 landing (missing VIA3 to MET3 strap).
  {
    auto f = makeRingFixture(false, false, true);
    expectThrowsContaining([&]() { (void)buildPowerGrid(f.design, f.tech, f.sources, 25.0, f.masters); },
                           "[RING_OPEN]", "floating landing missing VIA3");
  }
  // Case D: end pad missing ALL VDD metal (even though remaining pads form 1 component!).
  {
    auto f = makeRingFixture(false, false, false);
    RawMasterGeometry empty_end;
    empty_end.master_name = "PAD_END_EMPTY";
    empty_end.width = 30000;
    empty_end.height = 100000;
    empty_end.metal_polygons["MET4"] = {rectPoly(0, 10000, 30000, 14000)};  // VSS only, VDD missing!
    f.masters["PAD_END_EMPTY"] = std::move(empty_end);
    f.design.io_master_pins["PAD_END_EMPTY"] = {
        LocalPinRect{"VDD", "MET4", 4, Rect{0, 80000, 30000, 84000}},
        LocalPinRect{"VSS", "MET4", 4, Rect{0, 10000, 30000, 14000}},
    };
    f.design.io_instances[2].master_name = "PAD_END_EMPTY";
    expectThrowsContaining([&]() { (void)buildPowerGrid(f.design, f.tech, f.sources, 25.0, f.masters); },
                           "[RING_OPEN]", "missing VDD metal on end pad");
  }
}

// 7. [CROSS_NET_SHORT] regressions: intra-master, realistic swapped PG (is_pg_use=false), DEF wire, DEF via, corner non-short.
void testCrossNetShortRegressions()
{
  // Case A: intra-master short.
  {
    auto f = makeRingFixture(false, false, false);
    f.masters["PAD_SUP"].metal_polygons["MET4"].push_back(rectPoly(0, 10000, 30000, 84000));
    expectThrowsContaining([&]() { (void)buildPowerGrid(f.design, f.tech, f.sources, 25.0, f.masters); },
                           "[CROSS_NET_SHORT]", "intra-master VDD-VSS short");
  }
  // Case B: realistic swapped PG hookup (IdbAdapter sets is_pg_use=false when USE GROUND pin connects to POWER net!).
  {
    auto f = makeRingFixture(false, false, false);
    f.design.nets[0].pin_connections.erase({3, "VDD"});
    f.design.nets[1].pin_connections.erase({3, "VSS"});
    f.design.nets[0].pin_connections[{3, "VSS"}] = PGPinConnection{true, true, /*is_pg_use=*/false};
    f.design.nets[1].pin_connections[{3, "VDD"}] = PGPinConnection{true, true, /*is_pg_use=*/false};
    expectThrowsContaining([&]() { (void)buildPowerGrid(f.design, f.tech, f.sources, 25.0, f.masters); },
                           "[CROSS_NET_SHORT]", "realistic swapped PG seam short");
  }
  // Case C: DEF wire on VDD overlapping VSS IO metal on MET4.
  {
    auto f = makeRingFixture(false, false, false);
    f.design.nets[0].wires.push_back(WireSegment{4, "MET4", Point{5000, 12000}, Point{25000, 12000}, 2000, true});
    expectThrowsContaining([&]() { (void)buildPowerGrid(f.design, f.tech, f.sources, 25.0, f.masters); },
                           "[CROSS_NET_SHORT]", "DEF wire overlapping wrong-net IO metal");
  }
  // Case D: DEF via on VDD landing directly on VSS IO metal on MET4.
  {
    auto f = makeRingFixture(false, false, false);
    PhysicalVia bad_via;
    bad_via.name = "V3_SHORT";
    bad_via.bottom_layer_name = "MET3";
    bad_via.top_layer_name = "MET4";
    bad_via.cut_layer_name = "VIA3";
    bad_via.bottom_layer_id = 3;
    bad_via.top_layer_id = 4;
    bad_via.location = Point{15000, 12000};
    bad_via.cut_count = 1;
    bad_via.cut_area_um2 = 0.01;
    bad_via.cut_box = Rect{-50, -50, 50, 50};
    bad_via.has_explicit_landing_geometry = true;
    bad_via.bottom_boxes = {Rect{-100, -100, 100, 100}};
    bad_via.top_boxes = {Rect{-100, -100, 100, 100}};
    f.design.nets[0].vias.push_back(std::move(bad_via));
    expectThrowsContaining([&]() { (void)buildPowerGrid(f.design, f.tech, f.sources, 25.0, f.masters); },
                           "[CROSS_NET_SHORT]", "DEF via landing on wrong-net IO metal");
  }
  // Case E: corner-only zero-area DEF wire touch against VSS IO metal must NOT false-trigger [CROSS_NET_SHORT].
  {
    auto f = makeRingFixture(false, false, false);
    // VSS bar is y in [10000, 14000]; place a VDD wire on MET4 from (5000, 15000) to (25000, 15000) width=2000
    // so its bottom edge is y=14000 (zero-area edge touch only), and connect it via a vertical stub up to VDD at y=82000.
    f.design.nets[0].wires.push_back(WireSegment{4, "MET4", Point{15000, 15000}, Point{15000, 82000}, 2000, true});
    // Wait: a vertical wire starting at y=15000 has low_y=15000 (strictly disjoint); test exact edge touch y=14000:
    f.design.nets[0].wires[0] = WireSegment{4, "MET4", Point{15000, 14000}, Point{15000, 82000}, 2000, true};
    const PowerGrid grid = buildPowerGrid(f.design, f.tech, f.sources, 25.0, f.masters);
    expect(grid.findNet("VDD") != nullptr, "zero-area edge touch must not trigger false [CROSS_NET_SHORT]");
  }
}

void writeTestGds(const std::filesystem::path& path, const std::string& cell_name, bool add_text_short,
                  bool add_unresolved_ref, bool add_duplicate_subcell)
{
  gdstk::Library lib{};
  lib.init("test_lib", 1.0e-6, 1.0e-9);

  auto addRect = [](gdstk::Cell* target, double x0, double y0, double x1, double y1, uint32_t layer, uint32_t dtype) {
    auto* poly = static_cast<gdstk::Polygon*>(gdstk::allocate_clear(sizeof(gdstk::Polygon)));
    *poly = gdstk::rectangle(gdstk::Vec2{x0, y0}, gdstk::Vec2{x1, y1}, gdstk::make_tag(layer, dtype));
    target->polygon_array.append(poly);
  };

  auto* cell = static_cast<gdstk::Cell*>(gdstk::allocate_clear(sizeof(gdstk::Cell)));
  cell->init(cell_name.c_str());
  addRect(cell, 0.0, 80.0, 30.0, 84.0, 84, 1);
  addRect(cell, 0.0, 10.0, 30.0, 14.0, 84, 1);
  if (add_text_short) {
    addRect(cell, 0.0, 10.0, 30.0, 84.0, 84, 6);
    addRect(cell, 0.0, 10.0, 30.0, 84.0, 84, 8);
  }
  if (add_unresolved_ref) {
    auto* ref = static_cast<gdstk::Reference*>(gdstk::allocate_clear(sizeof(gdstk::Reference)));
    ref->init("NONEXISTENT_SUBCELL");
    cell->reference_array.append(ref);
  }
  if (add_duplicate_subcell) {
    auto* sub1 = static_cast<gdstk::Cell*>(gdstk::allocate_clear(sizeof(gdstk::Cell)));
    sub1->init("DUP_CHILD");
    addRect(sub1, 1.0, 80.0, 2.0, 84.0, 84, 1);
    auto* sub2 = static_cast<gdstk::Cell*>(gdstk::allocate_clear(sizeof(gdstk::Cell)));
    sub2->init("DUP_CHILD");
    addRect(sub2, 3.0, 80.0, 4.0, 84.0, 84, 1);
    lib.cell_array.append(sub1);
    lib.cell_array.append(sub2);
    auto* ref = static_cast<gdstk::Reference*>(gdstk::allocate_clear(sizeof(gdstk::Reference)));
    ref->init(sub1);
    cell->reference_array.append(ref);
  }

  lib.cell_array.append(cell);
  const gdstk::ErrorCode err = lib.write_gds(path.c_str(), 0, nullptr);
  lib.free_all();
  expect(err == gdstk::ErrorCode::NoError, "failed to write synthetic GDS file: " + path.string());
}

// 8. GdsMasterReader: exact "drawing" strictness (rejecting ALL), origin shift, dedup, duplicate master/subcell, missing master, bad ref.
void testGdsMasterReader()
{
  namespace fs = std::filesystem;
  const fs::path tmp = fs::temp_directory_path() / "iemir_gds_master_reader_test";
  fs::remove_all(tmp);
  fs::create_directories(tmp);

  const fs::path layermap = tmp / "test.layermap";
  {
    std::ofstream out(layermap);
    out << "MET1 drawing 81 1\n"
        << "MET2 drawing 82 1\n"
        << "MET3 drawing 83 1\n"
        << "MET4 drawing 84 1\n"
        << "MET4 text    84 6\n"
        << "MET4 slot    84 8\n"
        << "VIA1 drawing 91 1\n"
        << "VIA2 drawing 92 1\n"
        << "VIA3 drawing 93 1\n";
  }

  const fs::path gds_a = tmp / "lib_a.gds";
  const fs::path gds_dup = tmp / "lib_dup.gds";
  const fs::path gds_badref = tmp / "lib_badref.gds";
  const fs::path gds_dupsub = tmp / "lib_dupsub.gds";
  writeTestGds(gds_a, "PAD_GDS", true, false, false);
  writeTestGds(gds_dup, "PAD_GDS", false, false, false);
  writeTestGds(gds_badref, "PAD_GDS", false, true, false);
  writeTestGds(gds_dupsub, "PAD_GDS", false, false, true);

  const Technology tech = makeTestTech();
  Design design = makeBaseDesign();
  design.io_instances.push_back(
      PlacedIOInstance{1, "u_pad", "PAD_GDS", Point{0, 0}, Orient::kN, 30000, 100000, /*origin_x=*/500, /*origin_y=*/-200});

  // Positive: exact "drawing" extraction ignores text/slot, applies nonzero LEF origin shift, deduplicates identical path.
  {
    const auto extracted = extractMasterGeometries(design, tech, {gds_a, gds_a}, layermap);
    expect(extracted.size() == 1 && extracted.contains("PAD_GDS"), "expected PAD_GDS extracted once");
    const auto& met4 = extracted.at("PAD_GDS").metal_polygons.at("MET4");
    expect(met4.size() == 2, "text/slot purposes must NOT merge the two separate MET4 drawing bars");
    int32_t min_x = std::numeric_limits<int32_t>::max();
    int32_t min_y = std::numeric_limits<int32_t>::max();
    for (const auto& poly : met4) {
      for (const Point& pt : poly.vertices) {
        min_x = std::min(min_x, pt.x);
        min_y = std::min(min_y, pt.y);
      }
    }
    expect(min_x == 500 && min_y == 9800, "nonzero LEF ORIGIN shift (+500, -200) must shift extracted GDS coordinates");
  }

  // Negative: two distinct GDS files defining the same required master -> [GDS_DUPLICATE_MASTER].
  expectThrowsContaining([&]() { (void)extractMasterGeometries(design, tech, {gds_a, gds_dup}, layermap); },
                         "[GDS_DUPLICATE_MASTER]", "duplicate GDS revision");

  // Negative: duplicate referenced subcell within a GDS library -> [GDS_DUPLICATE_MASTER].
  expectThrowsContaining([&]() { (void)extractMasterGeometries(design, tech, {gds_dupsub}, layermap); },
                         "[GDS_DUPLICATE_MASTER]", "duplicate referenced subcell");

  // Negative: unresolved cell reference inside required master -> [GDS_UNRESOLVED_REF].
  expectThrowsContaining([&]() { (void)extractMasterGeometries(design, tech, {gds_badref}, layermap); },
                         "[GDS_UNRESOLVED_REF]", "unresolved SREF");

  // Negative: missing required master -> [GDS_MASTER_MISSING].
  {
    Design missing_design = design;
    missing_design.io_instances[0].master_name = "PAD_MISSING";
    expectThrowsContaining([&]() { (void)extractMasterGeometries(missing_design, tech, {gds_a}, layermap); },
                           "[GDS_MASTER_MISSING]", "missing IO master");
  }

  // Negative: ALL-only layermap entry must be rejected (strict exact "drawing" purpose only).
  {
    const fs::path all_map = tmp / "all_only.layermap";
    std::ofstream out(all_map);
    out << "MET1 ALL 81 1\n"
        << "MET2 drawing 82 1\n"
        << "MET3 drawing 83 1\n"
        << "MET4 drawing 84 1\n"
        << "VIA1 drawing 91 1\n"
        << "VIA2 drawing 92 1\n"
        << "VIA3 drawing 93 1\n";
    out.close();
    expectThrowsContaining([&]() { (void)extractMasterGeometries(design, tech, {gds_a}, all_map); },
                           "[GDS_LAYER_MAP_ERROR]", "ALL-only layermap entry must be rejected");
  }

  // Negative: ambiguous layermap tag collision -> [GDS_LAYER_MAP_ERROR].
  {
    const fs::path bad_map = tmp / "ambiguous.layermap";
    std::ofstream out(bad_map);
    out << "MET1 drawing 81 1\n"
        << "MET2 drawing 81 1\n"
        << "MET3 drawing 83 1\n"
        << "MET4 drawing 84 1\n"
        << "VIA1 drawing 91 1\n"
        << "VIA2 drawing 92 1\n"
        << "VIA3 drawing 93 1\n";
    out.close();
    expectThrowsContaining([&]() { (void)extractMasterGeometries(design, tech, {gds_a}, bad_map); },
                           "[GDS_LAYER_MAP_ERROR]", "ambiguous layermap tag");
  }

  fs::remove_all(tmp);
}

}  // namespace

int main()
{
  testDiagonalPolygonInternalAndSeamResistance();
  testSharedEdgeStitchingAndHolePolygon();
  testViaCutDeduplicationAndAggregation();
  testOverlappingDefAndGdsNoConductanceDoubling();
  testLandingElectrodeAndRingSolve();
  testRingOpenRegressions();
  testCrossNetShortRegressions();
  testGdsMasterReader();
  std::cout << "All iemir_io_master_extraction_test checks passed.\n";
  return 0;
}
