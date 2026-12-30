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
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>

#include "DataManager.hpp"
#include "FRWCapExtractor.hpp"
#include "FieldStackAdapter.hpp"
#include "LayoutSceneBuilder.hpp"
#include "PreRouteCaptabGenerator.hpp"
#include "ircx/itf/Reader.hpp"
#include "RCXInterface.hpp"
#include "Utility.hpp"
#include "signoff/CapLibraryBuilder.hpp"
#include "signoff/CapLibraryIO.hpp"
#include "signoff/CapResponse.hpp"
#include "idm.h"
#include "sfs/sfs.hpp"
#include "../../source/field_solver/sfs/src/sfs/frw/GreenTable.hpp"
#include "../../source/field_solver/sfs/src/sfs/frw/LayeredGreenTable.hpp"

namespace {

void require(bool cond, const std::string& msg)
{
  if (!cond) {
    throw std::runtime_error(msg);
  }
}

bool nearVal(double a, double b, double tol = 1e-6)
{
  return std::abs(a - b) <= tol;
}

class TempDir
{
 public:
  TempDir()
  {
    auto pattern = (std::filesystem::temp_directory_path() / "ircx-fs-test-XXXXXX").string();
    require(mkdtemp(pattern.data()) != nullptr, "cannot create temp dir");
    _dir = pattern;
  }

  ~TempDir()
  {
    std::error_code ec;
    std::filesystem::remove_all(_dir, ec);
  }

  const std::filesystem::path& path() const { return _dir; }

  std::string write(const std::string& rel, const std::string& content) const
  {
    const auto p = _dir / rel;
    std::filesystem::create_directories(p.parent_path());
    std::ofstream ofs(p);
    require(static_cast<bool>(ofs), "failed to write " + p.string());
    ofs << content;
    return p.string();
  }

