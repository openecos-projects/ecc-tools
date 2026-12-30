#include <cmath>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <string>

#include "preroute/OpenCapTab.hpp"

namespace {

void require(bool cond, const std::string& msg)
{
  if (!cond) {
    throw std::runtime_error("RCXOpenCapTabTest FAILED: " + msg);
  }
}

void requireLoadThrows(const std::string& content, const std::string& label)
{
  bool threw = false;
  try {
    std::istringstream ss(content);
    (void)opencaptab::OpenCapTab::load(ss);
  } catch (const std::exception&) {
    threw = true;
  }
  require(threw, "expected OpenCapTab::load to reject " + label);
}

template <typename Fn>
void requireThrows(Fn&& fn, const std::string& label)
{
  bool threw = false;
  try {
    fn();
  } catch (const std::exception&) {
    threw = true;
  }
  require(threw, "expected exception for " + label);
}

void testValidTwoLayerNoGateAndQueries()
{
  // Synthetic 2-layer stack where M1 has NO lower GATE plane (only open/above)
  // and M2 is top metal (only open/below).
  const std::string text = R"(
# OpenCapTab | Units: um, fF/um, fF/cut, ohm/sq, ohm, C
FORMAT   OPEN_CAPTAB
PROCESS  SYNTHETIC_NO_GATE_TYP
TEMP_C   25.0

BEGIN LAYER_RC
  METAL MET1 0.100 0.100 0.50000 0.10000 0.10000 3.0000e-03 1.0000e-06 0.000
  METAL MET2 0.100 0.100 0.10000    open 0.08000 3.0000e-03 1.0000e-06 0.020
  VIA   VIA1 MET1 MET2 2.50000 0.02000 1.0000e-03 0.0000e+00
END LAYER_RC

BEGIN PREROUTE_CAP_TABLE
  LAYER MET1
    open  0.100 0.100 0.020000 0.000000 0.000000 0.090000
    open  0.100   inf 0.070000 0.000000 0.000000 0.000000
    open  0.200 0.100 0.030000 0.000000 0.000000 0.095000
    open  0.200   inf 0.090000 0.000000 0.000000 0.000000
    above 0.100 0.100 0.010000 0.000000 0.060000 0.075000
    above 0.100   inf 0.020000 0.000000 0.110000 0.000000
    above 0.200 0.100 0.015000 0.000000 0.085000 0.080000
    above 0.200   inf 0.025000 0.000000 0.145000 0.000000
  END LAYER
  LAYER MET2
    open  0.100 0.100 0.015000 0.000000 0.000000 0.085000
    open  0.100   inf 0.060000 0.000000 0.000000 0.000000
    below 0.100 0.100 0.001000 0.065000 0.000000 0.070000
    below 0.100   inf 0.002000 0.120000 0.000000 0.000000
  END LAYER
END PREROUTE_CAP_TABLE
)";

  std::istringstream ss(text);
  const auto tab = opencaptab::OpenCapTab::load(ss);
  require(tab.format() == "OPEN_CAPTAB", "format mismatch");
  require(tab.process() == "SYNTHETIC_NO_GATE_TYP", "process mismatch");
  require(tab.metals().size() == 2 && tab.vias().size() == 1, "metal/via count mismatch");
  require(tab.has_metal("MET1") && tab.has_via("VIA1") && !tab.has_metal("M99"), "accessor check failed");

  const double inf = std::numeric_limits<double>::infinity();
  const double nan = std::numeric_limits<double>::quiet_NaN();
  const auto m1_iso = tab.query_plate("MET1", opencaptab::PlateCfg::kOpen, 0.15, inf);
  require(std::abs(m1_iso.c_total - 0.080) < 1e-9, "width interpolation at inf failed");
  require(std::abs(m1_iso.c_lateral) < 1e-12, "isolated lateral must be 0");

  // Query guard tests: NaN width, NaN/non-positive spacing, invalid grating_shield
  requireThrows([&]() { (void)tab.query_plate("MET1", opencaptab::PlateCfg::kOpen, nan, 0.10); }, "NaN width");
  requireThrows([&]() { (void)tab.query_plate("MET1", opencaptab::PlateCfg::kOpen, 0.10, nan); }, "NaN space");
  requireThrows([&]() { (void)tab.query_plate("MET1", opencaptab::PlateCfg::kOpen, 0.10, 0.0); }, "zero space");
  requireThrows([&]() { (void)tab.query_plate("MET1", opencaptab::PlateCfg::kOpen, 0.10, -0.1); }, "negative space");
  requireThrows([&]() { (void)opencaptab::OpenCapTab::grating_shield(0.5, 0.1, 0.0, 0.1); }, "zero pitch");
  requireThrows([&]() { (void)opencaptab::OpenCapTab::grating_shield(nan, 0.1, 0.2, 0.1); }, "NaN util");

