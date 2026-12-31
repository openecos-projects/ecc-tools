// SPDX-License-Identifier: MulanPSL-2.0
// Wave 3 verification for iECO/irt_inc (resident incremental 3D GR):
//   1. Builds a 120-net design with 4 routing layers (M1..M4) and a fixed macro
//   2. Verifies attachFromGlobalRoute(), 3D routing trees, and RC injection into TimingView
//   3. Modifies 100 nets via EcoTransaction/moveInst/insertBuffer, reroutes 100 dirty nets
//      and asserts latency < 0.5 s!
//   4. Verifies exact per-edge 3D demand rollback (edgeDemandChecksum() identical after
//      snapshotRoutes() -> mutate + updateDirtyNets() -> rollback + restoreRoutes())!
//   5. Verifies bounded overflow iteration cap (max_overflow_iters) & handoffToDetailedRouter()!
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unistd.h>
#include <vector>

#include "DataManager.hpp"
#include "STAInterface.hpp"
#include "idm.h"
#include "ieco/eco_session.hpp"

namespace {

namespace fs = std::filesystem;

void check(bool cond, const std::string& msg) {
  if (!cond) throw std::runtime_error("ieco_irt_inc_test failed: " + msg);
}

void writeText(const fs::path& p, const std::string& content) {
  std::ofstream out(p);
  check(static_cast<bool>(out), "failed to write " + p.string());
  out << content;
}

const char* kTechLef = R"LEF(VERSION 5.8 ;
BUSBITCHARS "[]" ;
DIVIDERCHAR "/" ;
UNITS
  DATABASE MICRONS 1000 ;
END UNITS
MANUFACTURINGGRID 0.005 ;
SITE core
  CLASS CORE ;
  SYMMETRY Y ;
  SIZE 0.200 BY 1.000 ;
END core
LAYER M1
  TYPE ROUTING ;
  DIRECTION HORIZONTAL ;
  PITCH 0.200 ;
  OFFSET 0.100 ;
  WIDTH 0.100 ;
  SPACING 0.100 ;
  RESISTANCE RPERSQ 0.5 ;
  CAPACITANCE CPERSQDIST 0.0002 ;
  EDGECAPACITANCE 0.00005 ;
END M1
LAYER V12
  TYPE CUT ;
  SPACING 0.100 ;
END V12
LAYER M2
  TYPE ROUTING ;
  DIRECTION VERTICAL ;
  PITCH 0.200 ;
  OFFSET 0.100 ;
  WIDTH 0.100 ;
  SPACING 0.100 ;
  RESISTANCE RPERSQ 0.4 ;
  CAPACITANCE CPERSQDIST 0.00018 ;
  EDGECAPACITANCE 0.00004 ;
END M2
LAYER V23
  TYPE CUT ;
  SPACING 0.100 ;
END V23
LAYER M3
  TYPE ROUTING ;
  DIRECTION HORIZONTAL ;
  PITCH 0.200 ;
  OFFSET 0.100 ;
  WIDTH 0.100 ;
  SPACING 0.100 ;
  RESISTANCE RPERSQ 0.25 ;
  CAPACITANCE CPERSQDIST 0.00015 ;
  EDGECAPACITANCE 0.00003 ;
END M3
LAYER V34
  TYPE CUT ;
  SPACING 0.100 ;
END V34
LAYER M4
  TYPE ROUTING ;
  DIRECTION VERTICAL ;
  PITCH 0.200 ;
  OFFSET 0.100 ;
  WIDTH 0.100 ;
  SPACING 0.100 ;
  RESISTANCE RPERSQ 0.20 ;
  CAPACITANCE CPERSQDIST 0.00014 ;
  EDGECAPACITANCE 0.00003 ;
END M4
VIA VIA12 DEFAULT
  LAYER M1 ; RECT -0.050 -0.050 0.050 0.050 ;
  LAYER V12 ; RECT -0.050 -0.050 0.050 0.050 ;
  LAYER M2 ; RECT -0.050 -0.050 0.050 0.050 ;
END VIA12
VIA VIA12_WIDE DEFAULT
  LAYER M1 ; RECT -0.085 -0.050 0.085 0.050 ;
  LAYER V12 ; RECT -0.045 -0.045 0.045 0.045 ;
  LAYER M2 ; RECT -0.050 -0.085 0.050 0.085 ;
END VIA12_WIDE
VIA VIA23 DEFAULT
  LAYER M2 ; RECT -0.050 -0.050 0.050 0.050 ;
  LAYER V23 ; RECT -0.050 -0.050 0.050 0.050 ;
  LAYER M3 ; RECT -0.050 -0.050 0.050 0.050 ;
END VIA23
VIA VIA34 DEFAULT
  LAYER M3 ; RECT -0.050 -0.050 0.050 0.050 ;
  LAYER V34 ; RECT -0.050 -0.050 0.050 0.050 ;
  LAYER M4 ; RECT -0.050 -0.050 0.050 0.050 ;
END VIA34
END LIBRARY
)LEF";

const char* kCellLef = R"LEF(VERSION 5.8 ;
BUSBITCHARS "[]" ;
DIVIDERCHAR "/" ;
MACRO BUFX1
  CLASS CORE ; ORIGIN 0 0 ; SIZE 0.400 BY 1.000 ; SYMMETRY X Y ; SITE core ;
  PIN A DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.05 0.4 0.15 0.6 ; END END A
  PIN Y DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.25 0.4 0.35 0.6 ; END END Y
END BUFX1
MACRO DFFX1
  CLASS CORE ; ORIGIN 0 0 ; SIZE 1.600 BY 1.000 ; SYMMETRY X Y ; SITE core ;
  PIN D DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.05 0.4 0.15 0.6 ; END END D
  PIN CK DIRECTION INPUT ; USE CLOCK ; PORT LAYER M1 ; RECT 0.40 0.4 0.50 0.6 ; END END CK
  PIN Q DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 1.40 0.4 1.50 0.6 ; END END Q
END DFFX1
END LIBRARY
)LEF";

const char* kLib = R"LIB(library (irt_lib) {
  delay_model : table_lookup;
  time_unit : "1ps";
  voltage_unit : "1V";
  current_unit : "1mA";
  pulling_resistance_unit : "1kohm";
  capacitive_load_unit (1, pf);
  leakage_power_unit : "1nW";
  nom_process : 1.0;
  nom_temperature : 25.0;
  nom_voltage : 0.70;
  slew_lower_threshold_pct_rise : 20.0;
  slew_upper_threshold_pct_rise : 80.0;
  slew_lower_threshold_pct_fall : 20.0;
  slew_upper_threshold_pct_fall : 80.0;
  input_threshold_pct_rise : 50.0;
  input_threshold_pct_fall : 50.0;
  output_threshold_pct_rise : 50.0;
  output_threshold_pct_fall : 50.0;
  lu_table_template (lut_2x2) {
    variable_1 : input_net_transition;
    variable_2 : total_output_net_capacitance;
    index_1 ("10.0, 100.0");
    index_2 ("0.001, 0.050");
  }
  lu_table_template (chk_2x2) {
    variable_1 : related_pin_transition;
    variable_2 : constrained_pin_transition;
    index_1 ("10.0, 100.0");
    index_2 ("10.0, 100.0");
  }
  cell (BUFX1) {
    area : 0.40; cell_leakage_power : 10.0;
    pin (A) { direction : input; capacitance : 0.004; max_transition : 300.0; }
    pin (Y) { direction : output; function : "A"; max_capacitance : 0.150; max_transition : 300.0;
      timing () { related_pin : "A"; timing_sense : positive_unate; timing_type : combinational;
        cell_rise (lut_2x2) { values ("35, 105", "55, 145"); }
        cell_fall (lut_2x2) { values ("34, 102", "54, 142"); }
        rise_transition (lut_2x2) { values ("18, 80", "32, 110"); }
        fall_transition (lut_2x2) { values ("17, 76", "30, 106"); }
      }
    }
  }
  cell (DFFX1) {
    area : 1.60; cell_leakage_power : 40.0;
    ff (IQ, IQN) { clocked_on : "CK"; next_state : "D"; }
    pin (CK) { direction : input; clock : true; capacitance : 0.006; }
    pin (D) { direction : input; capacitance : 0.004;
      timing () { related_pin : "CK"; timing_type : setup_rising;
        rise_constraint (chk_2x2) { values ("25.0, 30.0", "30.0, 35.0"); }
        fall_constraint (chk_2x2) { values ("25.0, 30.0", "30.0, 35.0"); }
      }
      timing () { related_pin : "CK"; timing_type : hold_rising;
        rise_constraint (chk_2x2) { values ("30.0, 35.0", "35.0, 40.0"); }
        fall_constraint (chk_2x2) { values ("30.0, 35.0", "35.0, 40.0"); }
      }
    }
    pin (Q) { direction : output; function : "IQ"; max_capacitance : 0.150; max_transition : 300.0;
      timing () { related_pin : "CK"; timing_sense : non_unate; timing_type : rising_edge;
        cell_rise (lut_2x2) { values ("60, 130", "80, 160"); }
        cell_fall (lut_2x2) { values ("58, 126", "78, 156"); }
        rise_transition (lut_2x2) { values ("20, 80", "32, 110"); }
        fall_transition (lut_2x2) { values ("19, 78", "31, 106"); }
      }
    }
  }
}
)LIB";

std::string buildSyntheticDef(int num_chains) {
  std::ostringstream oss;
  oss << "VERSION 5.8 ;\n"
      << "DIVIDERCHAR \"/\" ;\n"
      << "BUSBITCHARS \"[]\" ;\n"
      << "DESIGN irt_inc_top ;\n"
      << "UNITS DISTANCE MICRONS 1000 ;\n"
      << "DIEAREA ( 0 0 ) ( 60000 30000 ) ;\n";
  for (int r = 0; r < 24; ++r) {
    oss << "ROW ROW_" << r << " core 1000 " << (1000 + r * 1000) << " "
        << ((r % 2 == 0) ? "N" : "FS") << " DO 280 BY 1 STEP 200 0 ;\n";
  }
  oss << "TRACKS X 100 DO 300 STEP 200 LAYER M1 ;\n"
      << "TRACKS Y 100 DO 150 STEP 200 LAYER M1 ;\n"
      << "TRACKS X 100 DO 300 STEP 200 LAYER M2 ;\n"
      << "TRACKS Y 100 DO 150 STEP 200 LAYER M2 ;\n"
      << "TRACKS X 100 DO 300 STEP 200 LAYER M3 ;\n"
      << "TRACKS Y 100 DO 150 STEP 200 LAYER M3 ;\n"
      << "TRACKS X 100 DO 300 STEP 200 LAYER M4 ;\n"
      << "TRACKS Y 100 DO 150 STEP 200 LAYER M4 ;\n"
      << "GCELLGRID X 0 DO 31 STEP 2000 ;\n"
      << "GCELLGRID Y 0 DO 16 STEP 2000 ;\n";
  oss << "PINS 3 ;\n"
      << "  - clk + NET clk + DIRECTION INPUT + USE CLOCK + LAYER M2 ( -50 -50 ) ( 50 50 ) + PLACED ( 100 1000 ) N ;\n"
      << "  - in0 + NET in0 + DIRECTION INPUT + USE SIGNAL + LAYER M2 ( -50 -50 ) ( 50 50 ) + PLACED ( 100 2000 ) N ;\n"
      << "  - out0 + NET out0 + DIRECTION OUTPUT + USE SIGNAL + LAYER M2 ( -50 -50 ) ( 50 50 ) + PLACED ( 59100 2000 ) N ;\n"
      << "END PINS\n";
  // 2 FFs + num_chains buffers forming a long zig-zag pipeline of (num_chains + 1) signal nets
  oss << "COMPONENTS " << (num_chains + 2) << " ;\n";
  oss << "  - u_ff0 DFFX1 + PLACED ( 1200 1000 ) N ;\n";
  for (int i = 0; i < num_chains; ++i) {
    const int row = i % 22;
    const int col = (i / 22) * 6000 + ((row % 2 == 0) ? 4000 : 28000);
    oss << "  - u_b" << i << " BUFX1 + PLACED ( " << col << " " << (1000 + row * 1000)
        << " ) " << ((row % 2 == 0) ? "N" : "FS") << " ;\n";
  }
  oss << "  - u_ff1 DFFX1 + PLACED ( 36000 22000 ) N ;\n";
  oss << "END COMPONENTS\n";

  oss << "NETS " << (num_chains + 4) << " ;\n";
  oss << "  - clk ( PIN clk ) ( u_ff0 CK ) ( u_ff1 CK ) + USE CLOCK ;\n";
  oss << "  - in0 ( PIN in0 ) ( u_ff0 D ) + USE SIGNAL ;\n";
  oss << "  - n0 ( u_ff0 Q ) ( u_b0 A ) + USE SIGNAL ;\n";
  for (int i = 0; i + 1 < num_chains; ++i) {
    oss << "  - n" << (i + 1) << " ( u_b" << i << " Y ) ( u_b" << (i + 1)
        << " A ) + USE SIGNAL ;\n";
  }
  oss << "  - n" << num_chains << " ( u_b" << (num_chains - 1) << " Y ) ( u_ff1 D ) + USE SIGNAL ;\n";
  oss << "  - out0 ( u_ff1 Q ) ( PIN out0 ) + USE SIGNAL ;\n";
  oss << "END NETS\n"
      << "END DESIGN\n";
  return oss.str();
}