 private:
  std::filesystem::path _dir;
};

void testProcessModelSafeguards()
{
  using Adapter = ircx::field_solver::FieldStackAdapter;
  const std::string wire = "CONDUCTOR M {THICKNESS=.2 WMIN=.1 SMIN=.1 RPSQ=.1 ";
  const std::string film = "DIELECTRIC D {THICKNESS=.4 ER=4 ";
  const std::string grid = "{WIDTHS {.1} SPACINGS {.1} VALUES {.01}}";
  const auto blocked = [&](const std::string& input, const std::string& field) {
    auto parsed = ircx::itf::parse("REFERENCE_DIRECTION=HORIZONTAL " + input);
    require(bool(parsed), "invalid safeguard fixture " + field);
    try {
      (void) Adapter::build(*parsed.technology);
    } catch (const std::runtime_error& error) {
      require(std::string(error.what()).find(field) != std::string::npos, "wrong field in stack error for " + field);
      return;
    }
    throw std::runtime_error("field stack ignored " + field);
  };

  for (const std::string entry :
       {"ER_TABLE {(A 4)}", "ER_VS_SI_SPACING {(.1 4)}", "LATERAL_CAP_SCALING_VS_SPACING {(.1 1)}", "LATERAL_CAP_SCALING_VS_SI_SPACING {(.1 1)}"})
    blocked(film + entry + "}" + wire + "}", entry.substr(0, entry.find(' ')));
  blocked(film + "DAMAGE_ER=3 SIDE_DAMAGE_THICKNESS_VS_WIDTH_AND_SPACING " + grid + "}" + wire + "}", "SIDE_DAMAGE_THICKNESS_VS_WIDTH_AND_SPACING");
  const std::string coat = "DIELECTRIC C {IS_CONFORMAL ASSOCIATED_CONDUCTOR=M THICKNESS=0 ER=3 ";
  blocked(coat + "SW_T_VS_WIDTH_AND_SPACING " + grid + "}" + film + "}" + wire + "}", "SW_T_VS_WIDTH_AND_SPACING");
  blocked(coat + "MEASURED_FROM_CONDUCTOR TW_T=.01}" + film + "}" + wire + "}", "MEASURED_FROM_CONDUCTOR");
  for (const std::string entry :
       {"AIR_GAP_VS_SPACING {SPACINGS {.1} AIR_GAP_WIDTHS {.05} AIR_GAP_THICKNESSES {.1} AIR_GAP_BOTTOM_HEIGHTS {0}}",
        "DIELECTRIC_FILL_VS_SI_SPACING {SPACINGS {.1} WIDTHS {.05} THICKNESSES {.1} BOTTOM_HEIGHTS {0} SIDE_TANGENTS {0} ERS {2}}",
        "DIELECTRIC_FILL_EMULATION_VS_SI_SPACING {SI_SPACINGS {.1} LENGTHS {1} VALUES {2}}", "BOTTOM_DIELECTRIC_ER=4 BOTTOM_DIELECTRIC_THICKNESS=.02",
        "FILL_RATIO=.3 FILL_WIDTH=.1 FILL_SPACING=.1", "SIDE_TANGENT_VS_SI_WIDTH_AND_SPACING {WIDTHS {.1} SPACINGS {.1} VALUES {.01}}",
        "ETCH_VS_WIDTH_AND_SPACING {NUMBER_OF_MASKS=1 MASKS(1,1) {WIDTHS {.1} SPACINGS {.1} VALUES {0}}}",
        "LINE_END_EXTENSION_TABLE PARALLEL_TO_REFERENCE {NUMBER_OF_WIDTHS=1 WIDTH1=.1 {SPACINGS {.1} WIDTH2S {.1} VALUES {.01}}}",
        "CUT_END_EXTENSION_TABLE PARALLEL_TO_REFERENCE {SPACINGS {.1} VALUES {.01}} LINE_END_EXTENSION_TABLE PARALLEL_TO_REFERENCE "
        "{NUMBER_OF_WIDTHS=1 WIDTH1=.1 {SPACINGS {.1} WIDTH2S {.1} VALUES {.01}}}"})
    blocked(film + "}" + wire + entry + "}", entry.substr(0, entry.find_first_of(" =")));
  blocked(film + "}" + wire + "ETCH_VS_WIDTH_AND_SPACING PARALLEL_TO_REFERENCE " + grid + "ETCH_VS_WIDTH_AND_SPACING PERPENDICULAR_TO_REFERENCE " + grid + "}",
          "ETCH_VS_WIDTH_AND_SPACING");
  const auto ild = [&](const std::string& key, bool strict) {
    const auto input = "TECHNOLOGY=Stack REFERENCE_DIRECTION=HORIZONTAL " + wire
                       + "POLYNOMIAL_BASED_THICKNESS_VARIATION {DENSITY_POLYNOMIAL_ORDERS {0} WIDTH_POLYNOMIAL_ORDERS {0} POLYNOMIAL_COEFFICIENTS {0}}"
                         "ILD_VS_WIDTH_AND_SPACING {" + key + "=D WIDTHS {.1} SPACINGS {.1} THICKNESS_CHANGES {.01}}}" + film + "}";
    const auto parsed = ircx::itf::parse(input, {.strict = strict});
    require(bool(parsed), "invalid ILD fixture for " + key);
    return Adapter::build(*parsed.technology);
  };
  const auto strict = ild("DIELECTRIC", true);
  require(strict.capacitance_issue && strict.capacitance_issue->find("ILD_VS_WIDTH_AND_SPACING") != std::string::npos && !strict.via_capacitance_issue
              && !strict.resistance_issue,
          "strict ILD must only restrict wire capacitance extraction");
  for (const auto* key : {"DIELECTRIC", "DIELECTRIC_LAYER"}) {
    const auto compatible = ild(key, false);
    require(!compatible.capacitance_issue && !compatible.resistance_issue && nearVal(compatible.routing_layers.front().z0, .4),
            "compatible ILD must use nominal elevations");
    require(Adapter::processFingerprint(compatible) == Adapter::processFingerprint(strict), "ILD parser mode changed the nominal fingerprint");
  }
  blocked(film + "}" + wire + "} TSV T {FROM=M TO=B RHO=.1 AREA=1 THICKNESS=2 INSULATION_THICKNESS=.1 INSULATION_ER=4}"
          "CONDUCTOR B {THICKNESS=.2 RPSQ=1}", "TSV");
  const auto nominal = ircx::itf::parse(film + "}" + wire + "}");
  const auto top = ircx::itf::parse(film + "}" + wire + "ETCH_VS_WIDTH_AND_SPACING ETCH_FROM_TOP " + grid + "}");
  require(nominal && top, "failed to parse nominal stack fixtures");
  const auto restricted = Adapter::build(*top.technology);
  require(Adapter::processFingerprint(restricted) == Adapter::processFingerprint(Adapter::build(*nominal.technology)),
          "extraction limitation changed the nominal stack fingerprint");
  bool rejected = false;
  try {
    (void) ircx::field_solver::signoff::CapLibraryBuilder::buildFromStack(restricted, {});
  } catch (const std::runtime_error& error) {
    rejected = std::string(error.what()).find("ETCH_VS_WIDTH_AND_SPACING") != std::string::npos;
  }
  require(rejected, "unsupported top-edge etch escaped library characterization");

  const auto via = ircx::itf::parse(film + "}" + wire + "} VIA V {FROM=SUBSTRATE TO=M AREA=.01 RPV=4 CAPACITIVE_ONLY_ETCH=.002 "
                                    "RPV_VS_COVERAGE {VIA_SIZE {.1 .1} COV_X {.1} COV_Y {.1} VALUES {3}}}");
  require(bool(via), "invalid via fixture");
  const auto stack = Adapter::build(*via.technology);
  require(!stack.capacitance_issue && stack.via_capacitance_issue, "via etch must be isolated from wire characterization");
  require(!stack.via_layers.at(0).r_via_ohm && stack.resistance_issue && stack.resistance_issue->find("RPV_VS_COVERAGE") != std::string::npos,
          "unavailable coverage resistance exposed as nominal");
}

void testFieldStackAdapter()
{
  TempDir tmp;
  // Mirrors CX55 top-to-bottom ITF quirks:
  // - RDL sticking above top dielectric PASS
  // - GATE/DIFFUSION conductors excluded from routing_layers
  // - Zero-thickness spacer with MEASURED_FROM=TOP_OF_CHIP
  // - Overlapping ILD1a (er=7, MEASURED_FROM=TOP_OF_CHIP) inside ILD1b1 (er=4, MEASURED_FROM=GOX)
  // - HALF_NODE_SCALE_FACTOR = 0.9
  const std::string itf_path = tmp.write("cx_mock.itf", R"(
TECHNOLOGY = CX_MOCK
HALF_NODE_SCALE_FACTOR = 0.9

DIELECTRIC PASS   { THICKNESS = 0.40  ER = 7.0 }
CONDUCTOR  M2     { THICKNESS = 0.22  WMIN = 0.09  SMIN = 0.09  RPSQ = 0.08 }
DIELECTRIC IMD1   { THICKNESS = 0.25  ER = 3.0 }
CONDUCTOR  M1     { THICKNESS = 0.18  WMIN = 0.081 SMIN = 0.081 RPSQ = 0.11 }
DIELECTRIC ILD1b1 { THICKNESS = 0.31  ER = 4.0  MEASURED_FROM = GOX }
DIELECTRIC ILD1a  { THICKNESS = 0.035 ER = 7.0  TW_T = 0.027 SW_T = 0.021 MEASURED_FROM = TOP_OF_CHIP }
DIELECTRIC PO_SP1 { THICKNESS = 0.0   ER = 4.0  TW_T = 0.0   SW_T = 0.004 MEASURED_FROM = TOP_OF_CHIP }
CONDUCTOR  NPOLY  { LAYER_TYPE = GATE THICKNESS = 0.10 WMIN = 0.054 SMIN = 0.108 RPSQ = 11.1 }
DIELECTRIC GOX    { THICKNESS = 0.002 ER = 4.0 }
DIELECTRIC FOX    { THICKNESS = 0.318 ER = 4.0 }

VIA V1 { FROM = M1 TO = M2 AREA = 0.02 RPV_VS_AREA { (0.01,4) (0.03,2) } }
)");

  const std::string map_path = tmp.write("cell.map", R"(
* Layer map comment line
conducting_layers
  MET1  M1
  MET2  M2
  POLY  NPOLY

via_layers
  VIA1  V1
)");

  const auto parsed = ircx::itf::readFile(itf_path);
  require(static_cast<bool>(parsed), "failed to parse mock ITF");

  // Once resolved, stack elevations are independent of the declaration records.
  auto resolved = *parsed.technology;
  resolved.declaration_order.clear();
  resolved.globals.background_er = 1.25;
  resolved.stack->conductors.back().z1 = 1.25;
  resolved.stack->vias.front().z1 = .85;
  const auto adapted = ircx::field_solver::FieldStackAdapter::build(resolved);
  require(adapted.routing_layers.back().z1 == 1.25 && adapted.via_layers.front().z1 == .85 && adapted.background_er == 1.25,
          "adapter did not use the resolved nominal stack");

  const auto map = ircx::field_solver::FieldStackAdapter::readLayerMapFile(map_path);
  require(map.process_to_design.at("M1") == "MET1", "M1 should map to MET1");
  require(map.process_to_design.at("M2") == "MET2", "M2 should map to MET2");
  require(map.process_to_design.at("V1") == "VIA1", "V1 should map to VIA1");

  const auto stack = ircx::field_solver::FieldStackAdapter::build(*parsed.technology, &map);
  require(nearVal(stack.geometry_scale, 0.9), "expected geometry_scale = 0.9");
  require(stack.routing_layers.size() == 2, "GATE conductor NPOLY must be excluded from routing_layers");

  // Bottom stack: FOX [0, 0.318], GOX [0.318, 0.320]
  // ILD1b1 measured from GOX top (0.320): [0.320, 0.630]
  // ILD1a  [0.320, 0.355] (er=7) overlaps ILD1b1 [0.320, 0.630] (er=4)
  // M1 sits at [0.630, 0.810]
  // IMD1 [0.630, 0.880] -> M2 sits at [0.880, 1.100]
  const auto& m1 = stack.routing_layers[0];
  const auto& m2 = stack.routing_layers[1];
  require(m1.design_name == "MET1" && m1.process_name == "M1", "first routing layer must be MET1");
  require(m2.design_name == "MET2" && m2.process_name == "M2", "second routing layer must be MET2");
  require(nearVal(m1.z0, 0.630) && nearVal(m1.z1, 0.810), "unexpected M1 z interval");
  require(nearVal(m2.z0, 0.880) && nearVal(m2.z1, 1.100), "unexpected M2 z interval");

  // Check disjoint contiguous dielectric slabs
  require(!stack.dielectric_layers.empty(), "dielectric slabs must not be empty");
  double prev_z = 0.0;
  bool found_nitride_liner = false;
  for (const auto& d : stack.dielectric_layers) {
    require(nearVal(d.z0, prev_z, 1e-6), "dielectric slabs must be contiguous");
    require(d.z1 > d.z0 && d.er >= 1.0, "dielectric slab must have positive thickness and er >= 1");
    if (nearVal(d.z0, 0.320) && nearVal(d.z1, 0.355)) {
      require(nearVal(d.er, 7.0), "ILD1a [0.320, 0.355] should preserve er=7.0 over ILD1b1");
      found_nitride_liner = true;
    }
    prev_z = d.z1;
  }
  require(found_nitride_liner, "missing decomposed ILD1a nitride slab");

  // Check via V1 -> VIA1 spans [M1.z1, M2.z0] = [0.810, 0.880]
  const auto* v1 = stack.findViaByProcessName("V1");
  require(v1 != nullptr && v1->design_name == "VIA1", "VIA1 must be resolved");
  require(nearVal(v1->z0, 0.810) && nearVal(v1->z1, 0.880), "VIA1 must span [M1.z1, M2.z0]");
  require(v1->r_via_ohm && nearVal(*v1->r_via_ohm, 8.0 / 3.0), "VIA1 must interpolate conductance at its reference area");
}

void testCaptabGeneratorAndScaling()
{
  TempDir tmp;
  const std::string process = R"(
TECHNOLOGY = SIMPLE
HALF_NODE_SCALE_FACTOR = 0.9
DIELECTRIC TOP  { THICKNESS = 0.40 ER = 4.0 }
CONDUCTOR  M2   { THICKNESS = 0.20 WMIN = 0.09  SMIN = 0.09  RPSQ = 0.08 }
DIELECTRIC IMD1 { THICKNESS = 0.20 ER = 3.5 }
CONDUCTOR  M1   { THICKNESS = 0.18 WMIN = 0.081 SMIN = 0.081 RPSQ = 0.11 }
DIELECTRIC ILD0 { THICKNESS = 0.30 ER = 4.0 }
VIA V1 { FROM = M1 TO = M2 AREA = 0.006561 RPV = 2.0
)";
  const auto nominal = ircx::itf::parse(process + "}");
  const std::string itf_path
      = tmp.write("simple.itf", process + "ETCH_VS_WIDTH_AND_LENGTH CAPACITIVE_ONLY {WIDTHS {.081} LENGTHS {.081} VALUES {(.001 .002)}}}");
  const std::string map_path = tmp.write("simple.map", "MET1 M1\nMET2 M2\nVIA1 V1\n");

  const auto parsed = ircx::itf::readFile(itf_path);
  require(nominal && parsed, "failed to parse simple.itf");
  const auto map = ircx::field_solver::FieldStackAdapter::readLayerMapFile(map_path);
  const auto stack = ircx::field_solver::FieldStackAdapter::build(*parsed.technology, &map);
  require(!stack.capacitance_issue && !stack.resistance_issue && stack.via_layers.at(0).r_via_ohm == 2.0, "via etch blocked wire or resistance evaluation");
  ircx::Database db;
  db.get_layout_data().set_dbu_per_micron(1000);
  bool rejected = false;
  try {
    (void) ircx::field_solver::LayoutSceneBuilder::build(db, stack);
  } catch (const std::runtime_error& error) {
    rejected = std::string(error.what()).find("ETCH_VS_WIDTH_AND_LENGTH") != std::string::npos;
  }
  require(rejected, "3D scene lost the via etch restriction without an active corner");

  ircx::field_solver::PreRouteCaptabOptions pre_route;
  pre_route.full_widths = false;
  pre_route.spacing_ratios = {1.0, 4.0};
  pre_route.fdm_config = sfs::fdm::FDM2DConfig::fast();
  pre_route.num_threads = 2;
  const auto table = ircx::field_solver::PreRouteCaptabGenerator::generate(stack, pre_route);
  require(table.vias.size() == 1 && table.vias.front().r_via_ohm == 2.0, "via etch changed pre-route resistance");

  ircx::field_solver::signoff::CapLibraryBuildOptions options;
  options.preset = ircx::field_solver::signoff::SamplingPreset::kFast;
  options.fdm_config = sfs::fdm::FDM2DConfig::fast();
  options.num_threads = 8;
  const auto lib = ircx::field_solver::signoff::CapLibraryBuilder::build(*parsed.technology, options);
  require(lib.header.half_node_scale == .9, "scale lost");
  require(lib.header.process_fingerprint == ircx::field_solver::FieldStackAdapter::processFingerprint(stack),
          "design aliases affected process fingerprint");
  const auto plain = ircx::field_solver::FieldStackAdapter::build(*nominal.technology);
  require(lib.header.process_fingerprint == ircx::field_solver::FieldStackAdapter::processFingerprint(plain), "via etch changed wire fingerprint");
  auto modified = stack;
  auto& layer = modified.routing_layers.front();
  auto& dielectric = modified.raw_dielectrics.front();
  for (auto* field : {&modified.geometry_scale, &layer.z0, &layer.z1, &layer.wmin, &layer.smin, &layer.side_tangent,
                      &layer.capacitive_etch, &dielectric.z0, &dielectric.z1, &dielectric.er}) {
    const double saved = *field;
    *field = std::nextafter(saved, 1000.);
    require(lib.header.process_fingerprint != ircx::field_solver::FieldStackAdapter::processFingerprint(modified),
            "process fingerprint lost a geometry change");
    *field = saved;
  }
  require(lib.layerIndex("M1") == 0 && !lib.layerIndex("MET1"), "table must use process names");
  const auto response = ircx::signoff::evaluateBase(lib, {{0}, .09 * stack.geometry_scale, {}, {}});
  require(response.status == ircx::signoff::QueryStatus::kOk && response.c_ref > 0., "physical width lookup failed");
}

void testNativeSignoffFixture()
{
  const auto dir = std::filesystem::path(__FILE__).parent_path() / "fixtures" / "native";
  const auto parsed = ircx::itf::readFile((dir / "nominal.itf").string());
  require(static_cast<bool>(parsed), "cannot read native test ITF");
  const auto stack = ircx::field_solver::FieldStackAdapter::build(*parsed.technology);
  const auto lib = ircx::signoff::readCapLibraryFile((dir / "nominal.captab").string());
  require(lib.layers.size() == 7 && lib.header.process_fingerprint == ircx::field_solver::FieldStackAdapter::processFingerprint(stack),
          "regenerate nominal.captab for the current nominal.itf");
  for (auto it = lib.axes.begin(); it != lib.axes.end(); ++it) {
    require(std::find(lib.axes.begin(), it, *it) == it, "duplicate axes in generated library");
  }

  // Check independent examples with bounding planes, a reverse span of four and interior screens.
  using ircx::signoff::ContextId;
  using ircx::signoff::ResponseKind;
  auto require_response = [&](ResponseKind kind, ContextId ctx) {
    const auto* tensor = lib.findTensor(kind, ctx);
    require(tensor != nullptr, "missing required response in generated library");
    auto incomplete = lib;
    incomplete.tensors.erase(incomplete.tensors.begin() + (tensor - lib.tensors.data()));
    try {
      incomplete.validate();
    } catch (const std::runtime_error& error) {
      require(std::string(error.what()).find("missing") != std::string::npos, error.what());
      return;
    }
    throw std::runtime_error("incomplete signoff inventory accepted");
  };
  require_response(ResponseKind::kIsolated, {3, 1, 5});
  require_response(ResponseKind::kLateralSide, {3, 1, 5});
  require_response(ResponseKind::kLateralInteraction, {3, 1, 5});
  require_response(ResponseKind::kLayerPair, {5, ContextId::kSubstrate, ContextId::kOpen, 1});
  require_response(ResponseKind::kLayerPairSide, {3, 1, 5, 4});
  require_response(ResponseKind::kLayerPairInteraction, {3, 1, 5, 4});
  require_response(ResponseKind::kTransmission, {1, ContextId::kNone, ContextId::kNone, 5, 4});
  require_response(ResponseKind::kTransmissionInteraction, {1, ContextId::kNone, ContextId::kNone, 5, 2, 4});
}

void testFDM3DLayeredPlates()
{
  sfs::Scene3D scene;
  scene.boundary = sfs::DomainBoundary3D::all_neumann(sfs::Box3D(0, 0, 0, 1, 0.5, 1));
  scene.dielectric_layers = {{-0.5, 0.5, 4.0}, {0.5, 1.5, 2.0}};
  scene.conductors.emplace_back(0, 0, 0.875, 1, 0.5, 1, "top");
  scene.conductors.emplace_back(0, 0, 0, 1, 0.5, 0.125, "bottom");
  const double expected = sfs::EPS0 * 0.5 / (0.375 / 4.0 + 0.375 / 2.0);

  const auto config = sfs::ConfigBuilder::fdm3d({{"h_min", 0.125}, {"preset", "fast"}, {"use_uniform_grid", true},
                                                 {"rtol", 1e-11}, {"num_threads", 2}});
  sfs::fdm::FDM3DSolver solver(config);
  const auto top = solver.solve(scene);
  require(top.stats.converged && top.stats.achieved_error <= config.rtol && top.stats.num_unknowns == 9 * 5 * 5,
          "FDM3D must clip the dielectric stack at the closed domain and respect explicit grid overrides");
  require(nearVal(top.capacitances[0], expected, 1e-8 * expected) && nearVal(top.capacitances[1], -expected, 1e-8 * expected),
          "FDM3D series dielectric plate charge must agree with the analytic solution");

  require(!solver.apply_config({{"h_min", 0.01}, {"linear_solver", "hypre"}}).ok() && solver.config() == config,
          "unsupported backends must not partially apply a configuration");
  solver.set_config(sfs::ParamTable{{"solver_3d", "ldlt"}, {"num_threads", 1}});
  const auto bottom = solver.solve(scene, 1);
  require(bottom.stats.converged && nearVal(bottom.capacitances[0], top.capacitances[1], 1e-8 * expected)
              && nearVal(bottom.total_self_capacitance(), expected, 1e-8 * expected),
          "FDM3D direct and iterative solves must agree under reciprocal excitation");

  scene.ground_shields.emplace_back(0, 0, 0.375, 1, 0.5, 0.5);
  const auto screened = solver.solve(scene);
  require(nearVal(screened.capacitances[1], 0.0, 1e-12)
              && nearVal(screened.ground_capacitance(), sfs::EPS0 * 2.0 * 0.5 / 0.375, 1e-12),
          "a full grounded screen must terminate the upper plate flux without coupling to the lower plate");
  scene.conductors[0].shield_blocks.emplace_back(0, 0, 0.75, 1, 0.5, 0.875);
  require(solver.check_support(scene).code == sfs::ErrorCode::UnsupportedFeature,
          "FDM3D must not silently ignore passive pin shields");
}

void testFDM3DWireSlice()
{
  sfs::Scene2D section;
  section.dielectric_layers = {{0, 0.4, 3.9}, {0.4, 1.2, 2.7}};
  section.conductors.emplace_back(-0.1, 0.4, 0.1, 0.65);
  section.conductors.emplace_back(0.25, 0.4, 0.45, 0.65);
  section.conductors.emplace_back(-0.5, 0.9, 0.5, 1.1);
  constexpr double length = 0.8;
  sfs::Scene3D slice;
  slice.boundary = sfs::DomainBoundary3D::wire_slice_y();
  slice.dielectric_layers = section.dielectric_layers;
  for (const auto& cond : section.conductors) {
    const auto& box = cond.blocks.front();
    slice.conductors.emplace_back(box.xl, 0, box.zl, box.xr, length, box.zr);
  }

  auto cfg = sfs::fdm::FDM3DConfig::balanced();
  cfg.grid.h_min = 0.08;
  cfg.grid.open_padding_z = 0.75;
  cfg.linear_solver = sfs::fdm::LinearSolver3D::EIGEN_ICCG;
  cfg.rtol = 1e-10;
  sfs::fdm::FDM2DConfig cfg2;
  cfg2.grid = cfg.grid;
  const auto ref = sfs::fdm::FDM2DSolver(cfg2).solve(section);
  sfs::fdm::FDM3DSolver solver(cfg.to_table());
  const auto row = solver.solve(slice);
  require(row.stats.converged, "nonuniform FDM3D wire slice must converge");
  for (std::size_t j = 0; j < section.conductors.size(); ++j) {
    require(nearVal(row.capacitances[j] / length, ref.capacitances[j], 1e-7 * ref.total_self_capacitance()),
            "Y-Neumann FDM3D slice must reproduce the 2D Maxwell row per micron");
  }
  solver.set_config(sfs::ParamTable{{"max_iters", 1}});
  const auto limited = solver.solve(slice);
  require(!limited.stats.converged && limited.stats.has_warning(sfs::SolveWarning::kMaxItersReached)
              && limited.stats.iterations == 1 && limited.stats.achieved_error > cfg.rtol,
          "an exhausted ICCG iteration budget must be reported, not retried with a larger budget");
}

void testFDM3DBoundaries()
{
  sfs::Scene3D scene;
  scene.dielectric_layers = {{0, 0.5, 3.0}};
  scene.conductors.emplace_back(0, 0, 0, 0.25, 0.25, 0.25);
  scene.boundary = sfs::DomainBoundary3D::all_neumann();
  scene.boundary.zr = sfs::BoundaryMode::Open;
  sfs::fdm::FDM3DSolver solver({{"h_min", 0.25}, {"use_uniform_grid", true}, {"open_padding_z", 0.25}});
  // The four equivalent open-face nodes have one vertical cell in series with a Robin length r^2 / r_z.
  const double eps_area = sfs::EPS0 * 3.0 * 0.25 * 0.25;
  const double robin_length = (2 * 0.125 * 0.125 + 0.375 * 0.375) / 0.375;
  const auto open = solver.solve(scene);
  require(nearVal(open.ground_capacitance(), eps_area / (0.25 + robin_length), 1e-12),
          "open top must include the far-field Robin term");
  scene.boundary.zr = sfs::BoundaryMode::Grounded;
  const auto closed = solver.solve(scene);
  require(closed.stats.num_unknowns == 0 && closed.stats.converged && nearVal(closed.ground_capacitance(), eps_area / 0.25, 1e-12),
          "fixed-to-fixed flux must be retained even with no free grid nodes");

  // Both a product of individually small axes and a single oversized axis must fail before grid allocation.
  for (const auto& box : {sfs::Box3D(0, 0, 0, 1024, 1024, 1024), sfs::Box3D(0, 0, 0, 1e9, 1, 1)}) {
    scene.conductors[0].blocks[0] = box;
    try {
      solver.solve(scene);
      require(false, "FDM3D grid exceeding the index range was accepted");
    } catch (const sfs::OutOfRangeError& error) {
      require(error.error_code() == sfs::ErrorCode::IndexOutOfRange, "oversized grid must report an index error");
    }
  }
}

void testInterfaceCommandsAndFRWPipeline()
{
  TempDir tmp;
  const std::string itf_path = tmp.write("frw.itf", R"(
TECHNOLOGY = FRW_MOCK
HALF_NODE_SCALE_FACTOR = 0.9
DIELECTRIC TOP  { THICKNESS = 0.40 ER = 4.0 }
CONDUCTOR  M2   { THICKNESS = 0.20 WMIN = 0.09  SMIN = 0.09  RPSQ = 0.08 }
DIELECTRIC IMD1 { THICKNESS = 0.20 ER = 3.5 }
CONDUCTOR  M1   { THICKNESS = 0.18 WMIN = 0.081 SMIN = 0.081 RPSQ = 0.11 }
DIELECTRIC ILD0 { THICKNESS = 0.30 ER = 4.0 }
VIA V1 { FROM = M1 TO = M2 AREA = 0.006561 RPV = 2.0 }
)");
  const std::string map_path = tmp.write("frw.map", "conducting_layers\nMET1 M1\nMET2 M2\nvia_layers\nVIA1 V1\n");
  const std::string captab_path = (tmp.path() / "frw.captab").string();

  // 1. Standalone signoff captab_gen before init_rcx
  RCXI.useFS({{"-preset", std::string("fast")}});
  RCXI.captabGen({
      {"-mode", std::string("signoff")},
      {"-itf", itf_path},
      {"-out", captab_path},
      {"-preset", std::string("fast")},
      {"-threads", std::string("2")},
  });
  require(std::filesystem::exists(captab_path), "standalone captab_gen did not produce captab file");

  const std::string cfg_path = tmp.write("rcx.json", R"({
    "thread_num": 2,
    "output": "out",
    "mapping_file": "frw.map",
    "corners": [{"name": "TYP", "temperature": [25.0], "process_file": "frw.itf", "captab_file": "frw.captab"}]
  })");