  // Query 3D congestion on M1 without 'below' plate (must not throw!)
  const auto comp_m1 = tab.query_3d_congestion_components("MET1", 0.10, 0.20, 0.5, 1.0, 0.6);
  const double sum_m1 = comp_m1.c_ground + comp_m1.c_below + comp_m1.c_above + 2.0 * comp_m1.c_lateral;
  require(std::abs(comp_m1.c_total - sum_m1) < 1e-12, "5-component conservation failed on M1");
  require(std::abs(comp_m1.c_below) < 1e-12, "c_below must be 0 when below plate absent");
  require(comp_m1.c_above > 0.0 && comp_m1.c_lateral > 0.0, "expected positive above and lateral cap on M1");

  // Query 3D congestion on top metal M2 without 'above' plate
  const auto comp_m2 = tab.query_3d_congestion_components("MET2", 0.10, 0.20, 0.5, 0.7, 1.0);
  require(std::abs(comp_m2.c_above) < 1e-12, "c_above must be 0 on top metal");
  require(comp_m2.c_below > 0.0, "c_below must be > 0 on M2");

  // Temperature-adjusted wire resistance and via RC (strict 9-column METAL with r_etch_um)
  require(std::abs(tab.metal("MET1").r_etch_um) < 1e-12, "MET1 r_etch_um must be 0");
  require(std::abs(tab.metal("MET2").r_etch_um - 0.020) < 1e-12, "MET2 must parse r_etch_um");
  const double r_25 = tab.wire_resistance_per_um("MET1", 0.10, 25.0);
  const double r_125 = tab.wire_resistance_per_um("MET1", 0.10, 125.0);
  require(std::abs(r_25 - 1.0) < 1e-9, "unexpected r_25");
  require(std::abs(r_125 - (1.0 + 0.30 + 0.01)) < 1e-9, "unexpected r_125");
  const double r_m2_25 = tab.wire_resistance_per_um("MET2", 0.10, 25.0);
  require(std::abs(r_m2_25 - 0.08 / (0.10 - 2.0 * 0.020)) < 1e-9, "MET2 wire_resistance_per_um must apply r_etch_um");
  requireThrows([&]() { (void)tab.wire_resistance_per_um("MET2", 0.04, 25.0); }, "non-positive effective width");
  const auto [rv, cv] = tab.via_rc("VIA1", 125.0);
  require(std::abs(rv - 2.5 * 1.1) < 1e-9 && std::abs(cv - 0.02) < 1e-9, "unexpected via_rc");
}