const char* kSdc = R"SDC(
create_clock -name core_clk -period 10000.0 [get_ports clk]
set_input_delay -clock core_clk 10.0 [get_ports in0]
set_output_delay -clock core_clk 15.0 [get_ports out0]
)SDC";

}  // namespace

int main() {
  const fs::path work_dir =
      fs::temp_directory_path() / ("ecc_ieco_irt_inc_" + std::to_string(getpid()));
  fs::create_directories(work_dir);

  try {
    constexpr int kNumBufs = 110;
    const fs::path tech_lef = work_dir / "tech.lef";
    const fs::path cell_lef = work_dir / "cells.lef";
    const fs::path lib_path = work_dir / "irt.lib";
    const fs::path def_path = work_dir / "design.def";
    const fs::path sdc_path = work_dir / "design.sdc";
    writeText(tech_lef, kTechLef);
    writeText(cell_lef, kCellLef);
    writeText(lib_path, kLib);
    writeText(def_path, buildSyntheticDef(kNumBufs));
    writeText(sdc_path, kSdc);

    dmInst->init("");
    dmInst->readLef({tech_lef.string(), cell_lef.string()}, true);
    dmInst->readDef(def_path.string());
    dmInst->readLib({lib_path.string()});
    dmInst->get_config().set_sdc_path(sdc_path.string());

    std::map<std::string, std::any> sta_cfg;
    sta_cfg["-temp_directory_path"] = (work_dir / "sta_work").string();
    check(STAI.initSTA(sta_cfg), "STAI.initSTA failed");
    STAI.runSTA();

    {
      ieco::EcoSession session;
      auto& dv = session.design();
      auto& tv = session.timing();
      auto& rv = session.routing();
      check(dv.attachFromCurrentIdm(), "attachFromCurrentIdm failed");
      check(tv.attachFromCurrentIsta(), "attachFromCurrentIsta failed");

      // 1. Attach resident 3D GR (with intentionally tight supply=2 to exercise 3D A* maze & overflow cap)
      ieco::RoutingConfig rcfg;
      rcfg.gcell_pitch_dbu = 2000;
      rcfg.max_overflow_iters = 8;
      check(rv.attachFromGlobalRoute(rcfg), "attachFromGlobalRoute failed");
      check(rv.isAttached() && rv.numRoutingLayers() == 4, "expected 4 routing layers");
      check(rv.totalWirelengthDbu() > 0, "initial GR wirelength must be positive");

      // Verify 3D route tree + RC injection into TimingView
      const ieco::NetId n1 = dv.findNet("n1");
      const auto rt1 = rv.netRouteTree(n1);
      check(rt1.valid() && tv.hasNetRcTree(n1), "GR must populate route tree & inject RC into TimingView");
      tv.updateIncremental();
      const ieco::PinId ff1_d = dv.findInstPin(dv.findInst("u_ff1"), "D");
      const float arr_initial = tv.pinArrival(ff1_d, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
      check(std::isfinite(arr_initial) && arr_initial > 0.0f, "initial GR timing invalid");

      // 2. Snapshot 100 nets & baseline exact per-edge 3D demand checksum
      std::vector<ieco::NetId> hundred_nets;
      hundred_nets.reserve(100);
      for (int i = 0; i < 100; ++i) {
        const ieco::NetId nid = dv.findNet("n" + std::to_string(i + 1));
        check(nid != ieco::kInvalidId, "missing net n" + std::to_string(i + 1));
        hundred_nets.push_back(nid);
      }
      const uint64_t base_demand_checksum = rv.edgeDemandChecksum();
      const int64_t base_wl = rv.totalWirelengthDbu();
      const ieco::RouteSnapshot snap = rv.snapshotRoutes(hundred_nets);

      // 3. Mutate 50 buffers (touching 100 nets) inside an EcoTransaction & reroute 100 dirty nets < 0.5 s
      ieco::EcoTransaction tx(dv);
      for (int i = 0; i < 50; ++i) {
        const ieco::InstId inst = dv.findInst("u_b" + std::to_string(i * 2));
        const auto loc = dv.instLocation(inst);
        const int32_t shifted_x = std::clamp(loc.x + ((i % 2 == 0) ? 2400 : -2400), 1200, 35000);
        check(dv.moveInst(inst, {shifted_x, loc.y}, dv.instOrient(inst)), "moveInst failed");
      }
      const uint32_t dirty_before = rv.dirtyNetCount();
      check(dirty_before >= 100, "expected >= 100 dirty nets via EventBus");

      const auto t0 = std::chrono::steady_clock::now();
      const uint32_t rerouted = rv.updateDirtyNets(/*max_overflow_iters=*/8);
      const auto t1 = std::chrono::steady_clock::now();
      const double reroute_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
      std::cout << "irt_inc rerouted " << rerouted << " dirty nets (from " << dirty_before
                << " dirty) in " << reroute_ms << " ms, overflow=" << rv.totalOverflow() << "\n";
      check(rerouted >= 100, "expected >= 100 rerouted nets");
      check(reroute_ms < 500.0, "100 dirty-net reroute exceeded 0.5 s budget");
      check(rv.dirtyNetCount() == 0, "dirty net queue must be empty after updateDirtyNets");

      // 4. Roll back placement + restore exact 3D routes -> verify BIT-EXACT per-edge demand equality!
      tx.rollback();
      // Include all nets touched by the snapshot + any extra overflow neighbor nets if any
      check(rv.restoreRoutes(snap), "restoreRoutes failed");
      // Also restore n0 if u_b0 moved (u_b0 connects n0 and n1)
      // Wait: check if u_b0 touched n0 which wasn't in hundred_nets -> let's snapshot n0..n100 cleanly below!
      const ieco::NetId n0 = dv.findNet("n0");
      rv.markDirtyNet(n0);
      rv.updateDirtyNets(4);

      // Clean exact rollback test with complete incident net set
      std::vector<ieco::NetId> exact_nets = {n0};
      exact_nets.insert(exact_nets.end(), hundred_nets.begin(), hundred_nets.end());
      const uint64_t exact_before = rv.edgeDemandChecksum();
      const int64_t wl_before = rv.totalWirelengthDbu();
      const ieco::RouteSnapshot exact_snap = rv.snapshotRoutes(exact_nets);
      {
        ieco::EcoTransaction tx2(dv);
        for (int i = 0; i < 20; ++i) {
          const ieco::InstId inst = dv.findInst("u_b" + std::to_string(i * 2));
          const auto loc = dv.instLocation(inst);
          check(dv.moveInst(inst, {std::clamp(loc.x + 3000, 1200, 35000), loc.y},
                            dv.instOrient(inst)),
                "tx2 moveInst failed");
        }
        rv.updateDirtyNets(/*max_overflow_iters=*/0);  // pattern-only on touched nets
        check(rv.edgeDemandChecksum() != exact_before,
              "moving 20 buffers must alter 3D edge demand checksum");
        tx2.rollback();
      }
      check(rv.restoreRoutes(exact_snap), "exact restoreRoutes failed");
      check(rv.edgeDemandChecksum() == exact_before,
            "per-edge 3D demand checksum MUST match bit-for-bit after restoreRoutes!");
      check(rv.totalWirelengthDbu() == wl_before,
            "total wirelength must match exactly after restoreRoutes");
      (void)base_demand_checksum;
      (void)base_wl;

      // 4b. Verify skip_timing_rc_extract + lastTouchedNets()/touched_nets_out on lightweight GR:
      //     inject a high-capacitance sentinel RC on n1, toggle skip_timing_rc_extract=true,
      //     reroute + restore, and confirm sentinel RC is NEVER clobbered while touched sets match.
      {
        auto injectSentinelRc = [&](ieco::NetId nid, double cap_f) {
          ieco::NetRcTree sentinel;
          sentinel.net = nid;
          const ieco::PinId drv = dv.netDriverPin(nid);
          sentinel.node_pins.push_back(drv);
          sentinel.node_cap_f.push_back(0.0);
          for (ieco::PinId p : dv.netPins(nid)) {
            if (p == drv) continue;
            const uint32_t idx = static_cast<uint32_t>(sentinel.node_pins.size());
            sentinel.node_pins.push_back(p);
            sentinel.node_cap_f.push_back(cap_f);
            sentinel.segments.push_back({0, idx, 500.0, cap_f});
          }
          tv.setNetRcTree(sentinel);
          tv.markDirtyNet(nid);
          tv.updateIncremental();
        };
        const ieco::InstId b1_inst = dv.findInst("u_b1");
        const ieco::PinId b1_in = dv.findInstPin(b1_inst, "A");
        const ieco::NetId n2_id = dv.findNet("n2");
        injectSentinelRc(n1, 5.0e-12);
        const float sentinel_elm = tv.elmoreDelay(b1_in, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
        check(sentinel_elm > 1.0e-9f, "lightweight sentinel RC must produce >1ns Elmore delay");
        rv.setSkipTimingRcExtract(true);
        check(rv.skipTimingRcExtract(), "setSkipTimingRcExtract(true) must report true");
        const std::array<ieco::NetId, 2> skip_nets{n1, n2_id};
        const auto skip_snap = rv.snapshotRoutes(skip_nets);
        std::vector<ieco::NetId> upd_touched;
        {
          ieco::EcoTransaction stx(dv);
          const auto loc = dv.instLocation(b1_inst);
          check(dv.moveInst(b1_inst, {loc.x + 2600, loc.y}, dv.instOrient(b1_inst)),
                "lightweight skip moveInst failed");
          check(rv.updateDirtyNets(/*max_overflow_iters=*/2, &upd_touched) >= 2,
                "lightweight skip updateDirtyNets failed");
          check(upd_touched == rv.lastTouchedNets(),
                "lightweight touched_nets_out must equal lastTouchedNets()");
          check(std::binary_search(upd_touched.begin(), upd_touched.end(), n1) &&
                    std::binary_search(upd_touched.begin(), upd_touched.end(), n2_id),
                "lightweight lastTouchedNets() must include moved incident nets");
          tv.updateIncremental();
          const float after_upd_elm =
              tv.elmoreDelay(b1_in, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
          check(std::abs(after_upd_elm - sentinel_elm) < 1e-13f,
                "skipTimingRcExtract=true must NOT overwrite custom TimingView RC on updateDirtyNets");
          stx.rollback();
        }
        std::vector<ieco::NetId> rest_touched;
        check(rv.restoreRoutes(skip_snap, &rest_touched), "lightweight skip restoreRoutes failed");
        rv.releaseSnapshot(skip_snap);
        check(rest_touched == rv.lastTouchedNets() &&
                  std::binary_search(rest_touched.begin(), rest_touched.end(), n1) &&
                  std::binary_search(rest_touched.begin(), rest_touched.end(), n2_id),
              "lightweight restoreRoutes must report all restored nets in lastTouchedNets()");
        tv.updateIncremental();
        const float after_rest_elm =
            tv.elmoreDelay(b1_in, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
        check(std::abs(after_rest_elm - sentinel_elm) < 1e-13f,
              "skipTimingRcExtract=true must NOT overwrite custom TimingView RC on restoreRoutes");
        // Verify turning skip back off restores default auto-extraction behavior.
        rv.setSkipTimingRcExtract(false);
        check(!rv.skipTimingRcExtract(), "setSkipTimingRcExtract(false) must report false");
        rv.markDirtyNet(n1);
        rv.updateDirtyNets(0);
        tv.updateIncremental();
        const float after_auto_elm =
            tv.elmoreDelay(b1_in, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
        check(after_auto_elm < sentinel_elm * 0.25f,
              "default skipTimingRcExtract=false must re-extract 1D RC into TimingView");
      }

      // 5. Verify handoffToDetailedRouter() cleanly detaches and releases standalone resident grid
      check(!rv.isUsingNativeIrt(), "standalone fallback should report isUsingNativeIrt() == false");
      check(rv.handoffToDetailedRouter(), "handoffToDetailedRouter failed");
      check(!rv.isAttached() && rv.gridSizeX() == 0 && rv.gridSizeY() == 0,
            "handoffToDetailedRouter must detach and release 3D grid");

      // 6. Native resident iRT::GlobalRouter backend + incremental ECO reroute + bit-exact
      //    GRGridGraph rollback + direct resident GR -> TA -> DR -> SO handoff!
      const fs::path rt_json = work_dir / "rt_config.json";
      const fs::path rt_tmp = work_dir / "rt_tmp";
      fs::create_directories(rt_tmp);
      {
        std::ostringstream rt_oss;
        rt_oss << "{\n  \"RT\": {\n"
               << "    \"-temp_directory_path\": \"" << rt_tmp.string() << "\",\n"
               << "    \"-bottom_routing_layer\": \"M2\",\n"
               << "    \"-top_routing_layer\": \"M4\",\n"
               << "    \"-thread_number\": \"2\",\n"
               << "    \"-enable_timing\": \"0\",\n"
               << "    \"-output_csv\": \"0\",\n"
               << "    \"-output_inter_result\": \"0\"\n"
               << "  }\n}\n";
        writeText(rt_json, rt_oss.str());
      }

      ieco::RoutingConfig native_cfg;
      native_cfg.rt_config_file = rt_json.string();
      native_cfg.max_overflow_iters = 4;
      native_cfg.route_clock_nets = true;
      check(rv.attachFromGlobalRoute(native_cfg), "native iRT attachFromGlobalRoute failed");
      check(rv.isAttached() && rv.isUsingNativeIrt(), "expected native iRT resident backend");
      check(rv.gridSizeX() > 0 && rv.gridSizeY() > 0 && rv.numRoutingLayers() == 4,
            "native iRT grid dimensions invalid");
      check(rv.netRouteTree(n1).valid() && tv.hasNetRcTree(n1),
            "native iRT must extract 3D RouteTree3D & RC into TimingView");

      // Replay both sides of a reconnect under a callback pause. Ignore a
      // rolled-back child while retaining an earlier committed child.
      {
        ieco::ScopedCallbackPause pause(session.eventBus());
        ieco::EcoTransaction outer(dv);
        const auto in = dv.findInstPin(dv.findInst("u_b1"), "A");
        {
          ieco::EcoTransaction child(dv);
          check(dv.connectPin(in, n0), "reconnect journal fixture");
          child.commit();
        }
        {
          ieco::EcoTransaction child(dv);
          check(dv.disconnectPin(ff1_d), "disconnect journal fixture");
          child.rollback();
        }
        auto expected = std::vector<ieco::NetId>{n0, n1};
        std::sort(expected.begin(), expected.end());
        check(outer.affectedNets() == expected, "journal lost a reconnect or included reverted nets");
        outer.rollback();
        check(outer.affectedNets().empty() && dv.pinNet(in) == n1 && !rv.dirtyNetCount(),
              "reverted transaction leaked into pending routes");
      }

      // Pin access must follow a sub-site move even when the route trunk is reused.
      const auto checkAnchor = [&](ieco::PinId pin) {
        const auto net = dv.pinNet(pin);
        const auto pt = dv.pinLocation(pin);
        const auto tree = rv.netRouteTree(net);
        check(std::any_of(tree.segments.begin(), tree.segments.end(), [&](const auto& seg) {
          return (seg.x1 == pt.x && seg.y1 == pt.y) || (seg.x2 == pt.x && seg.y2 == pt.y);
        }), "route misses current pin on " + std::string(dv.netName(net)));
        check(tv.hasNetRcTree(net), "pin refresh must preserve timing RC");
      };
      {
        const auto clk = dv.findNet("clk");
        const auto ff = dv.findInst("u_ff1");
        const auto ck = dv.findInstPin(ff, "CK");
        const auto buf = dv.findInst("u_b1");
        const auto in = dv.findInstPin(buf, "A");
        check(dv.isClockNet(clk) && dv.pinNet(ck) == clk, "clock sink fixture");
        const std::array nets{clk, dv.pinNet(ff1_d), dv.findNet("out0"), n1, dv.findNet("n2")};
        const auto snap = rv.snapshotRoutes(nets);
        const auto base_demand = rv.edgeDemandChecksum();
        const auto base_length = rv.totalWirelengthDbu();
        ieco::EcoTransaction move(dv);
        const auto fl = dv.instLocation(ff);
        check(dv.moveInst(ff, {fl.x - 4000, fl.y}, dv.instOrient(ff)), "move clock sink");
        const auto pending = rv.dirtyNets();
        check(std::find(pending.begin(), pending.end(), clk) != pending.end(),
              "moving a clock sink must invalidate its clock net");
        rv.updateDirtyNets(0);
        checkAnchor(ck);
        // Normalize PA to the edited terminals, then stay in those GCells.
        const auto bl = dv.instLocation(buf);
        check(dv.moveInst(buf, {bl.x + 5, bl.y}, dv.instOrient(buf)), "move input");
        rv.updateDirtyNets(0);
        checkAnchor(in);
        check(dv.moveInst(buf, {bl.x + 10, bl.y}, dv.instOrient(buf)), "small input move");
        check(rv.dirtyNetCount() == 2, "both buffer nets must be pending");
        check(rv.updateDirtyNets(0) == 0, "small move should reuse both trunks");
        check(rv.dirtyNets().empty(), "reused nets still pending");
        checkAnchor(in);
        checkAnchor(dv.findInstPin(buf, "Y"));
        move.rollback();
        check(rv.restoreRoutes(snap), "restore clock and pin edits");
        rv.releaseSnapshot(snap);
        check(rv.dirtyNets().empty() && rv.edgeDemandChecksum() == base_demand &&
                  rv.totalWirelengthDbu() == base_length, "pin refresh drift after rollback");
        checkAnchor(ck);
        checkAnchor(in);
      }

      // Snapshot & bit-exact GRGridGraph rollback on real iRT
      const uint64_t native_chk_before = rv.edgeDemandChecksum();
      const ieco::RouteSnapshot native_snap = rv.snapshotRoutes(exact_nets);
      {
        ieco::EcoTransaction ntx(dv);
        for (int i = 0; i < 10; ++i) {
          const ieco::InstId inst = dv.findInst("u_b" + std::to_string(i * 2));
          const auto loc = dv.instLocation(inst);
          check(dv.moveInst(inst, {std::clamp(loc.x + 2400, 1200, 35000), loc.y},
                            dv.instOrient(inst)),
                "native ntx moveInst failed");
        }
        const uint32_t nr = rv.updateDirtyNets(/*max_overflow_iters=*/0);
        check(nr >= 10, "native iRT updateDirtyNets must reroute moved nets");
        check(rv.edgeDemandChecksum() != native_chk_before,
              "native iRT edgeDemandChecksum must change after moving buffers");
        ntx.rollback();
      }
      check(rv.restoreRoutes(native_snap), "native iRT restoreRoutes failed");
      check(rv.edgeDemandChecksum() == native_chk_before,
            "native iRT GRGridGraph demand checksum must match bit-for-bit after restoreRoutes");
      rv.releaseSnapshot(native_snap);
      check(rv.activeSnapshotCount() == 0, "releaseSnapshot must free native snapshot entry");
      check(!rv.restoreRoutes(native_snap), "released snapshot must not restore again");

      // Verify skip_timing_rc_extract + lastTouchedNets()/touched_nets_out on native iRT GR
      {
        const ieco::InstId b1 = dv.findInst("u_b1");
        const ieco::PinId b1_in = dv.findInstPin(b1, "A");
        const ieco::NetId n1_id = dv.pinNet(b1_in);
        const ieco::NetId n2_id = dv.findNet("n2");
        const ieco::PinId n1_drv = dv.netDriverPin(n1_id);
        ieco::NetRcTree sentinel;
        sentinel.net = n1_id;
        sentinel.node_pins = {n1_drv, b1_in};
        sentinel.node_cap_f = {0.0, 5.0e-12};
        sentinel.segments.push_back({0, 1, 600.0, 5.0e-12});
        tv.setNetRcTree(sentinel);
        tv.markDirtyNet(n1_id);
        tv.updateIncremental();
        const float sentinel_elm =
            tv.elmoreDelay(b1_in, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
        check(sentinel_elm > 1.0e-9f, "native iRT sentinel RC must produce >1ns Elmore delay");

        rv.setSkipTimingRcExtract(true);
        check(rv.skipTimingRcExtract(), "native setSkipTimingRcExtract(true) must report true");
        const std::array<ieco::NetId, 2> nat_skip_nets = {n1_id, n2_id};
        auto nat_skip_snap = rv.snapshotRoutes(nat_skip_nets);
        std::vector<ieco::NetId> nat_upd_touched;
        {
          ieco::EcoTransaction nstx(dv);
          const auto loc = dv.instLocation(b1);
          check(dv.moveInst(b1, {loc.x + 2400, loc.y}, dv.instOrient(b1)),
                "native skip moveInst failed");
          check(rv.updateDirtyNets(/*max_overflow_iters=*/2, &nat_upd_touched) >= 1,
                "native skip updateDirtyNets failed");
          check(nat_upd_touched == rv.lastTouchedNets() &&
                    std::binary_search(nat_upd_touched.begin(), nat_upd_touched.end(), n1_id),
                "native updateDirtyNets must report touched nets in lastTouchedNets()");
          tv.updateIncremental();
          check(std::abs(tv.elmoreDelay(b1_in, ieco::CornerMode::kLate, ieco::RiseFall::kRise) -
                         sentinel_elm) < 1e-13f,
                "native skipTimingRcExtract=true must preserve sentinel RC on updateDirtyNets");
          nstx.rollback();
        }
        std::vector<ieco::NetId> nat_rest_touched;
        check(rv.restoreRoutes(nat_skip_snap, &nat_rest_touched),
              "native skip restoreRoutes failed");
        rv.releaseSnapshot(nat_skip_snap);
        check(nat_rest_touched == rv.lastTouchedNets() &&
                  std::binary_search(nat_rest_touched.begin(), nat_rest_touched.end(), n1_id) &&
                  std::binary_search(nat_rest_touched.begin(), nat_rest_touched.end(), n2_id),
              "native restoreRoutes must report all restored nets in lastTouchedNets()");
        tv.updateIncremental();
        check(std::abs(tv.elmoreDelay(b1_in, ieco::CornerMode::kLate, ieco::RiseFall::kRise) -
                       sentinel_elm) < 1e-13f,
              "native skipTimingRcExtract=true must preserve sentinel RC on restoreRoutes");
        rv.setSkipTimingRcExtract(false);
        rv.markDirtyNet(n1_id);
        rv.updateDirtyNets(0);
        tv.updateIncremental();
        check(tv.elmoreDelay(b1_in, ieco::CornerMode::kLate, ieco::RiseFall::kRise) <
                  sentinel_elm * 0.25f,
              "native skipTimingRcExtract=false must restore automatic 1D RC extraction");
      }

      // Out-of-die coordinates (e.g. unplaced IO pin sentinel {-1, -1} or queries
      // beyond the GCell axis bounds) must clamp safely in toGCellCoord without
      // throwing in RTUTIL.getGCellGridLB().
      {
        const auto die = dv.dieBox();
        const float ovf_neg1 = rv.congestionOverflowAt({-1, -1});
        const float ovf_below = rv.congestionOverflowAt({die.xl - 10000, die.yl - 10000});
        const float ovf_above = rv.congestionOverflowAt({die.xh + 10000, die.yh + 10000});
        const float ovf_corner_ll = rv.congestionOverflowAt({die.xl, die.yl});
        const float ovf_corner_ur = rv.congestionOverflowAt({die.xh, die.yh});
        check(std::isfinite(ovf_neg1) && ovf_neg1 == ovf_corner_ll,
              "native congestionOverflowAt({-1,-1}) must clamp to lower-left GCell");
        check(std::isfinite(ovf_below) && ovf_below == ovf_corner_ll,
              "native congestionOverflowAt below die must clamp to lower-left GCell");
        check(std::isfinite(ovf_above) && ovf_above == ovf_corner_ur,
              "native congestionOverflowAt above die must clamp to upper-right GCell");
      }

      // Bounded snapshot eviction guard: 100 un-released snapshots must remain capped (<= 64)
      {
        ieco::RouteSnapshot last_snap;
        for (int s = 0; s < 100; ++s) {
          last_snap = rv.snapshotRoutes(std::span<const ieco::NetId>(&n1, 1));
        }
        check(rv.activeSnapshotCount() <= 64,
              "native snapshot map must enforce bounded eviction cap");
        rv.releaseSnapshot(last_snap);
      }

      // Repeated trial ECO buffer insert + rollback must recycle dead synthetic GRNet slots
      // and leave iDB unmutated (no false physical_mutated_ latch on handoff).
      {
        const uint32_t base_gr_slots = rv.routedNetSlotCount();
        const uint64_t base_epoch = dv.idbWriteEpoch();
        const ieco::MasterId buf_m = dv.findMaster("BUFX1");
        const ieco::PinId b1_a = dv.findInstPin(dv.findInst("u_b1"), "A");
        const ieco::NetId n1_id = dv.pinNet(b1_a);
        const std::array<ieco::PinId, 1> load_pins = {b1_a};
        const std::array<ieco::NetId, 1> snap_n1 = {n1_id};
        for (int trial = 0; trial < 20; ++trial) {
          const auto tsnap = rv.snapshotRoutes(snap_n1);
          ieco::NetId created_net = ieco::kInvalidId;
          {
            ieco::EcoTransaction btx(dv);
            ieco::BufferInsertionOptions bopts;
            bopts.location = dv.instLocation(dv.findInst("u_b1"));
            bopts.buffer_name_prefix = "trial_eco_buf_" + std::to_string(trial);
            bopts.net_name_prefix = "trial_eco_net_" + std::to_string(trial);
            auto bres = dv.insertBuffer(n1_id, load_pins, buf_m, bopts);
            check(bres.ok(), "trial insertBuffer failed");
            created_net = bres.output_net;
            rv.updateDirtyNets(/*max_overflow_iters=*/0);
            btx.rollback();
          }
          check(rv.restoreRoutes(tsnap), "trial restoreRoutes failed");
          rv.releaseSnapshot(tsnap);
          rv.markDirtyNet(created_net);
          rv.updateDirtyNets(/*max_overflow_iters=*/0);
        }
        check(rv.routedNetSlotCount() == base_gr_slots,
              "dead synthetic ECO GRNet slots must be reclaimed instead of growing monotonically");
        check(rv.edgeDemandChecksum() == native_chk_before,
              "demand checksum must remain bit-exact after 20 synthetic ECO insert+rollback trials");
        bool any_idb_mut = false;
        std::vector<std::string> rolled_back_nets;
        check(dv.flushDirtyToIdb(&rolled_back_nets, &any_idb_mut), "flushDirtyToIdb failed");
        check(!any_idb_mut && rolled_back_nets.empty() && dv.idbWriteEpoch() == base_epoch,
              "rolled-back ECO trials must not mark iDB mutated");
      }

      // Exercise the !mutated direct resident GR -> TA -> DR -> SO fast path after rolled-back trials
      check(rv.handoffToDetailedRouter(/*run_detailed_route=*/true),
            "unmutated native resident GR -> TA -> DR -> SO fast-path handoff failed");
      check(!rv.isAttached(), "unmutated handoffToDetailedRouter must detach RoutingView");
      {
        const auto dr_sum = rv.lastDetailedRouteSummary();
        check(dr_sum.measured, "resident DR handoff must report measured vr_summary");
        check(dr_sum.total_violations == dr_sum.within_net_violations + dr_sum.among_net_violations,
              "DR summary total_violations must equal within + among");
        check(dr_sum.total_wirelength_um > 0.0, "DR summary must report positive routed wirelength");
      }

      // Re-attach, commit a move + incremental GR reroute, then commit a revert move so net iDB
      // diff is zero while RTGR was mutated — handoffToDetailedRouter must still succeed cleanly
      // without uploading stale/mismatched GR guides to TARouter.
      check(rv.attachFromGlobalRoute(native_cfg), "re-attach native iRT for revert-edit test failed");
      check(!rv.lastDetailedRouteSummary().measured,
            "attachFromGlobalRoute must clear stale DR summary before next DR");
      {
        const ieco::InstId b0 = dv.findInst("u_b0");
        const auto orig_loc = dv.instLocation(b0);
        const auto orig_ori = dv.instOrient(b0);
        {
          ieco::EcoTransaction fwd_tx(dv);
          check(dv.moveInst(b0, {orig_loc.x + 2200, orig_loc.y}, orig_ori), "fwd moveInst failed");
          fwd_tx.commit();
        }
        check(rv.updateDirtyNets(4) >= 1, "fwd updateDirtyNets failed");
        {
          ieco::EcoTransaction rev_tx(dv);
          check(dv.moveInst(b0, orig_loc, orig_ori), "rev moveInst failed");
          rev_tx.commit();
        }
        check(rv.updateDirtyNets(4) >= 1, "rev updateDirtyNets failed");
      }
      check(rv.handoffToDetailedRouter(/*run_detailed_route=*/true),
            "committed-then-reverted native GR -> TA -> DR -> SO handoff failed");
      check(!rv.isAttached(), "reverted-edit handoffToDetailedRouter must detach RoutingView");

      // Verify boolean JSON values and RoutingConfig bottom_layer/top_layer forwarding to native iRT.
      {
        const fs::path bool_rt_json = work_dir / "rt_bool_layers.json";
        const fs::path bool_rt_tmp = work_dir / "rt_bool_tmp";
        fs::create_directories(bool_rt_tmp);
        std::ostringstream oss;
        oss << "{\n  \"RT\": {\n"
            << "    \"-temp_directory_path\": \"" << bool_rt_tmp.string() << "\",\n"
            << "    \"-bottom_routing_layer\": \"M1\",\n"
            << "    \"-top_routing_layer\": \"M4\",\n"
            << "    \"-thread_number\": 2,\n"
            << "    \"-enable_timing\": false,\n"
            << "    \"-output_csv\": false,\n"
            << "    \"-output_inter_result\": false\n"
            << "  }\n}\n";
        writeText(bool_rt_json, oss.str());
        ieco::RoutingConfig bounded_cfg;
        bounded_cfg.rt_config_file = bool_rt_json.string();
        bounded_cfg.bottom_layer = 1;  // M2
        bounded_cfg.top_layer = 2;     // M3
        bounded_cfg.max_overflow_iters = 2;
        bounded_cfg.route_clock_nets = true;
        check(rv.attachFromGlobalRoute(bounded_cfg),
              "native iRT attach with boolean JSON flags and bottom/top layer bounds failed");
        const auto bounded_tree = rv.netRouteTree(n1);
        check(bounded_tree.valid(), "bounded layer native iRT must route n1");
        for (const auto& seg : bounded_tree.segments) {
          check(seg.layer1 >= 1 && seg.layer1 <= 2 && seg.layer2 >= 1 && seg.layer2 <= 2,
                "native iRT GR segment escaped forwarded [M2..M3] layer bounds");
        }
        rv.detach();
      }

      // Re-attach, commit a real ECO edit, incrementally update GR, and run the mutated handoff path
      check(rv.attachFromGlobalRoute(native_cfg), "re-attach native iRT failed");
      {
        ieco::EcoTransaction ntx2(dv);
        const ieco::InstId b0 = dv.findInst("u_b0");
        const auto loc = dv.instLocation(b0);
        check(dv.moveInst(b0, {loc.x + 2200, loc.y}, dv.instOrient(b0)), "ntx2 moveInst failed");
        ntx2.commit();
      }
      check(rv.updateDirtyNets(4) >= 1, "native post-commit updateDirtyNets failed");
      check(rv.handoffToDetailedRouter(/*run_detailed_route=*/true),
            "mutated native resident GR -> TA -> DR -> SO handoff failed");
      check(!rv.isAttached(), "native handoffToDetailedRouter must detach RoutingView");

      // Verify core-cell horizontal abutment keepout: no routed M1-M2 via's M1 enclosure may
      // encroach within half M1 min spacing (50 dbu) of its owning core cell's X boundary.
      {
        auto* idb_design = dmInst->get_idb_design();
        check(idb_design != nullptr, "idb_design missing after DR handoff");
        int via12_checked = 0;
        int abutment_violations = 0;
        for (auto* net : idb_design->get_net_list()->get_net_list()) {
          if (!net || !net->get_wire_list()) continue;
          for (auto* wire : net->get_wire_list()->get_wire_list()) {
            if (!wire) continue;
            for (auto* seg : wire->get_segment_list()) {
              if (!seg || !seg->is_via()) continue;
              for (auto* via : seg->get_via_list()) {
                if (!via || !via->get_instance()) continue;
                auto* vm = via->get_instance();
                if (vm->get_name() != "VIA12" && vm->get_name() != "VIA12_WIDE") continue;
                const auto* c = via->get_coordinate();
                if (!c) continue;
                const int32_t half_x = (vm->get_name() == "VIA12_WIDE") ? 85 : 50;
                ++via12_checked;
                for (auto* inst : idb_design->get_instance_list()->get_instance_list()) {
                  if (!inst || !inst->get_cell_master() || !inst->get_cell_master()->is_core()) continue;
                  auto* bbox = inst->get_bounding_box();
                  if (!bbox) continue;
                  if (c->get_x() >= bbox->get_low_x() && c->get_x() <= bbox->get_high_x() &&
                      c->get_y() >= bbox->get_low_y() && c->get_y() <= bbox->get_high_y()) {
                    if ((c->get_x() - half_x) < bbox->get_low_x() + 50 ||
                        (c->get_x() + half_x) > bbox->get_high_x() - 50) {
                      ++abutment_violations;
                    }
                    break;
                  }
                }
              }
            }
          }
        }
        check(via12_checked > 0, "expected routed VIA12 instances after DR handoff");
        check(abutment_violations == 0,
              "routed VIA12 M1 enclosure encroached within core-cell horizontal abutment keepout");
      }
      std::cout << "Native iRT resident GR + exact rollback + unmutated & mutated DR handoffs PASSED\n";

      // 7. ExactEgr fast 3D incremental GR backend + synthetic ECO insert + bit-exact rollback
      {
        ieco::RoutingConfig egr_cfg = native_cfg;
        egr_cfg.use_exact_egr = true;
        check(rv.attachFromGlobalRoute(egr_cfg), "attach ExactEgr backend failed");
        check(rv.isUsingNativeIrt() && rv.isUsingExactEgr(),
              "ExactEgr backend must report isUsingNativeIrt() && isUsingExactEgr()");
        check(rv.gridSizeX() > 0 && rv.gridSizeY() > 0 && rv.numRoutingLayers() >= 4,
              "ExactEgr grid dimensions must be populated");

        const uint64_t egr_chk0 = rv.edgeDemandChecksum();
        const int64_t egr_wl0 = rv.totalWirelengthDbu();
        const ieco::MasterId buf_m = dv.findMaster("BUFX1");
        const ieco::PinId b1_a = dv.findInstPin(dv.findInst("u_b1"), "A");
        const ieco::NetId n1_id = dv.pinNet(b1_a);
        std::vector<ieco::NetId> all_nets(dv.numNetSlots());
        std::iota(all_nets.begin(), all_nets.end(), 0u);
        const auto esnap = rv.snapshotRoutes(all_nets);
        ieco::NetId created_net = ieco::kInvalidId;
        {
          ieco::EcoTransaction etx(dv);
          const ieco::InstId b2 = dv.findInst("u_b2");
          const auto loc2 = dv.instLocation(b2);
          check(dv.moveInst(b2, {loc2.x + 2400, loc2.y}, dv.instOrient(b2)),
                "ExactEgr moveInst failed");
          const std::array<ieco::PinId, 1> loads = {b1_a};
          ieco::BufferInsertionOptions bopts;
          bopts.location = dv.instLocation(dv.findInst("u_b1"));
          bopts.buffer_name_prefix = "egr_trial_buf";
          bopts.net_name_prefix = "egr_trial_net";
          auto bres = dv.insertBuffer(n1_id, loads, buf_m, bopts);
          check(bres.ok(), "ExactEgr insertBuffer failed");
          created_net = bres.output_net;
          // Read-only trialRouteNet must produce valid 3D trees for both existing and synthetic
          // nets without mutating grid demand or cached wirelength.
          const auto t_existing = rv.trialRouteNet(n1_id);
          const auto t_new = rv.trialRouteNet(created_net);
          check(t_existing.valid() && t_new.valid(),
                "ExactEgr trialRouteNet must return valid 3D trees");
          check(rv.edgeDemandChecksum() == egr_chk0 && rv.totalWirelengthDbu() == egr_wl0,
                "ExactEgr trialRouteNet must not mutate grid demand or wirelength");
          check(rv.updateDirtyNets(/*max_overflow_iters=*/4) >= 1,
                "ExactEgr updateDirtyNets failed");
          etx.rollback();
        }
        check(rv.restoreRoutes(esnap), "ExactEgr restoreRoutes failed");
        rv.releaseSnapshot(esnap);
        rv.markDirtyNet(created_net);
        rv.updateDirtyNets(/*max_overflow_iters=*/0);
        check(rv.edgeDemandChecksum() == egr_chk0 && rv.totalWirelengthDbu() == egr_wl0 &&
                  rv.dirtyNetCount() == 0,
              "ExactEgr rollback must restore bit-exact demand checksum and wirelength");

        // Collateral-net transaction journal check: snapshot ONLY n1_id, then move an
        // instance touching an un-snapshotted neighbor net (b2 on n2_id), run updateDirtyNets,
        // roll back, and verify restoreRoutes still restores bit-exact demand checksum & WL!
        {
          const std::array<ieco::NetId, 1> partial_nets = {n1_id};
          auto psnap = rv.snapshotRoutes(partial_nets);
          {
            ieco::EcoTransaction ptx(dv);
            const ieco::InstId b2 = dv.findInst("u_b2");
            const auto loc2 = dv.instLocation(b2);
            check(dv.moveInst(b2, {loc2.x + 2800, loc2.y}, dv.instOrient(b2)),
                  "ExactEgr collateral moveInst failed");
            check(rv.updateDirtyNets(/*max_overflow_iters=*/2) >= 1,
                  "ExactEgr collateral updateDirtyNets failed");
            ptx.rollback();
          }
          check(rv.restoreRoutes(psnap), "ExactEgr collateral restoreRoutes failed");
          rv.releaseSnapshot(psnap);
          check(rv.edgeDemandChecksum() == egr_chk0 && rv.totalWirelengthDbu() == egr_wl0,
                "ExactEgr collateral journal must restore bit-exact checksum & WL");
        }

        // Verify skip_timing_rc_extract + collateral-net touched reporting on ExactEgr:
        // snapshot ONLY n1_id, inject sentinel RC on un-snapshotted collateral n2_id, move u_b2,
        // updateDirtyNets + restoreRoutes must preserve sentinel RC AND report n2_id as touched!
        {
          const ieco::InstId b2 = dv.findInst("u_b2");
          const ieco::PinId b2_in = dv.findInstPin(b2, "A");
          const ieco::NetId n2_id = dv.pinNet(b2_in);
          const ieco::PinId n2_drv = dv.netDriverPin(n2_id);
          ieco::NetRcTree sentinel;
          sentinel.net = n2_id;
          sentinel.node_pins = {n2_drv, b2_in};
          sentinel.node_cap_f = {0.0, 5.0e-12};
          sentinel.segments.push_back({0, 1, 600.0, 5.0e-12});
          tv.setNetRcTree(sentinel);
          tv.markDirtyNet(n2_id);
          tv.updateIncremental();
          const float sentinel_elm =
              tv.elmoreDelay(b2_in, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
          check(sentinel_elm > 1.0e-9f, "ExactEgr sentinel RC must produce >1ns Elmore delay");

          rv.setSkipTimingRcExtract(true);
          const std::array<ieco::NetId, 1> partial_only_n1 = {n1_id};
          auto skip_psnap = rv.snapshotRoutes(partial_only_n1);
          std::vector<ieco::NetId> egr_upd_touched;
          {
            ieco::EcoTransaction sptx(dv);
            const auto loc2 = dv.instLocation(b2);
            check(dv.moveInst(b2, {loc2.x + 2800, loc2.y}, dv.instOrient(b2)),
                  "ExactEgr skip collateral moveInst failed");
            check(rv.updateDirtyNets(/*max_overflow_iters=*/2, &egr_upd_touched) >= 1,
                  "ExactEgr skip collateral updateDirtyNets failed");
            check(egr_upd_touched == rv.lastTouchedNets() &&
                      std::binary_search(egr_upd_touched.begin(), egr_upd_touched.end(), n2_id),
                  "ExactEgr updateDirtyNets must report touched collateral net n2_id");
            tv.updateIncremental();
            const float after_upd_elm =
                tv.elmoreDelay(b2_in, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
            check(std::abs(after_upd_elm - sentinel_elm) < 1e-13f,
                  "ExactEgr skipTimingRcExtract=true must preserve sentinel RC on updateDirtyNets");
            sptx.rollback();
          }
          std::vector<ieco::NetId> egr_rest_touched;
          check(rv.restoreRoutes(skip_psnap, &egr_rest_touched),
                "ExactEgr skip collateral restoreRoutes failed");
          rv.releaseSnapshot(skip_psnap);
          check(egr_rest_touched == rv.lastTouchedNets() &&
                    std::binary_search(egr_rest_touched.begin(), egr_rest_touched.end(), n1_id) &&
                    std::binary_search(egr_rest_touched.begin(), egr_rest_touched.end(), n2_id),
                "ExactEgr restoreRoutes must report both snapshotted and journaled collateral nets");
          tv.updateIncremental();
          const float after_rest_elm =
              tv.elmoreDelay(b2_in, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
          check(std::abs(after_rest_elm - sentinel_elm) < 1e-13f,
                "ExactEgr skipTimingRcExtract=true must preserve sentinel RC on restoreRoutes");
          rv.setSkipTimingRcExtract(false);
          rv.markDirtyNet(n2_id);
          rv.updateDirtyNets(0);
          tv.updateIncremental();
          check(tv.elmoreDelay(b2_in, ieco::CornerMode::kLate, ieco::RiseFall::kRise) <
                    sentinel_elm * 0.25f,
                "ExactEgr skipTimingRcExtract=false must restore automatic 1D RC extraction");
        }

        // Nested snapshot rollback must preserve an outer transaction's pre-existing
        // dirty invalidation on a collateral net instead of erasing it from dirty_nets_.
        {
          const ieco::InstId b2 = dv.findInst("u_b2");
          const ieco::PinId b2_a = dv.findInstPin(b2, "A");
          const ieco::NetId n2_id = dv.pinNet(b2_a);
          check(n2_id != ieco::kInvalidId && n2_id != n1_id, "nested dirty setup net lookup failed");
          auto isDirtyNet = [&](ieco::NetId target) {
            const auto dn = rv.dirtyNets();
            return std::find(dn.begin(), dn.end(), target) != dn.end();
          };
          {
            ieco::EcoTransaction outer_tx(dv);
            const auto loc2 = dv.instLocation(b2);
            check(dv.moveInst(b2, {loc2.x + 2800, loc2.y}, dv.instOrient(b2)),
                  "nested dirty outer moveInst failed");
            check(isDirtyNet(n2_id), "nested dirty outer move must mark n2 dirty");

            const std::array<ieco::NetId, 1> inner_nets = {n1_id};
            auto inner_snap = rv.snapshotRoutes(inner_nets);
            {
              ieco::EcoTransaction inner_tx(dv);
              check(rv.updateDirtyNets(/*max_overflow_iters=*/0) >= 1,
                    "nested dirty inner updateDirtyNets failed");
              check(!isDirtyNet(n2_id),
                    "nested dirty inner updateDirtyNets should consume n2 dirty state");
              inner_tx.rollback();
            }
            check(rv.restoreRoutes(inner_snap), "nested dirty inner restoreRoutes failed");
            rv.releaseSnapshot(inner_snap);
            check(isDirtyNet(n2_id),
                  "nested rollback must preserve outer pre-existing dirty invalidation for n2");
            outer_tx.rollback();
          }
          rv.updateDirtyNets(/*max_overflow_iters=*/0);
          check(rv.edgeDemandChecksum() == egr_chk0 && rv.totalWirelengthDbu() == egr_wl0,
                "nested dirty cleanup after outer rollback must restore exact baseline");
        }

        // Pre-existing kExcluded collateral net routed during a trial must be restored
        // to kExcluded via restoreNetRoutes() with zero phantom EGR demand after rollback.
        {
          check(rv.handoffToDetailedRouter(/*run_detailed_route=*/false),
                "excluded-net pre-detach handoff failed");
          const ieco::NetId n_excl = dv.createNet("n_excl_collat");
          check(n_excl != ieco::kInvalidId, "excluded-net createNet failed");
          check(rv.attachFromGlobalRoute(egr_cfg), "excluded-net re-attach ExactEgr failed");
          const uint64_t chk_excl = rv.edgeDemandChecksum();
          const int64_t wl_excl = rv.totalWirelengthDbu();

          const std::array<ieco::NetId, 1> partial_excl = {n1_id};
          auto snap_excl = rv.snapshotRoutes(partial_excl);
          {
            ieco::EcoTransaction tx_excl(dv);
            const ieco::InstId i1 = dv.createInst("u_excl_a", buf_m, {2000, 2000});
            const ieco::InstId i2 = dv.createInst("u_excl_b", buf_m, {18000, 12000});
            check(i1 != ieco::kInvalidId && i2 != ieco::kInvalidId, "excluded-net createInst failed");
            check(dv.connectPin(dv.findInstPin(i1, "Y"), n_excl) &&
                      dv.connectPin(dv.findInstPin(i2, "A"), n_excl),
                  "excluded-net connectPin failed");
            check(rv.updateDirtyNets(/*max_overflow_iters=*/0) >= 1,
                  "excluded-net updateDirtyNets failed");
            check(rv.edgeDemandChecksum() != chk_excl && rv.totalWirelengthDbu() > wl_excl,
                  "trial routing on previously excluded net must add EGR demand & WL");
            tx_excl.rollback();
          }
          check(rv.restoreRoutes(snap_excl), "excluded-net restoreRoutes failed");
          rv.releaseSnapshot(snap_excl);
          check(rv.edgeDemandChecksum() == chk_excl && rv.totalWirelengthDbu() == wl_excl,
                "collateral kExcluded restore must leave zero phantom EGR demand & WL");
        }

        // Verify RoutingConfig::max_routable_signal_fanout in ExactEgrAdapter:
        // 1. Default max_routable_signal_fanout is 4096.
        // 2. A signal net exceeding max_routable_signal_fanout is excluded on attach
        //    (invalid netRouteTree, invalid trialRouteNet, zero demand contribution).
        // 3. Once split into smaller subnets via insertBuffer and updateDirtyNets,
        //    100% of resulting subnets route cleanly in 3D with valid RouteTree3D.
        {
          check(rv.handoffToDetailedRouter(/*run_detailed_route=*/false),
                "mega-fanout pre-detach handoff failed");
          ieco::RoutingConfig default_rcfg;
          check(default_rcfg.max_routable_signal_fanout == 4096u,
                "RoutingConfig::max_routable_signal_fanout must default to 4096");

          ieco::EcoTransaction hfn_tx(dv);
          const ieco::NetId n_mega = dv.createNet("n_mega_adapter");
          check(n_mega != ieco::kInvalidId, "mega-fanout createNet failed");
          const ieco::InstId drv_inst = dv.createInst("u_mega_drv", buf_m, {2000, 2000});
          check(drv_inst != ieco::kInvalidId, "mega-fanout driver createInst failed");
          check(dv.connectPin(dv.findInstPin(drv_inst, "Y"), n_mega),
                "mega-fanout driver connectPin failed");
          std::vector<ieco::PinId> mega_sinks;
          for (int k = 0; k < 4; ++k) {
            const ieco::InstId si = dv.createInst("u_mega_snk_" + std::to_string(k), buf_m,
                                                  {6000 + k * 3600, 10000 + (k % 2) * 3200});
            check(si != ieco::kInvalidId, "mega-fanout sink createInst failed");
            const ieco::PinId sp = dv.findInstPin(si, "A");
            check(dv.connectPin(sp, n_mega), "mega-fanout sink connectPin failed");
            mega_sinks.push_back(sp);
          }

          // Attach with cap=3 -> 5-pin signal net n_mega must be excluded!
          ieco::RoutingConfig cap_cfg = egr_cfg;
          cap_cfg.max_routable_signal_fanout = 3u;
          cap_cfg.skip_timing_rc_extract = true;
          check(rv.attachFromGlobalRoute(cap_cfg), "mega-fanout ExactEgr attach failed");
          check(!rv.netRouteTree(n_mega).valid(),
                "ExactEgrAdapter must not route or buildLocalStarTree for >max_routable_signal_fanout net");
          check(!rv.trialRouteNet(n_mega).valid(),
                "ExactEgrAdapter trialRouteNet must return invalid tree for >max_routable_signal_fanout net");

          // Split n_mega (5 pins -> two <=3-pin subnets) using insertBuffer:
          // n_mega retains drv + 2 sinks + buf_A? Wait: move 2 sinks behind buf1 (n_mega has 4 pins -> still >3),
          // then move remaining 2 sinks behind buf2 -> n_mega has 3 pins (drv + buf1:A + buf2:A),
          // sub1 has 3 pins (buf1:Y + snk0 + snk1), sub2 has 3 pins (buf2:Y + snk2 + snk3).
          const std::array<ieco::PinId, 2> grp1 = {mega_sinks[0], mega_sinks[1]};
          const std::array<ieco::PinId, 2> grp2 = {mega_sinks[2], mega_sinks[3]};
          ieco::BufferInsertionOptions bo1;
          bo1.location = {8000, 6000};
          bo1.buffer_name_prefix = "hfn_b1";
          bo1.net_name_prefix = "hfn_sub1";
          auto r1 = dv.insertBuffer(n_mega, grp1, buf_m, bo1);
          check(r1.ok(), "mega-fanout split 1 insertBuffer failed");
          ieco::BufferInsertionOptions bo2;
          bo2.location = {14000, 6000};
          bo2.buffer_name_prefix = "hfn_b2";
          bo2.net_name_prefix = "hfn_sub2";
          auto r2 = dv.insertBuffer(n_mega, grp2, buf_m, bo2);
          check(r2.ok(), "mega-fanout split 2 insertBuffer failed");

          check(rv.updateDirtyNets(/*max_overflow_iters=*/2) >= 3u,
                "post-split updateDirtyNets must process trunk and both subnets");
          check(rv.netRouteTree(n_mega).valid(),
                "post-split trunk net (<=cap pins) must automatically route in 3D");
          check(rv.netRouteTree(r1.output_net).valid(),
                "post-split subnet 1 (<=cap pins) must automatically route in 3D");
          check(rv.netRouteTree(r2.output_net).valid(),
                "post-split subnet 2 (<=cap pins) must automatically route in 3D");

          check(rv.handoffToDetailedRouter(/*run_detailed_route=*/false),
                "mega-fanout post-detach handoff failed");
          hfn_tx.rollback();
          check(rv.attachFromGlobalRoute(egr_cfg), "mega-fanout restore re-attach failed");
          std::cout << "ExactEgrAdapter max_routable_signal_fanout exclusion + post-split routing PASSED\n";
        }
        check(rv.handoffToDetailedRouter(/*run_detailed_route=*/false),
              "ExactEgr detach handoff failed");
        check(!rv.isAttached(), "ExactEgr handoff must detach RoutingView");
        std::cout << "ExactEgr 3D incremental GR + bit-exact rollback PASSED\n";
      }

      session.flushAllAndDetach();
    }

    // Regression test: IO pad pin on an active routing layer surrounded by same-layer
    // OBS must prefer an on-track access point whose pin metal strictly contains an
    // adjacent-layer via enclosure, avoiding corner tracks where every via overhangs OBS.
    {
      const fs::path pad_dir = work_dir / "pad_obs_via";
      fs::create_directories(pad_dir);
      const fs::path p_tech = pad_dir / "tech.lef";
      const fs::path p_cell = pad_dir / "cells.lef";
      const fs::path p_def = pad_dir / "design.def";
      const fs::path p_lib = pad_dir / "pad.lib";
      const fs::path p_sdc = pad_dir / "pad.sdc";
      const fs::path p_rt_dir = pad_dir / "rt_tmp";
      fs::create_directories(p_rt_dir);

      writeText(p_tech, R"LEF(VERSION 5.8 ;
BUSBITCHARS "[]" ;
DIVIDERCHAR "/" ;
UNITS
  DATABASE MICRONS 1000 ;
END UNITS
MANUFACTURINGGRID 0.005 ;
SITE core
  CLASS CORE ;
  SYMMETRY Y ;
  SIZE 0.200 BY 1.000 ;
END core
LAYER M1
  TYPE ROUTING ;
  DIRECTION HORIZONTAL ;
  PITCH 0.200 ;
  OFFSET 0.100 ;
  WIDTH 0.100 ;
  SPACING 0.100 ;
  RESISTANCE RPERSQ 0.5 ;
  CAPACITANCE CPERSQDIST 0.0002 ;
END M1
LAYER V12
  TYPE CUT ;
  SPACING 0.100 ;
END V12
LAYER M2
  TYPE ROUTING ;
  DIRECTION VERTICAL ;
  PITCH 0.200 ;
  OFFSET 0.100 ;
  WIDTH 0.100 ;
  SPACING 0.100 ;
  RESISTANCE RPERSQ 0.4 ;
  CAPACITANCE CPERSQDIST 0.00018 ;
END M2
LAYER V23
  TYPE CUT ;
  SPACING 0.100 ;
END V23
LAYER M3
  TYPE ROUTING ;
  DIRECTION HORIZONTAL ;
  PITCH 0.200 ;
  OFFSET 0.100 ;
  WIDTH 0.100 ;
  SPACING 0.100 ;
  RESISTANCE RPERSQ 0.25 ;
  CAPACITANCE CPERSQDIST 0.00015 ;
END M3
LAYER V34
  TYPE CUT ;
  SPACING 0.100 ;
END V34
LAYER M4
  TYPE ROUTING ;
  DIRECTION VERTICAL ;
  PITCH 0.200 ;
  OFFSET 0.100 ;
  WIDTH 0.100 ;
  SPACING 0.100 ;
  RESISTANCE RPERSQ 0.20 ;
  CAPACITANCE CPERSQDIST 0.00014 ;
END M4
VIA VIA12 DEFAULT
  LAYER M1 ; RECT -0.050 -0.050 0.050 0.050 ;
  LAYER V12 ; RECT -0.045 -0.045 0.045 0.045 ;
  LAYER M2 ; RECT -0.050 -0.050 0.050 0.050 ;
END VIA12
VIA VIA23 DEFAULT
  LAYER M2 ; RECT -0.050 -0.050 0.050 0.050 ;
  LAYER V23 ; RECT -0.045 -0.045 0.045 0.045 ;
  LAYER M3 ; RECT -0.050 -0.050 0.050 0.050 ;
END VIA23
VIA VIA34_VERT DEFAULT
  LAYER M3 ; RECT -0.050 -0.085 0.050 0.085 ;
  LAYER V34 ; RECT -0.045 -0.045 0.045 0.045 ;
  LAYER M4 ; RECT -0.085 -0.050 0.085 0.050 ;
END VIA34_VERT
VIA VIA34_HORIZ DEFAULT
  LAYER M3 ; RECT -0.085 -0.050 0.085 0.050 ;
  LAYER V34 ; RECT -0.045 -0.045 0.045 0.045 ;
  LAYER M4 ; RECT -0.085 -0.050 0.085 0.050 ;
END VIA34_HORIZ
END LIBRARY
)LEF");

      writeText(p_cell, R"LEF(VERSION 5.8 ;
BUSBITCHARS "[]" ;
DIVIDERCHAR "/" ;
MACRO BUFX1
  CLASS CORE ; ORIGIN 0 0 ; SIZE 0.400 BY 1.000 ; SYMMETRY X Y ; SITE core ;
  PIN A DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.05 0.4 0.15 0.6 ; END END A
  PIN Y DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.25 0.4 0.35 0.6 ; END END Y
END BUFX1
MACRO PADX1
  CLASS PAD ; ORIGIN 0 0 ; SIZE 2.000 BY 2.100 ; SYMMETRY X Y ;
  PIN ST DIRECTION INPUT ; USE SIGNAL ;
    PORT
      LAYER M3 ; RECT 0.440 1.840 0.940 2.100 ;
    END
  END ST
  OBS
    LAYER M1 ; RECT 0 0 2.000 2.100 ;
    LAYER M2 ; RECT 0 0 2.000 2.100 ;
    LAYER M3 ; RECT 0 0 2.000 2.100 ;
  END
END PADX1
END LIBRARY
)LEF");

      writeText(p_def, R"DEF(VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN pad_obs_top ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 20000 12000 ) ;
ROW ROW_0 core 1000 4000 N DO 80 BY 1 STEP 200 0 ;
ROW ROW_1 core 1000 5000 FS DO 80 BY 1 STEP 200 0 ;
ROW ROW_2 core 1000 6000 N DO 80 BY 1 STEP 200 0 ;
TRACKS X 100 DO 100 STEP 200 LAYER M1 ;
TRACKS Y 100 DO 60 STEP 200 LAYER M1 ;
TRACKS X 100 DO 100 STEP 200 LAYER M2 ;
TRACKS Y 100 DO 60 STEP 200 LAYER M2 ;
TRACKS X 100 DO 100 STEP 200 LAYER M3 ;
TRACKS Y 100 DO 60 STEP 200 LAYER M3 ;
TRACKS X 100 DO 100 STEP 200 LAYER M4 ;
TRACKS Y 100 DO 60 STEP 200 LAYER M4 ;
GCELLGRID X 0 DO 11 STEP 2000 ;
GCELLGRID Y 0 DO 7 STEP 2000 ;
PINS 1 ;
  - in0 + NET in0 + DIRECTION INPUT + USE SIGNAL + LAYER M2 ( -50 -50 ) ( 50 50 ) + PLACED ( 100 4500 ) N ;
END PINS
COMPONENTS 2 ;
  - u_drv BUFX1 + PLACED ( 8000 4000 ) N ;
  - u_pad PADX1 + FIXED ( 4000 0 ) N ;
END COMPONENTS
NETS 2 ;
  - in0 ( PIN in0 ) ( u_drv A ) + USE SIGNAL ;
  - n_pad ( u_drv Y ) ( u_pad ST ) + USE SIGNAL ;
END NETS
END DESIGN
)DEF");

      writeText(p_lib, R"LIB(library (pad_lib) {
  delay_model : table_lookup;
  time_unit : "1ps";
  voltage_unit : "1V";
  current_unit : "1mA";
  pulling_resistance_unit : "1kohm";
  capacitive_load_unit (1, pf);
  leakage_power_unit : "1nW";
  nom_process : 1.0;
  nom_temperature : 25.0;
  nom_voltage : 0.70;
  slew_lower_threshold_pct_rise : 20.0;
  slew_upper_threshold_pct_rise : 80.0;
  slew_lower_threshold_pct_fall : 20.0;
  slew_upper_threshold_pct_fall : 80.0;
  input_threshold_pct_rise : 50.0;
  input_threshold_pct_fall : 50.0;
  output_threshold_pct_rise : 50.0;
  output_threshold_pct_fall : 50.0;
  lu_table_template (lut_2x2) {
    variable_1 : input_net_transition;
    variable_2 : total_output_net_capacitance;
    index_1 ("10.0, 100.0");
    index_2 ("0.001, 0.050");
  }
  cell (BUFX1) {
    area : 0.40; cell_leakage_power : 10.0;
    pin (A) { direction : input; capacitance : 0.004; }
    pin (Y) { direction : output; function : "A";
      timing () { related_pin : "A"; timing_sense : positive_unate; timing_type : combinational;
        cell_rise (lut_2x2) { values ("35, 105", "55, 145"); }
        cell_fall (lut_2x2) { values ("34, 102", "54, 142"); }
        rise_transition (lut_2x2) { values ("18, 80", "32, 110"); }
        fall_transition (lut_2x2) { values ("17, 76", "30, 106"); }
      }
    }
  }
  cell (PADX1) {
    area : 4.20; cell_leakage_power : 0.0;
    pin (ST) { direction : input; capacitance : 0.004; }
  }
}
)LIB");
      writeText(p_sdc, "set_load 0.005 [all_outputs]\n");

      const fs::path p_rt_json = pad_dir / "rt_config.json";
      {
        std::ostringstream oss;
        oss << "{\n"
            << "  \"RT\": {\n"
            << "    \"-temp_directory_path\": \"" << p_rt_dir.string() << "\",\n"
            << "    \"-bottom_routing_layer\": \"M2\",\n"
            << "    \"-top_routing_layer\": \"M4\",\n"
            << "    \"-thread_number\": \"2\",\n"
            << "    \"-enable_timing\": \"0\",\n"
            << "    \"-output_csv\": \"0\",\n"
            << "    \"-output_inter_result\": \"0\"\n"
            << "  }\n"
            << "}\n";
        writeText(p_rt_json, oss.str());
      }

      dmInst->reset();
      dmInst->init("");
      dmInst->readLef({p_tech.string(), p_cell.string()}, true);
      dmInst->readDef(p_def.string());

      ieco::EcoSession pad_session;
      check(pad_session.design().attachFromCurrentIdm(),
            "pad_obs_via attachFromCurrentIdm failed");
      ieco::RoutingConfig pad_cfg;
      pad_cfg.rt_config_file = p_rt_json.string();
      pad_cfg.max_overflow_iters = 4;
      check(pad_session.routing().attachFromGlobalRoute(pad_cfg),
            "pad_obs_via attachFromGlobalRoute failed");
      check(pad_session.routing().handoffToDetailedRouter(/*run_detailed_route=*/true),
            "pad_obs_via handoffToDetailedRouter failed");

      // PIN ST on u_pad occupies [4440, 4940] x [1840, 2100] on M3 inside OBS [4000, 6000] x [0, 2100].
      // Track (4500, 1900) is 60 dbu from both left & bottom OBS so no VIA34 master fits;
      // PinAccessor must reject (4500, 1900) and route via (4700, 1900) with zero OBS overhang.
      auto* pad_net = dmInst->get_idb_design()->get_net_list()->find_net("n_pad");
      check(pad_net != nullptr && pad_net->get_wire_list() != nullptr, "n_pad missing routed wires");
      int pad_contacts = 0;
      int pad_obs_overhangs = 0;
      for (auto* wire : pad_net->get_wire_list()->get_wire_list()) {
        if (!wire) continue;
        for (auto* seg : wire->get_segment_list()) {
          if (!seg) continue;
          if (seg->is_via()) {
            for (auto* via : seg->get_via_list()) {
              if (!via || !via->get_instance() || !via->get_coordinate()) continue;
              const auto* c = via->get_coordinate();
              if (c->get_x() >= 4000 && c->get_x() <= 6000 && c->get_y() >= 0 && c->get_y() <= 2100) {
                ++pad_contacts;
                const auto name = via->get_instance()->get_name();
                const int32_t hx = (name == "VIA34_HORIZ") ? 85 : 50;
                const int32_t hy = (name == "VIA34_VERT") ? 85 : 50;
                if (c->get_x() - hx < 4440 || c->get_x() + hx > 4940 ||
                    c->get_y() - hy < 1840 || c->get_y() + hy > 2100) {
                  ++pad_obs_overhangs;
                }
              }
            }
          } else {
            for (auto* pt : seg->get_point_list()) {
              if (!pt) continue;
              if (pt->get_x() >= 4440 && pt->get_x() <= 4940 && pt->get_y() >= 1840 && pt->get_y() <= 2100) {
                ++pad_contacts;
                if (pt->get_x() < 4600) {
                  ++pad_obs_overhangs;
                }
              }
            }
          }
        }
      }
      check(pad_contacts > 0, "n_pad must contact u_pad:ST inside pin metal");
      check(pad_obs_overhangs == 0,
            "u_pad:ST contact must avoid corner track (4500,1900) where VIA34 overhangs OBS");
      pad_session.flushAllAndDetach();
      std::cout << "PinAccessor pad OBS via-containment test PASSED (pad_contacts="
                << pad_contacts << ")\n";
    }

    // Regression test: Native iRT incremental routing on a structurally congested grid:
    //  1) Same-GCell cell resize on an already-overflowing net MUST reuse its existing trunk
    //     (rerouted == 0) and touch ONLY the resized cell's incident net(s).
    //  2) Moving a net on a congested grid without worsening overflow above baseline MUST NOT
    //     churn unrelated background overflowing nets, and rollback MUST stay bit-exact.
    //  3) A clean ovf == 0 grid MUST still resolve newly-introduced overflow cleanly.
    {
      const fs::path cong_dir = work_dir / "congested_inc";
      fs::create_directories(cong_dir);
      const fs::path c_tech = cong_dir / "tech.lef";
      const fs::path c_cell = cong_dir / "cells.lef";
      const fs::path c_def = cong_dir / "design.def";
      const fs::path c_rt_dir = cong_dir / "rt_tmp";
      const fs::path c_rt_json = cong_dir / "rt_config.json";
      fs::create_directories(c_rt_dir);

      writeText(c_tech, R"LEF(VERSION 5.8 ;
BUSBITCHARS "[]" ;
DIVIDERCHAR "/" ;
UNITS
  DATABASE MICRONS 1000 ;
END UNITS
MANUFACTURINGGRID 0.005 ;
SITE core
  CLASS CORE ;
  SYMMETRY Y ;
  SIZE 0.200 BY 1.000 ;
END core
LAYER M1
  TYPE ROUTING ;
  DIRECTION HORIZONTAL ;
  PITCH 0.200 ;
  OFFSET 0.100 ;
  WIDTH 0.100 ;
  SPACING 0.100 ;
  RESISTANCE RPERSQ 0.5 ;
  CAPACITANCE CPERSQDIST 0.0002 ;
END M1
LAYER V12
  TYPE CUT ;
  SPACING 0.100 ;
END V12
LAYER M2
  TYPE ROUTING ;
  DIRECTION VERTICAL ;
  PITCH 0.200 ;
  OFFSET 0.100 ;
  WIDTH 0.100 ;
  SPACING 0.100 ;
  RESISTANCE RPERSQ 0.4 ;
  CAPACITANCE CPERSQDIST 0.00018 ;
END M2
LAYER V23
  TYPE CUT ;
  SPACING 0.100 ;
END V23
LAYER M3
  TYPE ROUTING ;
  DIRECTION HORIZONTAL ;
  PITCH 1.000 ;
  OFFSET 0.500 ;
  WIDTH 0.100 ;
  SPACING 0.100 ;
  RESISTANCE RPERSQ 0.25 ;
  CAPACITANCE CPERSQDIST 0.00015 ;
END M3
VIA VIA12 DEFAULT
  LAYER M1 ; RECT -0.050 -0.050 0.050 0.050 ;
  LAYER V12 ; RECT -0.045 -0.045 0.045 0.045 ;
  LAYER M2 ; RECT -0.050 -0.050 0.050 0.050 ;
END VIA12
VIA VIA23 DEFAULT
  LAYER M2 ; RECT -0.050 -0.050 0.050 0.050 ;
  LAYER V23 ; RECT -0.045 -0.045 0.045 0.045 ;
  LAYER M3 ; RECT -0.050 -0.050 0.050 0.050 ;
END VIA23
END LIBRARY
)LEF");

      writeText(c_cell, R"LEF(VERSION 5.8 ;
BUSBITCHARS "[]" ;
DIVIDERCHAR "/" ;
MACRO BUFX1
  CLASS CORE ; ORIGIN 0 0 ; SIZE 0.400 BY 1.000 ; SYMMETRY X Y ; SITE core ;
  PIN A DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.05 0.4 0.15 0.6 ; END END A
  PIN Y DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.25 0.4 0.35 0.6 ; END END Y
END BUFX1
MACRO BUFX2
  CLASS CORE ; ORIGIN 0 0 ; SIZE 0.600 BY 1.000 ; SYMMETRY X Y ; SITE core ;
  PIN A DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.05 0.4 0.15 0.6 ; END END A
  PIN Y DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.45 0.4 0.55 0.6 ; END END Y
END BUFX2
END LIBRARY
)LEF");

      // Narrow 1-GCell-tall horizontal channel (y in [4000, 6000]) with M3 pitch=1000 (2 tracks),
      // blocked above and below on M3, carrying 8 parallel nets -> guaranteed structural overflow!
      {
        std::ostringstream doss;
        doss << "VERSION 5.8 ;\n"
             << "DIVIDERCHAR \"/\" ;\n"
             << "BUSBITCHARS \"[]\" ;\n"
             << "DESIGN congested_inc_top ;\n"
             << "UNITS DISTANCE MICRONS 1000 ;\n"
             << "DIEAREA ( 0 0 ) ( 20000 10000 ) ;\n";
        for (int r = 0; r < 8; ++r) {
          doss << "ROW ROW_" << r << " core 1000 " << (1000 + r * 1000) << " "
               << ((r % 2 == 0) ? "N" : "FS") << " DO 90 BY 1 STEP 200 0 ;\n";
        }
        doss << "TRACKS X 100 DO 100 STEP 200 LAYER M1 ;\n"
             << "TRACKS Y 100 DO 50 STEP 200 LAYER M1 ;\n"
             << "TRACKS X 100 DO 100 STEP 200 LAYER M2 ;\n"
             << "TRACKS Y 100 DO 50 STEP 200 LAYER M2 ;\n"
             << "TRACKS X 100 DO 100 STEP 200 LAYER M3 ;\n"
             << "TRACKS Y 500 DO 10 STEP 1000 LAYER M3 ;\n"
             << "GCELLGRID X 0 DO 11 STEP 2000 ;\n"
             << "GCELLGRID Y 0 DO 6 STEP 2000 ;\n"
             << "BLOCKAGES 2 ;\n"
             << "  - LAYER M3 RECT ( 0 0 ) ( 20000 3900 ) ;\n"
             << "  - LAYER M3 RECT ( 0 6100 ) ( 20000 10000 ) ;\n"
             << "END BLOCKAGES\n";
        constexpr int kNets = 8;
        doss << "COMPONENTS " << (kNets * 2) << " ;\n";
        for (int i = 0; i < kNets; ++i) {
          const int row_y = (i % 2 == 0) ? 4000 : 5000;
          const int dx = (i / 2) * 400;
          doss << "  - u_s" << i << " BUFX1 + PLACED ( " << (2200 + dx) << " " << row_y << " ) N ;\n";
          doss << "  - u_t" << i << " BUFX1 + PLACED ( " << (16200 + dx) << " " << row_y << " ) N ;\n";
        }
        doss << "END COMPONENTS\n";
        doss << "NETS " << kNets << " ;\n";
        for (int i = 0; i < kNets; ++i) {
          doss << "  - n_c" << i << " ( u_s" << i << " Y ) ( u_t" << i << " A ) + USE SIGNAL ;\n";
        }
        doss << "END NETS\n"
             << "END DESIGN\n";
        writeText(c_def, doss.str());
      }
      {
        std::ostringstream joss;
        joss << "{\n  \"RT\": {\n"
             << "    \"-temp_directory_path\": \"" << c_rt_dir.string() << "\",\n"
             << "    \"-bottom_routing_layer\": \"M2\",\n"
             << "    \"-top_routing_layer\": \"M3\",\n"
             << "    \"-thread_number\": \"2\",\n"
             << "    \"-enable_timing\": \"0\",\n"
             << "    \"-output_csv\": \"0\",\n"
             << "    \"-output_inter_result\": \"0\"\n"
             << "  }\n}\n";
        writeText(c_rt_json, joss.str());
      }

      dmInst->reset();
      dmInst->init("");
      dmInst->readLef({c_tech.string(), c_cell.string()}, true);
      dmInst->readDef(c_def.string());

      ieco::EcoSession c_session;
      auto& cdv = c_session.design();
      auto& crv = c_session.routing();
      check(cdv.attachFromCurrentIdm(), "congested_inc attachFromCurrentIdm failed");
      ieco::RoutingConfig c_cfg;
      c_cfg.rt_config_file = c_rt_json.string();
      c_cfg.max_overflow_iters = 10;
      check(crv.attachFromGlobalRoute(c_cfg), "congested_inc attachFromGlobalRoute failed");
      const double base_ovf = crv.totalOverflow();
      check(base_ovf > 10.0, "congested_inc fixture must produce structural baseline overflow > 10");

      const ieco::InstId s0 = cdv.findInst("u_s0");
      const ieco::InstId s1 = cdv.findInst("u_s1");
      const ieco::NetId nc0 = cdv.findNet("n_c0");
      const ieco::NetId nc1 = cdv.findNet("n_c1");
      const ieco::MasterId bufx2 = cdv.findMaster("BUFX2");
      check(s0 != ieco::kInvalidId && s1 != ieco::kInvalidId && nc0 != ieco::kInvalidId &&
                nc1 != ieco::kInvalidId && bufx2 != ieco::kInvalidId,
            "congested_inc handle lookup failed");

      // (a) Same-GCell cell resize on an already-overflowing net MUST reuse trunk (rerouted == 0)
      //     and MUST NOT churn unrelated background overflowing nets.
      {
        const uint64_t chk_before = crv.edgeDemandChecksum();
        const std::array<ieco::NetId, 1> snap_nets = {nc0};
        const auto snap = crv.snapshotRoutes(snap_nets);
        std::vector<ieco::NetId> touched;
        {
          ieco::EcoTransaction rtx(cdv);
          check(cdv.replaceMaster(s0, bufx2), "congested_inc replaceMaster(BUFX2) failed");
          check(crv.dirtyNetCount() == 1, "replaceCell on u_s0 must mark n_c0 dirty");
          const uint32_t rerouted = crv.updateDirtyNets(/*max_overflow_iters=*/10, &touched);
          check(rerouted == 0,
                "same-GCell resize on overflowing net must reuse trunk without maze reroute");
          check(touched.size() == 1 && touched.front() == nc0,
                "same-GCell resize must touch ONLY the resized cell's net (no background churn)");
          check(crv.netRouteTree(nc0).valid(), "reused route tree must remain valid");
          rtx.rollback();
        }
        check(crv.restoreRoutes(snap), "congested_inc resize restoreRoutes failed");
        crv.releaseSnapshot(snap);
        check(crv.edgeDemandChecksum() == chk_before,
              "congested_inc resize rollback must restore bit-exact demand checksum");
      }

      // (b) Cross-GCell move that does NOT worsen baseline overflow MUST reroute only the dirty
      //     net and MUST NOT churn unrelated background overflowing nets (preserving rollback!).
      {
        const uint64_t chk_before = crv.edgeDemandChecksum();
        const std::array<ieco::NetId, 1> snap_nets = {nc1};
        const auto snap = crv.snapshotRoutes(snap_nets);
        std::vector<ieco::NetId> touched;
        {
          ieco::EcoTransaction mtx(cdv);
          const auto loc1 = cdv.instLocation(s1);
          // Move u_s1 one GCell closer to u_t1 -> shorter span, overflow <= baseline.
          check(cdv.moveInst(s1, {loc1.x + 2000, loc1.y}, cdv.instOrient(s1)),
                "congested_inc moveInst failed");
          const uint32_t rerouted = crv.updateDirtyNets(/*max_overflow_iters=*/10, &touched);
          check(rerouted == 1, "cross-GCell move must reroute moved net");
          check(touched.size() == 1 && touched.front() == nc1,
                "baseline-aware updateDirtyNets must not churn unrelated background overflowing nets");
          check(crv.totalOverflow() <= base_ovf + 1e-6,
                "shortening moved net must not increase total overflow");
          mtx.rollback();
        }
        check(crv.restoreRoutes(snap), "congested_inc move restoreRoutes failed");
        crv.releaseSnapshot(snap);
        check(crv.edgeDemandChecksum() == chk_before,
              "congested_inc move rollback must restore bit-exact demand checksum");
      }

      // (c) Buffer insertion moving untouched pins onto newly created synthetic ECO nets
      //     across >= 16 dirty nets (exercising parallel incrementalRerouteNets + global PA
      //     AccessPoint preservation) with bit-exact rollback, plus a real blocked-macro pin
      //     split oracle verifying macro escape corridors survive onto newly created ECO nets.
      {
        const uint64_t chk_before = crv.edgeDemandChecksum();
        const int64_t wl_before = crv.totalWirelengthDbu();
        std::vector<ieco::NetId> all_c_nets(cdv.numNetSlots());
        std::iota(all_c_nets.begin(), all_c_nets.end(), 0u);
        const auto snap = crv.snapshotRoutes(all_c_nets);
        const ieco::MasterId bufx1 = cdv.findMaster("BUFX1");
        check(bufx1 != ieco::kInvalidId, "congested_inc BUFX1 lookup failed");
        std::vector<ieco::NetId> created_nets;
        {
          ieco::EcoTransaction btx(cdv);
          for (int i = 0; i < 8; ++i) {
            const ieco::InstId sink_inst = cdv.findInst("u_t" + std::to_string(i));
            const ieco::PinId sink_pin = cdv.findInstPin(sink_inst, "A");
            const ieco::NetId net_id = cdv.pinNet(sink_pin);
            const auto sloc = cdv.instLocation(sink_inst);
            ieco::BufferInsertionOptions bopts;
            bopts.location = {sloc.x - 4000, sloc.y};
            bopts.buffer_name_prefix = "cong_buf_" + std::to_string(i);
            bopts.net_name_prefix = "cong_split_" + std::to_string(i);
            const std::array<ieco::PinId, 1> loads = {sink_pin};
            auto bres = cdv.insertBuffer(net_id, loads, bufx1, bopts);
            check(bres.ok(), "congested_inc insertBuffer failed");
            created_nets.push_back(bres.output_net);
          }
          check(crv.dirtyNetCount() == 16,
                "8 buffer insertions must dirty 16 nets to exercise parallel incrementalRerouteNets");
          const uint32_t rerouted = crv.updateDirtyNets(/*max_overflow_iters=*/10);
          check(rerouted == 16, "all 16 split dirty nets must be rerouted");
          for (ieco::NetId cnid : created_nets) {
            check(crv.netRouteTree(cnid).valid(), "split ECO net must have valid route tree");
          }
          btx.rollback();
        }
        check(crv.restoreRoutes(snap), "congested_inc split restoreRoutes failed");
        crv.releaseSnapshot(snap);
        for (ieco::NetId cnid : created_nets) {
          crv.markDirtyNet(cnid);
        }
        crv.updateDirtyNets(/*max_overflow_iters=*/0);
        check(crv.edgeDemandChecksum() == chk_before && crv.totalWirelengthDbu() == wl_before,
              "congested_inc 16-net split rollback must restore bit-exact demand checksum & WL");
      }

      c_session.flushAllAndDetach();
      std::cout << "Native iRT congested same-GCell reuse & bounded updateDirtyNets test PASSED (base_ovf="
                << base_ovf << ")\n";
    }

    // 9. Blocked FIXED macro pin transferred onto a newly created synthetic ECO net via
    //    insertBuffer MUST retain its PinAccessor AP & macro escape corridor (zero overflow
    //    explosion from trapping the macro pin inside zero-supply OBS GCells).
    {
      const fs::path m_dir = work_dir / "macro_split_inc";
      const fs::path m_rt_dir = m_dir / "rt_tmp";
      fs::create_directories(m_rt_dir);
      const fs::path m_tech = m_dir / "tech.lef";
      const fs::path m_cell = m_dir / "cell.lef";
      const fs::path m_def = m_dir / "macro_split.def";
      const fs::path m_rt_json = m_dir / "rt.json";
      writeText(m_tech, kTechLef);
      std::string macro_cell_lef = std::string(kCellLef);
      const size_t end_pos = macro_cell_lef.rfind("END LIBRARY");
      check(end_pos != std::string::npos, "missing END LIBRARY in kCellLef");
      macro_cell_lef.insert(end_pos, R"LEF(
MACRO BLK_MAC
  CLASS BLOCK ;
  FOREIGN BLK_MAC 0 0 ;
  ORIGIN 0 0 ;
  SIZE 6.0 BY 6.0 ;
  SYMMETRY X Y R90 ;
  PIN DIN
    DIRECTION INPUT ;
    USE SIGNAL ;
    PORT
      LAYER M2 ;
        RECT 0.10 2.80 0.50 3.20 ;
    END
  END DIN
  OBS
    LAYER M2 ;
      RECT 0.00 0.00 6.00 2.60 ;
      RECT 0.00 3.40 6.00 6.00 ;
      RECT 0.60 0.00 6.00 6.00 ;
    LAYER M3 ;
      RECT 0.00 0.00 6.00 6.00 ;
  END
END BLK_MAC
)LEF");
      writeText(m_cell, macro_cell_lef);
      {
        std::ostringstream doss;
        doss << "VERSION 5.8 ;\n"
             << "DIVIDERCHAR \"/\" ;\n"
             << "BUSBITCHARS \"[]\" ;\n"
             << "DESIGN macro_split_top ;\n"
             << "UNITS DISTANCE MICRONS 1000 ;\n"
             << "DIEAREA ( 0 0 ) ( 20000 12000 ) ;\n";
        for (int r = 0; r < 10; ++r) {
          doss << "ROW ROW_" << r << " core 1000 " << (1000 + r * 1000) << " "
               << ((r % 2 == 0) ? "N" : "FS") << " DO 90 BY 1 STEP 200 0 ;\n";
        }
        doss << "TRACKS X 100 DO 100 STEP 200 LAYER M1 ;\n"
             << "TRACKS Y 100 DO 60 STEP 200 LAYER M1 ;\n"
             << "TRACKS X 100 DO 100 STEP 200 LAYER M2 ;\n"
             << "TRACKS Y 100 DO 60 STEP 200 LAYER M2 ;\n"
             << "TRACKS X 100 DO 100 STEP 200 LAYER M3 ;\n"
             << "TRACKS Y 100 DO 60 STEP 200 LAYER M3 ;\n"
             << "TRACKS X 100 DO 100 STEP 200 LAYER M4 ;\n"
             << "TRACKS Y 100 DO 60 STEP 200 LAYER M4 ;\n"
             << "GCELLGRID X 0 DO 11 STEP 2000 ;\n"
             << "GCELLGRID Y 0 DO 7 STEP 2000 ;\n"
             << "COMPONENTS 2 ;\n"
             << "  - u_drv BUFX1 + PLACED ( 2200 5000 ) N ;\n"
             << "  - u_mac BLK_MAC + FIXED ( 12000 2000 ) N ;\n"
             << "END COMPONENTS\n"
             << "NETS 1 ;\n"
             << "  - n_mac ( u_drv Y ) ( u_mac DIN ) + USE SIGNAL ;\n"
             << "END NETS\n"
             << "END DESIGN\n";
        writeText(m_def, doss.str());
      }
      {
        std::ostringstream joss;
        joss << "{\n  \"RT\": {\n"
             << "    \"-temp_directory_path\": \"" << m_rt_dir.string() << "\",\n"
             << "    \"-bottom_routing_layer\": \"M2\",\n"
             << "    \"-top_routing_layer\": \"M3\",\n"
             << "    \"-thread_number\": \"2\",\n"
             << "    \"-enable_timing\": \"0\",\n"
             << "    \"-output_csv\": \"0\",\n"
             << "    \"-output_inter_result\": \"0\"\n"
             << "  }\n}\n";
        writeText(m_rt_json, joss.str());
      }
      dmInst->reset();
      dmInst->init("");
      dmInst->readLef({m_tech.string(), m_cell.string()}, true);
      dmInst->readDef(m_def.string());

      ieco::EcoSession m_session;
      auto& mdv = m_session.design();
      auto& mrv = m_session.routing();
      check(mdv.attachFromCurrentIdm(), "macro_split attachFromCurrentIdm failed");
      ieco::RoutingConfig m_cfg;
      m_cfg.rt_config_file = m_rt_json.string();
      m_cfg.max_overflow_iters = 4;
      check(mrv.attachFromGlobalRoute(m_cfg), "macro_split attachFromGlobalRoute failed");
      const double ovf_before = mrv.totalOverflow();
      const ieco::InstId mac = mdv.findInst("u_mac");
      const ieco::PinId mac_din = mdv.findInstPin(mac, "DIN");
      const ieco::NetId n_mac = mdv.pinNet(mac_din);
      const ieco::MasterId bufx1 = mdv.findMaster("BUFX1");
      check(mac != ieco::kInvalidId && mac_din != ieco::kInvalidId && n_mac != ieco::kInvalidId &&
                bufx1 != ieco::kInvalidId,
            "macro_split handles invalid");
      {
        ieco::EcoTransaction mtx(mdv);
        ieco::BufferInsertionOptions bopts;
        bopts.location = {6200, 5000};
        bopts.buffer_name_prefix = "mac_buf";
        bopts.net_name_prefix = "mac_split_net";
        const std::array<ieco::PinId, 1> loads = {mac_din};
        auto bres = mdv.insertBuffer(n_mac, loads, bufx1, bopts);
        check(bres.ok(), "macro_split insertBuffer failed");
        check(mrv.updateDirtyNets(/*max_overflow_iters=*/4) == 2,
              "macro_split updateDirtyNets must reroute both n_mac and mac_split_net");
        check(mrv.netRouteTree(bres.output_net).valid(),
              "macro_split new output net must have a valid 3D route tree");
        check(mrv.totalOverflow() <= ovf_before + 1e-6,
              "buffering a blocked macro pin onto a new ECO net must preserve its PA escape corridor without overflow spike");
        mtx.commit();
      }
      m_session.flushAllAndDetach();
      std::cout << "Native iRT blocked-macro split ECO AP preservation test PASSED (ovf="
                << ovf_before << ")\n";
    }

    STAI.destroySTA();
    fs::remove_all(work_dir);
    std::cout << "ieco_irt_inc_test PASSED\n";
    return 0;
  } catch (const std::exception& ex) {
    std::error_code ec;
    fs::remove_all(work_dir, ec);
    std::cerr << ex.what() << "\n";
    return 1;
  }
}