  // 2. Construct minimal in-memory LEF/DEF design with 2 parallel coupled nets on MET1
  idb::IdbLefService lef_service;
  idb::IdbDefService def_service{lef_service.get_layout()};
  dmInst->set_idb_lef_service(&lef_service);
  dmInst->set_idb_def_service(&def_service);

  struct CleanupGuard
  {
    ~CleanupGuard()
    {
      ircx::DataManager::destroyInst();
      ircx::RCXInterface::destroyInst();
      ircx::Utility::destroyInst();
      ircx::Logger::destroyInst();
      dmInst->set_idb_def_service(nullptr);
      dmInst->set_idb_lef_service(nullptr);
    }
  } guard;

  auto* layout = lef_service.get_layout();
  layout->get_die()->add_point(0, 0);
  layout->get_die()->add_point(20000, 20000);
  layout->get_die()->set_bounding_box();

  for (const char* lname : {"MET1", "MET2"}) {
    auto* layer = dynamic_cast<idb::IdbLayerRouting*>(layout->get_layers()->set_layer(lname, "ROUTING"));
    require(layer != nullptr, "cannot create routing layer");
    layer->set_type(idb::IdbLayerType::kLayerRouting);
    layer->set_width(100);
    layer->set_direction(std::string(lname) == "MET1" ? "HORIZONTAL" : "VERTICAL");
    layout->get_layers()->add_routing_layer(layer);
    for (auto dir : {idb::IdbTrackDirection::kDirectionX, idb::IdbTrackDirection::kDirectionY}) {
      auto* grid = layout->get_track_grid_list()->add_track_grid();
      grid->set_track_number(100);
      grid->get_track()->set_direction(dir);
      grid->get_track()->set_start(0);
      grid->get_track()->set_pitch(200);
      grid->add_layer_list(layer);
      layer->add_track_grid(grid);
    }
  }
  auto* cut_layer = layout->get_layers()->set_layer("VIA1", "CUT");
  require(cut_layer != nullptr, "cannot create cut layer");
  layout->get_layers()->add_cut_layer(cut_layer);