void testMalformedTablesRejected()
{
  requireLoadThrows("FORMAT UNKNOWN\n", "unsupported format");
  requireLoadThrows(R"(
FORMAT OPEN_CAPTAB 1.0
PROCESS P
TEMP_C 25.0
BEGIN LAYER_RC
  METAL M1 0.1 0.1 0.2 open 0.1 0 0 0
END LAYER_RC
BEGIN PREROUTE_CAP_TABLE
  LAYER M1
    open 0.1 0.1 0.02 0 0 0.05
    open 0.1 inf 0.04 0 0 0.00
  END LAYER
END PREROUTE_CAP_TABLE
)",
                    "legacy versioned FORMAT header");
  requireLoadThrows(R"(
FORMAT OPEN_CAPTAB
PROCESS P
BEGIN LAYER_RC
  METAL M1 0.1 0.1 0.2 open 0.1 0 0 0
END LAYER_RC
BEGIN PREROUTE_CAP_TABLE
  LAYER M1
    open 0.1 0.1 0.02 0 0 0.05
    open 0.1 inf 0.04 0 0 0.00
  END LAYER
END PREROUTE_CAP_TABLE
)",
                    "missing TEMP_C header");
  requireLoadThrows(R"(
FORMAT OPEN_CAPTAB
PROCESS P
TEMP_C 25.0
BEGIN LAYER_RC
  METAL M1 0.1 0.1 0.2 open 0.1 0 0 0
END LAYER_RC
BEGIN PREROUTE_CAP_TABLE
  LAYER M1
    open 0.1 0.1 0.02 0 0 0.05
    open 0.1 0.2 0.03 0 0 0.03
  END LAYER
END PREROUTE_CAP_TABLE
)",
                    "missing explicit inf knot");

  requireLoadThrows(R"(
FORMAT OPEN_CAPTAB
PROCESS P
TEMP_C 25.0
BEGIN LAYER_RC
  METAL M1 0.1 0.1 0.2 open 0.1 0 0
END LAYER_RC
BEGIN PREROUTE_CAP_TABLE
  LAYER M1
    open 0.1 0.1 0.02 0 0 0.05
    open 0.1 inf 0.04 0 0 0.00
  END LAYER
END PREROUTE_CAP_TABLE
)",
                    "legacy 8-column METAL missing r_etch");

  requireLoadThrows(R"(
FORMAT OPEN_CAPTAB
PROCESS P
TEMP_C 25.0
BEGIN LAYER_RC
  METAL M1 0.1 0.1 0.2 open 0.1 0 0 0
END LAYER_RC
BEGIN PREROUTE_CAP_TABLE
  LAYER M1
    open 0.12abc 0.1 0.02 0 0 0.05
    open 0.12abc inf 0.04 0 0 0.00
  END LAYER
END PREROUTE_CAP_TABLE
)",
                    "malformed numeric suffix 0.12abc");

  requireLoadThrows(R"(
FORMAT OPEN_CAPTAB
PROCESS P
TEMP_C 25.0
BEGIN LAYER_RC
  METAL M1 0.1 0.1 0.2 open 0.1 0 0 0
  VIA V1 M1 M2 2.0 0.02 0 0
END LAYER_RC
BEGIN PREROUTE_CAP_TABLE
  LAYER M1
    open 0.1 0.1 0.02 0 0 0.05
    open 0.1 inf 0.04 0 0 0.00
  END LAYER
END PREROUTE_CAP_TABLE
)",
                    "VIA referencing undeclared metal M2");

  requireLoadThrows(R"(
FORMAT OPEN_CAPTAB
PROCESS P
TEMP_C 25.0
BEGIN LAYER_RC
  METAL M1 0.1 0.1 0.2 open 0.1 0 0 0
END LAYER_RC
BEGIN PREROUTE_CAP_TABLE
  LAYER M1
    open 0.1 0.1 0.02 0 0 0.05
    open 0.1 inf 0.04 0 0 0.00
  END LAYER
  LAYER UNKNOWN_M9
    open 0.1 0.1 0.02 0 0 0.05
    open 0.1 inf 0.04 0 0 0.00
  END LAYER
END PREROUTE_CAP_TABLE
)",
                    "table referencing undeclared layer UNKNOWN_M9");

  requireLoadThrows(R"(
FORMAT OPEN_CAPTAB
PROCESS P
TEMP_C 25.0
BEGIN LAYER_RC
  METAL M1 0.1 0.1 0.2 open 0.1 0 0 0
END LAYER_RC
BEGIN PREROUTE_CAP_TABLE
  LAYER M1
    open 0.1 0.1 -0.01 0 0 0.05
    open 0.1 inf  0.04 0 0 0.00
  END LAYER
END PREROUTE_CAP_TABLE
)",
                    "negative capacitance");

  requireLoadThrows(R"(
FORMAT OPEN_CAPTAB
PROCESS P
TEMP_C 25.0
BEGIN LAYER_RC
  METAL M1 0.1 0.1 0.2 open 0.1 0 0 0.05
END LAYER_RC
BEGIN PREROUTE_CAP_TABLE
  LAYER M1
    open 0.1 0.1 0.02 0 0 0.05
    open 0.1 inf 0.04 0 0 0.00
  END LAYER
END PREROUTE_CAP_TABLE
)",
                    "r_etch collapsing min_w");

  requireLoadThrows(R"(
FORMAT OPEN_CAPTAB
PROCESS P
TEMP_C 25.0
BEGIN LAYER_RC
  METAL M1 0.1 0.1 0.2 open 0.1 0 0 0 extra
END LAYER_RC
BEGIN PREROUTE_CAP_TABLE
  LAYER M1
    open 0.1 0.1 0.02 0 0 0.05
    open 0.1 inf 0.04 0 0 0.00
  END LAYER
END PREROUTE_CAP_TABLE
)",
                    "extra trailing token on METAL row");
}

}  // namespace

int main()
{
  testValidTwoLayerNoGateAndQueries();
  testMalformedTablesRejected();
  std::cout << "All RCXOpenCapTabTest checks passed.\n";
  return EXIT_SUCCESS;
}