  auto* met1 = dynamic_cast<idb::IdbLayerRouting*>(layout->get_layers()->find_layer("MET1"));
  auto* design = def_service.get_design();
  design->set_design_name("frw_smoke");
  design->get_units()->set_microns_dbu(1000);

  // Two parallel 10um MET1 wires separated by 100nm center-to-center (200nm pitch -> 100nm drawn gap)
  auto add_wire_net = [&](const std::string& name, int32_t y_dbu) {
    auto* net = design->get_net_list()->add_net(name);
    auto* seg = net->get_wire_list()->add_wire()->add_segment();
    seg->set_layer(met1);
    seg->add_point(1000, y_dbu);
    seg->add_point(11000, y_dbu);
  };
  add_wire_net("net_a", 2000);
  add_wire_net("net_b", 2200);

  // 3. init_rcx -> verify default preset is Balanced, then test use_fs & set_fs & transactional rollback
  RCXI.initRCX({{"-config", cfg_path}});
  require(RCXDM.getConfig().field_solver.preset == sfs::AccuracyPreset::Balanced,
          "init_rcx must default field_solver preset to Balanced");

  RCXI.useFS({{"-preset", std::string("default")}});
  require(RCXDM.getConfig().field_solver.preset == sfs::AccuracyPreset::Balanced,
          "use_fs -preset default must alias Balanced");

  RCXI.setFS({
      {"-target_rel_error", std::string("0.02")},
      {"-min_walks", std::string("2048")},
      {"-max_walks", std::string("20000")},
      {"-seed", std::string("12345")},
  });
  require(nearVal(RCXDM.getConfig().field_solver.frw_solve.target_rel_error, 0.02),
          "set_fs must update target_rel_error");
  require(RCXDM.getConfig().field_solver.frw_solve.seed == 12345ULL, "set_fs must update seed");

  setenv("ECC_LOGGER_THROW_ON_ERROR", "1", 1);
  bool threw = false;
  try {
    RCXI.setFS({{"-h_min", std::string("-1.0")}});
  } catch (const std::runtime_error&) {
    threw = true;
  }
  unsetenv("ECC_LOGGER_THROW_ON_ERROR");
  require(threw, "invalid set_fs value must report an error");
  require(RCXDM.getConfig().field_solver.fdm2d.grid.h_min > 0.0,
          "failed set_fs must preserve previous valid configuration");

  // 4. Execute fs_frw and verify RCData & SPEF output
  RCXI.runFSFRW();

  auto& rc_data = RCXDM.getDatabase().get_rc_data();
  const auto& gnd_a = rc_data.get_corner_net_ground_capacitance_list(ircx::CornerNetIdx(0, 0));
  const auto& gnd_b = rc_data.get_corner_net_ground_capacitance_list(ircx::CornerNetIdx(0, 1));
  double sum_gnd_a = 0.0;
  double sum_gnd_b = 0.0;
  for (double v : gnd_a) sum_gnd_a += v;
  for (double v : gnd_b) sum_gnd_b += v;
  require(sum_gnd_a > 0.05 && sum_gnd_b > 0.05, "FRW ground capacitances for 10um wires must be positive");

  double total_ccap = 0.0;
  for (const auto& [key, corner_caps] : rc_data.get_merged_coupling_capacitance_map()) {
    require(!corner_caps.empty() && corner_caps[0] > 0.0, "merged coupling cap must be positive");
    total_ccap += corner_caps[0];
  }
  require(total_ccap > 0.05, "FRW coupling capacitance between adjacent 10um wires must be positive");

  const auto spef_path = tmp.path() / "out" / "spef_writer" / "frw_smoke_TYP_25C.spef";
  require(std::filesystem::exists(spef_path) && std::filesystem::file_size(spef_path) > 100,
          "fs_frw must emit non-empty SPEF file");

  RCXI.destroyRCX();
}

void testPinShieldsViaEnclosuresAndEnvGround()
{
  // 1. Direct SFS physics check: shield_blocks eliminate exposed 3D end-cap fringing & pin self-cap
  auto make_base_scene = []() {
    sfs::Scene3D sc;
    sc.background_er = 1.0;
    sc.boundary = sfs::DomainBoundary3D::chip_default();
    sc.dielectric_layers = {sfs::DielectricLayer(0.0, 2.5, 4.0)};
    return sc;
  };

  sfs::frw::FRWCompileConfig ccfg = sfs::frw::FRWCompileConfig::balanced();
  sfs::frw::FRWSolveConfig scfg = sfs::frw::FRWSolveConfig::balanced();
  scfg.target_rel_error = 0.008;
  scfg.min_walks = 4096;
  scfg.max_walks = 60000;
  scfg.seed = 42;
  scfg.report_subnode_couplings = true;

  // Unclipped wire [0.0, 1.4] vs isolated wire [0.2, 1.2] vs pin-shielded wire [0.2, 1.2] + shields [0,0.2], [1.2,1.4]
  sfs::Scene3D sc_unclipped = make_base_scene();
  sc_unclipped.conductors.emplace_back(sfs::Box3D(0.0, 0.0, 0.9, 1.4, 0.1, 1.1, 0), "unclipped");

  sfs::Scene3D sc_isolated = make_base_scene();
  sc_isolated.conductors.emplace_back(sfs::Box3D(0.2, 0.0, 0.9, 1.2, 0.1, 1.1, 0), "isolated");

  sfs::Scene3D sc_shielded = make_base_scene();
  sc_shielded.conductors.emplace_back(
      std::vector<sfs::Box3D>{sfs::Box3D(0.2, 0.0, 0.9, 1.2, 0.1, 1.1, 0)},
      std::vector<sfs::Box3D>{
          sfs::Box3D(0.0, -0.1, 0.9, 0.2, 0.2, 1.1, -2),
          sfs::Box3D(1.2, -0.1, 0.9, 1.4, 0.2, 1.1, -2),
      },
      "pin_shielded");
  // Add a degenerate 100%-in-pin conductor (blocks empty, shield_blocks non-empty)
  sc_shielded.conductors.emplace_back(
      std::vector<sfs::Box3D>{},
      std::vector<sfs::Box3D>{sfs::Box3D(3.0, 0.0, 0.9, 3.2, 0.2, 1.1, -3)},
      "in_pin_only");

  sfs::frw::FRW3DSolver solver(scfg, ccfg);
  sfs::frw::CompiledScene3D comp_unclipped(sc_unclipped, ccfg);
  sfs::frw::CompiledScene3D comp_isolated(sc_isolated, ccfg);
  sfs::frw::CompiledScene3D comp_shielded(sc_shielded, ccfg);

  const double c_unclipped = solver.solve(comp_unclipped, 0).total_self_capacitance();
  const double c_isolated = solver.solve(comp_isolated, 0).total_self_capacitance();
  const sfs::SolveResult res_shielded = solver.solve(comp_shielded, 0);
  const double c_shielded = res_shielded.total_self_capacitance();

  require(c_shielded > 0.01 && c_shielded < c_isolated && c_isolated < c_unclipped,
          "equipotential pin shield_blocks must reduce self-cap below isolated & unclipped wire");

  const sfs::SolveResult res_in_pin = solver.solve(comp_shielded, 1);
  require(res_in_pin.stats.converged && res_in_pin.stats.num_walks == 0 &&
              nearVal(res_in_pin.total_self_capacitance(), 0.0, 1e-12),
          "conductor completely inside standard-cell pin must return 0 interconnect capacitance");

  // 1b. Via landing vertically on a MET2 standard-cell PIN shield next to an adjacent MET2 pin/wire:
  //     Voronoi partition on the closed equipotential envelope must exclude the MET2 pin's own
  //     parallel-plate/fringe capacitance while keeping large L1 everywhere.
  sfs::Scene3D sc_via_on_pin = make_base_scene();
  sc_via_on_pin.conductors.emplace_back(
      std::vector<sfs::Box3D>{
          sfs::Box3D(0.455, 0.455, 1.14, 0.545, 0.545, 1.26, 0),  // VIA2 cut
          sfs::Box3D(0.450, 0.450, 1.26, 1.450, 0.550, 1.47, 1),  // MET3 jumper
      },
      std::vector<sfs::Box3D>{
          sfs::Box3D(0.450, 0.200, 0.93, 0.550, 0.800, 1.14, -2),  // MET2 stdcell pin shield
      },
      "via_jumper");
  sc_via_on_pin.conductors.emplace_back(
      sfs::Box3D(0.650, 0.200, 0.93, 0.750, 0.800, 1.14, 2), "adj_met2_neighbor");

  sfs::Scene3D sc_via_active_pin = make_base_scene();
  sc_via_active_pin.conductors.emplace_back(
      std::vector<sfs::Box3D>{
          sfs::Box3D(0.455, 0.455, 1.14, 0.545, 0.545, 1.26, 0),
          sfs::Box3D(0.450, 0.450, 1.26, 1.450, 0.550, 1.47, 1),
          sfs::Box3D(0.450, 0.200, 0.93, 0.550, 0.800, 1.14, 2),  // MET2 pin billed as active
      },
      std::vector<sfs::Box3D>{},
      "via_jumper_with_active_pin");
  sc_via_active_pin.conductors.emplace_back(
      sfs::Box3D(0.650, 0.200, 0.93, 0.750, 0.800, 1.14, 2), "adj_met2_neighbor");

  sfs::frw::CompiledScene3D comp_via_pin(sc_via_on_pin, ccfg);
  sfs::frw::CompiledScene3D comp_via_active_pin(sc_via_active_pin, ccfg);
  const sfs::SolveResult res_via_pin = solver.solve(comp_via_pin, 0);
  const sfs::SolveResult res_via_active_pin = solver.solve(comp_via_active_pin, 0);
  require(res_via_pin.total_self_capacitance() > 0.04 &&
              res_via_pin.total_self_capacitance() < 0.14 &&
              res_via_pin.total_self_capacitance() < 0.75 * res_via_active_pin.total_self_capacitance() &&
              std::abs(res_via_pin.capacitances[1]) < 0.45 * std::abs(res_via_active_pin.capacitances[1]),
          "VIA2 + 1um MET3 jumper landing on MET2 pin shield must not absorb MET2 pin capacitance");

  // 2. LayoutSceneBuilder check: pin clipping, via enclosures, and env_ground_shapes anti-short subtraction
  TempDir tmp;
  const std::string itf_path = tmp.write("lsb.itf", R"(
TECHNOLOGY = LSB_MOCK
HALF_NODE_SCALE_FACTOR = 1.0
DIELECTRIC TOP  { THICKNESS = 0.40 ER = 4.0 }
CONDUCTOR  M2   { THICKNESS = 0.20 WMIN = 0.10 SMIN = 0.10 RPSQ = 0.08 }
DIELECTRIC IMD1 { THICKNESS = 0.20 ER = 3.5 }
CONDUCTOR  M1   { THICKNESS = 0.18 WMIN = 0.10 SMIN = 0.10 RPSQ = 0.11 }
DIELECTRIC ILD0 { THICKNESS = 0.30 ER = 4.0 }
VIA V1 { FROM = M1 TO = M2 AREA = 0.01 RPV = 2.0 }
)");

  const auto parsed = ircx::itf::readFile(itf_path);
  require(static_cast<bool>(parsed), "failed to parse lsb.itf");

  ircx::Database db;
  auto& lt = db.get_layer_table();
  lt.register_design_layer(0, "SUBSTRATE");
  lt.register_design_layer(1, "MET1");
  lt.register_design_layer(2, "MET2");
  lt.register_design_layer(3, "VIA1");
  lt.register_mapping("MET1", "M1");
  lt.register_mapping("MET2", "M2");
  lt.register_mapping("VIA1", "V1");

  auto& ld = db.get_layout_data();
  ld.set_dbu_per_micron(1000);

  // Net 0: MET2 wire [100, 1100] x [450, 550] entering stdcell pin u1:Y [0, 200] x [300, 700]
  //        plus a VIA1 at (1100, 500) with wide bottom/top enclosures [1020, 1180] x [420, 580]
  ircx::Net n0;
  n0.set_net_idx(0);
  n0.set_net_name("n0");
  {
    ircx::Pin p_cell;
    p_cell.set_pin_name("u1:Y");  // instance pin (!get_is_port())
    p_cell.get_layer_shape_list().emplace_back(2, GTLRectInt(0, 300, 200, 700));
    n0.get_pin_list().push_back(std::move(p_cell));

    ircx::Segment seg;
    seg.set_layer_idx(2);
    seg.set_start_point(GTLPointInt(150, 500));
    seg.set_end_point(GTLPointInt(1100, 500));
    seg.set_shape(GTLRectInt(100, 450, 1150, 550));
    n0.get_segment_list().push_back(std::move(seg));

    ircx::Via via;
    via.set_via_name("V1_0");
    via.set_point(GTLPointInt(1100, 500));
    via.set_bottom_layer_shape(ircx::LayerShape(1, GTLRectInt(1020, 420, 1180, 580)));
    via.set_cut_layer_shape(ircx::LayerShape(3, GTLRectInt(1050, 450, 1150, 550)));
    via.set_top_layer_shape(ircx::LayerShape(2, GTLRectInt(1020, 420, 1180, 580)));
    n0.get_via_list().push_back(std::move(via));
  }

  // Net 1: Degenerate short jumper completely inside stdcell pin u2:A [2000, 2300] x [300, 700]
  ircx::Net n1;
  n1.set_net_idx(1);
  n1.set_net_name("n1");
  {
    ircx::Pin p_cell;
    p_cell.set_pin_name("u2:A");
    p_cell.get_layer_shape_list().emplace_back(2, GTLRectInt(2000, 300, 2300, 700));
    n1.get_pin_list().push_back(std::move(p_cell));

    ircx::Segment seg;
    seg.set_layer_idx(2);
    seg.set_start_point(GTLPointInt(2050, 500));
    seg.set_end_point(GTLPointInt(2250, 500));
    seg.set_shape(GTLRectInt(2050, 450, 2250, 550));
    n1.get_segment_list().push_back(std::move(seg));
  }

  ld.get_net_list().push_back(std::move(n0));
  ld.get_net_list().push_back(std::move(n1));

  // Add an OBS ground shape overlapping u1:Y [0, 200] x [300, 700] to verify anti-short subtraction
  ld.get_env_ground_shapes().emplace_back(2, GTLRectInt(0, 0, 500, 400));

  // Manually populate TopoPool for n0 (wire + via) and n1 (wire)
  auto& tp = db.get_topo_pool();
  {
    std::vector<ircx::TopoNode> nodes0(3, ircx::TopoNode(0));
    std::vector<ircx::TopoEdge> edges0;
    ircx::TopoEdge e_wire(0);
    e_wire.set_layer_idx(2);
    e_wire.set_start_node_idx(0);
    e_wire.set_end_node_idx(1);
    e_wire.set_shape(GTLRectInt(100, 450, 1150, 550));
    edges0.push_back(e_wire);

    ircx::TopoEdge e_via(0);
    e_via.set_layer_idx(3);
    e_via.set_start_node_idx(1);
    e_via.set_end_node_idx(2);
    e_via.set_shape(GTLRectInt(1050, 450, 1150, 550));
    e_via.set_via_name("V1_0");
    edges0.push_back(e_via);
    tp.add_net(std::move(nodes0), std::move(edges0));

    std::vector<ircx::TopoNode> nodes1(2, ircx::TopoNode(1));
    std::vector<ircx::TopoEdge> edges1;
    ircx::TopoEdge e1(1);
    e1.set_layer_idx(2);
    e1.set_start_node_idx(0);
    e1.set_end_node_idx(1);
    e1.set_shape(GTLRectInt(2050, 450, 2250, 550));
    edges1.push_back(e1);
    tp.add_net(std::move(nodes1), std::move(edges1));
  }

  const auto stack = ircx::field_solver::FieldStackAdapter::buildFromLayerTable(*parsed.technology, lt);
  const auto ls = ircx::field_solver::LayoutSceneBuilder::build(db, stack);
  require(ls.scene.check().ok(), "LayoutSceneBuilder scene must pass Scene3D::check()");
  require(ls.scene.conductors.size() == 2, "both regular nets must be present in Scene3D");

  const auto& c0 = ls.scene.conductors[0];
  require(!c0.blocks.empty() && c0.shield_blocks.size() == 1, "n0 must have clipped wire/via blocks + 1 pin shield");
  require(c0.shield_blocks[0].tag <= -2, "pin shield must encode negative target edge tag");

  bool saw_met1_via_pad = false;
  for (const sfs::Box3D& b : c0.blocks) {
    // No active MET2 block may protrude inside pin u1:Y (xl < 0.200 && yl < 0.700 && yr > 0.300)
    if (b.zl > 0.65) {
      require(b.xl >= 0.200 - 1e-9, "active MET2 wire must be clipped outside stdcell pin x <= 0.200");
    }
    if (nearVal(b.zl, 0.30) && nearVal(b.zr, 0.48)) {
      saw_met1_via_pad = true;
    }
  }
  require(saw_met1_via_pad, "via bottom_layer_shape enclosure on MET1 must be added to active blocks");

  const auto& c1 = ls.scene.conductors[1];
  require(c1.blocks.empty() && c1.shield_blocks.size() == 1,
          "n1 completely inside stdcell pin must have empty active blocks and 1 shield block");

  // Verify ground_shields does not overlap pin u1:Y [0.0, 0.2] x [0.3, 0.7] on MET2
  require(!ls.scene.ground_shields.empty(), "env_ground_shapes must populate ground_shields");
  for (const sfs::Box3D& g : ls.scene.ground_shields) {
    const double ox = std::min(g.xr, 0.200) - std::max(g.xl, 0.000);
    const double oy = std::min(g.yr, 0.700) - std::max(g.yl, 0.300);
    const double oz = std::min(g.zr, 0.880) - std::max(g.zl, 0.680);
    require(!(ox > 1e-9 && oy > 1e-9 && oz > 1e-9), "ground_shields must subtract signal pin/wire regions");
  }
}

void testAsymmetricNetPairCouplingSymmetrization()
{
  TempDir tmp;
  const std::string itf_path = tmp.write("asym.itf", R"(
TECHNOLOGY = ASYM_MOCK
HALF_NODE_SCALE_FACTOR = 1.0
DIELECTRIC TOP  { THICKNESS = 0.40 ER = 4.0 }
CONDUCTOR  M2   { THICKNESS = 0.20 WMIN = 0.10 SMIN = 0.10 RPSQ = 0.08 }
DIELECTRIC IMD1 { THICKNESS = 0.20 ER = 3.5 }
CONDUCTOR  M1   { THICKNESS = 0.18 WMIN = 0.10 SMIN = 0.10 RPSQ = 0.11 }
DIELECTRIC ILD0 { THICKNESS = 0.30 ER = 4.0 }
)");
  const auto parsed = ircx::itf::readFile(itf_path);
  require(static_cast<bool>(parsed), "failed to parse asym.itf");

  // Extract a tiny 0.4um MET2 victim [14.8, 15.2] um adjacent (0.10um gap) to a 30um MET2 aggressor [0, 30] um,
  // comparing 1-segment aggressor vs 15-segment subdivided aggressor under fast walk budget.
  auto run_case = [&](int num_aggr_segments) -> std::pair<double, double> {
    ircx::DataManager::destroyInst();
    ircx::Logger::initInst();
    ircx::DataManager::initInst();
    auto& dm = RCXDM;
    dm.getConfig().thread_number = 2;
    dm.getConfig().field_solver.applyPreset("fast");
    dm.getConfig().field_solver.frw_solve.seed = 20261214ULL;

    auto& db = dm.getDatabase();
    auto& lt = db.get_layer_table();
    lt.register_design_layer(0, "SUBSTRATE");
    lt.register_design_layer(1, "MET1");
    lt.register_design_layer(2, "MET2");
    lt.register_mapping("MET1", "M1");
    lt.register_mapping("MET2", "M2");

    ircx::CornerData corner;
    corner.set_corner_name("TYP");
    corner.set_tmpr(25.0);
    corner.set_process_technology(std::make_shared<const ircx::itf::Technology>(*parsed.technology));
    db.get_corner_data_list().push_back(std::move(corner));

    auto& ld = db.get_layout_data();
    ld.set_dbu_per_micron(1000);

    ircx::Net n_vic;
    n_vic.set_net_idx(0);
    n_vic.set_net_name("victim_short");
    ircx::Net n_agg;
    n_agg.set_net_idx(1);
    n_agg.set_net_name("aggr_bus");
    ld.get_net_list().push_back(std::move(n_vic));
    ld.get_net_list().push_back(std::move(n_agg));

    auto& tp = db.get_topo_pool();
    {
      std::vector<ircx::TopoNode> nodes_v(2, ircx::TopoNode(0));
      std::vector<ircx::TopoEdge> edges_v;
      ircx::TopoEdge ev(0);
      ev.set_layer_idx(2);
      ev.set_start_node_idx(0);
      ev.set_end_node_idx(1);
      ev.set_shape(GTLRectInt(14800, 1000, 15200, 1100));
      edges_v.push_back(ev);
      tp.add_net(std::move(nodes_v), std::move(edges_v));

      std::vector<ircx::TopoNode> nodes_a(static_cast<std::size_t>(num_aggr_segments + 1), ircx::TopoNode(1));
      std::vector<ircx::TopoEdge> edges_a;
      const int32_t step = 30000 / num_aggr_segments;
      for (int i = 0; i < num_aggr_segments; ++i) {
        ircx::TopoEdge ea(1);
        ea.set_layer_idx(2);
        ea.set_start_node_idx(i);
        ea.set_end_node_idx(i + 1);
        ea.set_shape(GTLRectInt(i * step, 1200, (i + 1) * step, 1300));
        edges_a.push_back(ea);
      }
      tp.add_net(std::move(nodes_a), std::move(edges_a));
    }

    ircx::field_solver::FRWCapExtractor extractor;
    extractor.extract();

    auto& rc = db.get_rc_data();
    double gnd_vic = 0.0;
    for (double v : rc.get_corner_net_ground_capacitance_list(ircx::CornerNetIdx(0, 0))) {
      gnd_vic += v;
    }
    double ccap = 0.0;
    for (const auto& [k, vals] : rc.get_merged_coupling_capacitance_map()) {
      if (!vals.empty()) {
        ccap += vals[0];
      }
    }
    ircx::DataManager::destroyInst();
    return {gnd_vic, ccap};
  };

  const auto [gnd_1, ccap_1] = run_case(1);
  const auto [gnd_15, ccap_15] = run_case(15);

  require(gnd_1 > 0.01 && gnd_15 > 0.01, "short victim net ground cap must remain positive");
  require(ccap_1 > 0.015 && ccap_15 > 0.015,
          "asymmetric short-victim vs 75x-larger aggressor coupling must not collapse");
  const double rel_diff = std::abs(ccap_15 - ccap_1) / ccap_1;
  require(rel_diff < 0.12,
          "net-pair BLUE coupling must remain invariant to 15-way aggressor TopoEdge subdivision");
}

void testAnalyticalMultiLayerAndShortPinJunction()
{
  // 1. 12-layer thin-liner dielectric stack (mimicking 50-75nm nitride liners up to z=5.55um):
  //    Verify zero walk-hop truncations, <2% agreement between Np=16 (fast) and Np=32 (balanced),
  //    and consistency of a long 3D wire's linear density against 2D FDM on the exact same stack.
  const std::vector<sfs::DielectricLayer> stack_layers{
      sfs::DielectricLayer(0.00, 0.63, 4.0),
      sfs::DielectricLayer(0.63, 0.81, 3.0),
      sfs::DielectricLayer(0.81, 0.86, 5.0),
      sfs::DielectricLayer(0.86, 1.14, 3.0),
      sfs::DielectricLayer(1.14, 1.19, 5.0),
      sfs::DielectricLayer(1.19, 1.47, 3.0),
      sfs::DielectricLayer(1.47, 1.52, 5.0),
      sfs::DielectricLayer(1.52, 1.80, 3.0),
      sfs::DielectricLayer(1.80, 1.85, 5.0),
      sfs::DielectricLayer(1.85, 2.13, 3.0),
      sfs::DielectricLayer(2.13, 2.205, 7.0),
      sfs::DielectricLayer(2.205, 3.805, 4.0),
      sfs::DielectricLayer(3.805, 3.880, 7.0),
      sfs::DielectricLayer(3.880, 4.955, 4.0),
      sfs::DielectricLayer(4.955, 5.555, 7.0),
  };

  sfs::Scene2D sc2d;
  sc2d.background_er = 1.0;
  sc2d.boundary = sfs::DomainBoundary2D::chip_default();
  sc2d.dielectric_layers = stack_layers;
  sc2d.conductors.emplace_back(sfs::Box2D(-0.045, 1.59, +0.045, 1.80, 0), "m4_wire");
  sfs::fdm::FDM2DConfig fdm_cfg = sfs::fdm::FDM2DConfig::balanced();
  fdm_cfg.grid.open_padding_xy = 50.0;
  fdm_cfg.grid.open_padding_z = 50.0;
  sfs::fdm::FDM2DSolver fdm2d(fdm_cfg);
  const double c2d_per_um = fdm2d.solve(sc2d, 0).total_self_capacitance();
  require(c2d_per_um > 0.04 && c2d_per_um < 0.07, "2D FDM reference linear cap must be physical");

  // Long 40um 3D wire shielded by 5um end extensions so the central 40um active block sees pure 2D linear cap
  sfs::Scene3D sc3d;
  sc3d.background_er = 1.0;
  sc3d.boundary = sfs::DomainBoundary3D::chip_default();
  sc3d.dielectric_layers = stack_layers;
  sc3d.conductors.emplace_back(
      std::vector<sfs::Box3D>{sfs::Box3D(0.0, -0.045, 1.59, 40.0, +0.045, 1.80, 0)},
      std::vector<sfs::Box3D>{
          sfs::Box3D(-5.0, -0.045, 1.59, 0.0, +0.045, 1.80, -2),
          sfs::Box3D(40.0, -0.045, 1.59, 45.0, +0.045, 1.80, -2),
      },
      "m4_extruded");

  sfs::frw::FRWSolveConfig scfg = sfs::frw::FRWSolveConfig::balanced();
  scfg.target_rel_error = 0.008;
  scfg.min_walks = 8192;
  scfg.max_walks = 120000;
  scfg.seed = 20261215ULL;
  scfg.exec.num_threads = 4;

  sfs::frw::FRWCompileConfig ccfg_fast = sfs::frw::FRWCompileConfig::fast();
  ccfg_fast.exec.num_threads = 4;
  sfs::frw::FRWCompileConfig ccfg_bal = sfs::frw::FRWCompileConfig::balanced();
  ccfg_bal.exec.num_threads = 4;

  sfs::frw::CompiledScene3D comp_fast(sc3d, ccfg_fast);
  sfs::frw::CompiledScene3D comp_bal(sc3d, ccfg_bal);
  sfs::frw::FRW3DSolver solver(scfg);
  const sfs::SolveResult res_fast = solver.solve(comp_fast, 0);
  const sfs::SolveResult res_bal = solver.solve(comp_bal, 0);

  require(res_fast.stats.truncated_walks == 0 && res_bal.stats.truncated_walks == 0,
          "multi-layer macro green bank must eliminate walk hop truncations in thin-liner stack");

  const double c3d_fast_per_um = res_fast.total_self_capacitance() / 40.0;
  const double c3d_bal_per_um = res_bal.total_self_capacitance() / 40.0;
  require(std::abs(c3d_fast_per_um - c3d_bal_per_um) / c3d_bal_per_um < 0.025,
          "analytical layered Green table must eliminate Np=16 vs Np=32 FDM discretization bias (fast=" +
              std::to_string(c3d_fast_per_um) + ", bal=" + std::to_string(c3d_bal_per_um) + ")");
  require(std::abs(c3d_bal_per_um - c2d_per_um) / c2d_per_um < 0.035,
          "3D FRW isolated thin-liner wire linear cap must match 2D FDM within 3.5% (3d=" +
              std::to_string(c3d_bal_per_um) + ", 2d=" + std::to_string(c2d_per_um) + ")");

  // 2. Short 0.81um MET2 wire between two wide perpendicular T-bar stdcell PIN shields (arbiter:_034_ motif)
  sfs::Scene2D sc2d_m2;
  sc2d_m2.background_er = 1.0;
  sc2d_m2.boundary = sfs::DomainBoundary2D::chip_default();
  sc2d_m2.dielectric_layers = stack_layers;
  sc2d_m2.conductors.emplace_back(sfs::Box2D(-0.045, 0.93, +0.045, 1.14, 0), "m2_wire");
  const double c2d_m2_per_um = fdm2d.solve(sc2d_m2, 0).total_self_capacitance();

  sfs::Scene3D sc_short_t;
  sc_short_t.background_er = 1.0;
  sc_short_t.boundary = sfs::DomainBoundary3D::chip_default();
  sc_short_t.dielectric_layers = stack_layers;
  sc_short_t.conductors.emplace_back(
      std::vector<sfs::Box3D>{sfs::Box3D(0.09, -0.045, 0.93, 0.90, +0.045, 1.14, 0)},
      std::vector<sfs::Box3D>{
          sfs::Box3D(0.00, -0.060, 0.93, 0.09, +0.420, 1.14, -2),
          sfs::Box3D(0.90, -0.240, 0.93, 0.99, +0.240, 1.14, -2),
      },
      "short_between_wide_pins");

  sfs::frw::CompiledScene3D comp_short(sc_short_t, ccfg_bal);
  const double c_short = solver.solve(comp_short, 0).total_self_capacitance();
  const double expected_2d = 0.81 * c2d_m2_per_um;
  // Wide T-bar shields slightly screen end-adjacent sidewalls compared to infinite 2D wire (~5-12% lower),
  // but must NOT lose 30-60% of the wire's side-wall flux to inflated pin envelope swallowing.
  require(c_short > 0.78 * expected_2d && c_short < 1.08 * expected_2d,
          "0.81um wire between wide T-bar pin shields must retain physical sidewall flux (c_short=" +
              std::to_string(c_short) + ", exp2d=" + std::to_string(expected_2d) + ")");
}

void testDeepAdaptiveOctreeExactDeterminism()
{
  // Build a dense 2D array of >2,000 3D metal segments & ground fingers across a flat chip domain
  // so adaptive octree depth (> 768 BVH items) and parent-to-child candidate pruning are exercised up to depth 12.
  sfs::Scene3D sc;
  sc.background_er = 3.9;
  sc.boundary = sfs::DomainBoundary3D::chip_default();
  sc.dielectric_layers = {
      sfs::DielectricLayer(0.0, 0.5, 4.0),
      sfs::DielectricLayer(0.5, 1.2, 3.0),
      sfs::DielectricLayer(1.2, 2.5, 4.2),
  };

  // Master conductor near the center of a dense routing grid
  sc.conductors.emplace_back(
      std::vector<sfs::Box3D>{
          sfs::Box3D(24.0, 24.0, 0.55, 28.0, 24.10, 0.75, 0),
          sfs::Box3D(27.90, 24.10, 0.55, 28.00, 27.50, 0.75, 1),
      },
      "master_center");

  // Neighbor signal conductors + 2,200 dense routing/fill ground blocks
  std::vector<sfs::Box3D> neighbor_blks;
  for (int i = 0; i < 10; ++i) {
    const double y = 23.70 + 0.20 * i;
    if (std::abs(y - 24.05) < 0.14) {
      continue;
    }
    neighbor_blks.emplace_back(22.0, y, 0.55, 30.0, y + 0.09, 0.75, i);
  }
  sc.conductors.emplace_back(std::move(neighbor_blks), "neighbor_bus");

  for (int gx = 0; gx < 48; ++gx) {
    for (int gy = 0; gy < 48; ++gy) {
      const double x0 = 1.0 * gx;
      const double y0 = 1.0 * gy;
      if (x0 >= 21.5 && x0 <= 30.5 && y0 >= 23.0 && y0 <= 28.0) {
        continue;
      }
      const double z0 = ((gx + gy) % 2 == 0) ? 0.20 : 0.90;
      sc.ground_shields.emplace_back(x0, y0, z0, x0 + 0.45, y0 + 0.12, z0 + 0.18);
    }
  }
  require(sc.ground_shields.size() > 2000, "dense scene must exceed adaptive octree threshold");

  sfs::frw::FRWCompileConfig cfg_shallow = sfs::frw::FRWCompileConfig::balanced();
  cfg_shallow.octree_max_depth = 3;
  cfg_shallow.octree_leaf_max_cands = 100000;  // force shallow depth-3 stop
  cfg_shallow.exec.num_threads = 4;

  sfs::frw::FRWCompileConfig cfg_deep = sfs::frw::FRWCompileConfig::balanced();
  cfg_deep.octree_max_depth = 12;
  cfg_deep.octree_leaf_max_cands = 8;
  cfg_deep.exec.num_threads = 4;

  sfs::frw::CompiledScene3D comp_shallow(sc, cfg_shallow);
  sfs::frw::CompiledScene3D comp_deep(sc, cfg_deep);

  require(comp_deep.num_octree_leaves() > comp_shallow.num_octree_leaves() * 8,
          "depth-12 adaptive octree must subdivide dense regions far finer than depth-3");
  require(comp_deep.avg_candidates_per_cell() < comp_shallow.avg_candidates_per_cell() * 0.25,
          "depth-12 adaptive octree must sharply reduce avg candidates per leaf cell");

  // Snapshot export/restore roundtrip on depth-12 octree
  const auto snap = comp_deep.export_snapshot();
  sfs::frw::CompiledScene3D comp_restored;
  comp_restored.restore_snapshot(snap);
  require(comp_restored.num_octree_leaves() == comp_deep.num_octree_leaves(),
          "snapshot roundtrip must preserve depth-12 octree leaves");

  // Exact bit-for-bit trajectory equivalence: OctreeCand3D parent-to-child pruning is an exact L-inf index,
  // so fixed-seed FRW walks must produce identical capacitance regardless of octree depth!
  sfs::frw::FRWSolveConfig scfg = sfs::frw::FRWSolveConfig::fast();
  scfg.min_walks = 4096;
  scfg.max_walks = 4096;
  scfg.target_rel_error = 1e-6;
  scfg.seed = 987654321ULL;
  scfg.exec.num_threads = 1;

  sfs::frw::FRW3DSolver solver(scfg);
  const sfs::SolveResult r_shallow = solver.solve(comp_shallow, 0);
  const sfs::SolveResult r_deep = solver.solve(comp_deep, 0);
  const sfs::SolveResult r_restored = solver.solve(comp_restored, 0);

  require(std::abs(r_shallow.total_self_capacitance() - r_deep.total_self_capacitance()) < 1e-12,
          "depth-12 parent-pruned octree must yield bit-for-bit identical FRW walks to shallow octree");
  require(std::abs(r_deep.capacitances[1] - r_shallow.capacitances[1]) < 1e-12,
          "depth-12 octree coupling capacitance must match shallow octree to 1e-12");
  require(std::abs(r_restored.total_self_capacitance() - r_deep.total_self_capacitance()) < 1e-12,
          "restored depth-12 snapshot must yield identical FRW result");
}

void testAliasGreenTableAndPinViaLandingShielding()
{
  // 1. Verify O(1) symmetry-folded Alias surface sampling matches analytical face probabilities
  sfs::frw::TwoLayerCubeTable tbl(3.0, 7.0, /*slot_k=*/5, /*z_slots=*/16, /*panels_per_edge=*/32);
  const auto& probs = tbl.panel_probs();
  const int n_tiles = 32 * 32;
  require(static_cast<int>(probs.size()) == 6 * n_tiles, "expected 6*32^2 analytical panel probabilities");

  double analytical_face_prob[6] = {0, 0, 0, 0, 0, 0};
  double sum_all = 0.0;
  for (int f = 0; f < 6; ++f) {
    for (int t = 0; t < n_tiles; ++t) {
      analytical_face_prob[f] += probs[static_cast<std::size_t>(f * n_tiles + t)];
    }
    sum_all += analytical_face_prob[f];
  }
  for (double& fp : analytical_face_prob) {
    fp /= sum_all;
  }

  sfs::frw::Rng rng(20261215ULL, 77ULL);
  int face_hits[6] = {0, 0, 0, 0, 0, 0};
  constexpr int kSamples = 200000;
  for (int i = 0; i < kSamples; ++i) {
    const sfs::frw::Point3D p = tbl.sample_surface_hop({0.0, 0.0, 0.0}, 1.0, rng);
    int f = -1;
    if (std::abs(p.x + 0.5) < 1e-12) f = 0;
    else if (std::abs(p.x - 0.5) < 1e-12) f = 1;
    else if (std::abs(p.y + 0.5) < 1e-12) f = 2;
    else if (std::abs(p.y - 0.5) < 1e-12) f = 3;
    else if (std::abs(p.z + 0.5) < 1e-12) f = 4;
    else if (std::abs(p.z - 0.5) < 1e-12) f = 5;
    require(f >= 0, "sampled point must lie on unit cube boundary");
    ++face_hits[f];
  }
  for (int f = 0; f < 6; ++f) {
    const double emp = static_cast<double>(face_hits[f]) / static_cast<double>(kSamples);
    require(std::abs(emp - analytical_face_prob[f]) < 0.005,
            "O(1) symmetry-folded Alias sampler face probability mismatch on face " + std::to_string(f));
  }

  // 2. Verify LayoutSceneBuilder absorbs via bottom landing ears & 5-DBU lateral pin overhang slivers
  //    into passive shield_blocks when landing on a standard-cell LEF PIN, while keeping upper-layer routing active.
  TempDir tmp;
  const std::string itf_path = tmp.write("pin_via.itf", R"(
TECHNOLOGY = PIN_VIA_MOCK
HALF_NODE_SCALE_FACTOR = 1.0
DIELECTRIC TOP  { THICKNESS = 0.40 ER = 4.0 }
CONDUCTOR  M3   { THICKNESS = 0.20 WMIN = 0.10 SMIN = 0.10 RPSQ = 0.09 }
DIELECTRIC IMD2 { THICKNESS = 0.20 ER = 3.0 }
CONDUCTOR  M2   { THICKNESS = 0.20 WMIN = 0.10 SMIN = 0.10 RPSQ = 0.09 }
DIELECTRIC IMD1 { THICKNESS = 0.30 ER = 4.0 }
VIA V2 { FROM = M2 TO = M3 AREA = 0.0081 RPV = 2.0 }
)");
  const auto parsed = ircx::itf::readFile(itf_path);
  require(static_cast<bool>(parsed), "failed to parse pin_via.itf");

  ircx::Database db;
  auto& lt = db.get_layer_table();
  lt.register_design_layer(0, "SUBSTRATE");
  lt.register_design_layer(2, "MET2");
  lt.register_design_layer(3, "MET3");
  lt.register_design_layer(9, "VIA2");
  lt.register_mapping("MET2", "M2");
  lt.register_mapping("MET3", "M3");
  lt.register_mapping("VIA2", "V2");

  auto& ld = db.get_layout_data();
  ld.set_dbu_per_micron(1000);

  ircx::Net net;
  net.set_net_idx(0);
  net.set_net_name("net_pin_via");
  {
    // 0.090um wide MET2 stdcell PIN [255, 345] x [25, 560]
    ircx::Pin pin;
    pin.set_pin_name("u0:B0");
    pin.get_layer_shape_list().emplace_back(2, GTLRectInt(255, 25, 345, 560));
    net.get_pin_list().push_back(std::move(pin));

    // VIA2 at (300, 100) with MET2 bottom pad [255, 345] x [50, 150] inside pin and MET3 top pad [215, 385] x [50, 150]
    ircx::Via via;
    via.set_via_name("V2_0");
    via.set_point(GTLPointInt(300, 100));
    via.set_bottom_layer_shape(ircx::LayerShape(2, GTLRectInt(255, 50, 345, 150)));
    via.set_cut_layer_shape(ircx::LayerShape(9, GTLRectInt(255, 55, 345, 145)));
    via.set_top_layer_shape(ircx::LayerShape(3, GTLRectInt(215, 50, 385, 150)));
    net.get_via_list().push_back(std::move(via));
  }
  ld.get_net_list().push_back(std::move(net));

  auto& tp = db.get_topo_pool();
  {
    std::vector<ircx::TopoNode> nodes(4, ircx::TopoNode(0));
    std::vector<ircx::TopoEdge> edges;

    // In-pin 0.100um wide MET2 access stub [250, 350] x [50, 350] (5 DBU overhang on left/right of 90 DBU pin)
    ircx::TopoEdge e_m2_stub(0);
    e_m2_stub.set_layer_idx(2);
    e_m2_stub.set_start_node_idx(0);
    e_m2_stub.set_end_node_idx(1);
    e_m2_stub.set_shape(GTLRectInt(250, 50, 350, 350));
    edges.push_back(e_m2_stub);

    // VIA2 cut [0.50, 0.70]
    ircx::TopoEdge e_v2(0);
    e_v2.set_layer_idx(9);
    e_v2.set_start_node_idx(0);
    e_v2.set_end_node_idx(2);
    e_v2.set_via_name("V2_0");
    e_v2.set_shape(GTLRectInt(255, 55, 345, 145));
    edges.push_back(e_v2);

    // Active MET3 wire [300, 1000] x [50, 150]
    ircx::TopoEdge e_m3(0);
    e_m3.set_layer_idx(3);
    e_m3.set_start_node_idx(2);
    e_m3.set_end_node_idx(3);
    e_m3.set_shape(GTLRectInt(250, 50, 1050, 150));
    edges.push_back(e_m3);

    tp.add_net(std::move(nodes), std::move(edges));
  }

  const auto stack = ircx::field_solver::FieldStackAdapter::buildFromLayerTable(*parsed.technology, lt);
  const auto ls = ircx::field_solver::LayoutSceneBuilder::build(db, stack);
  require(ls.scene.conductors.size() == 1, "expected 1 conductor");
  const auto& cond = ls.scene.conductors[0];
  // M2 sits at [0.30, 0.50]: zero active blocks may exist on M2, while shield_blocks must hold the merged M2 pin + via pad!
  for (const sfs::Box3D& ab : cond.blocks) {
    require(!(ab.zl < 0.49 && ab.zr > 0.31),
            "in-pin MET2 stub 5nm slivers and VIA2 MET2 landing ears must not enter active_blocks");
  }
  require(!cond.shield_blocks.empty(), "merged MET2 pin and landing pad must be in shield_blocks");
}

}  // namespace

int main()
{
  testProcessModelSafeguards();
  testFieldStackAdapter();
  testCaptabGeneratorAndScaling();
  testNativeSignoffFixture();
  testFDM3DLayeredPlates();
  testFDM3DWireSlice();
  testFDM3DBoundaries();
  testInterfaceCommandsAndFRWPipeline();
  testPinShieldsViaEnclosuresAndEnvGround();
  testAsymmetricNetPairCouplingSymmetrization();
  testAnalyticalMultiLayerAndShortPinJunction();
  testDeepAdaptiveOctreeExactDeterminism();
  testAliasGreenTableAndPinViaLandingShielding();
  std::cout << "All RCXFieldSolverTest checks passed.\n";
  return EXIT_SUCCESS;
}
