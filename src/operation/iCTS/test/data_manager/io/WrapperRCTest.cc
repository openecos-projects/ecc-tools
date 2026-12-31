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
/**
 * @file WrapperRCTest.cc
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-06-12
 * @brief Unit-contract tests for Wrapper wire RC queries: iDB stores LEF values
 *        verbatim (RPERSQ in ohm/sq), so per-length queries must return ohms /
 *        picofarads with no further unit scaling. Guards the historical 1000x
 *        resistance underestimation regression (task 06-12-fix-wire-res-unit).
 */

#include <stdint.h>

#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "IdbDesign.h"
#include "IdbLayer.h"
#include "IdbLayout.h"
#include "IdbUnits.h"
#include "data_manager/config/Config.hh"
#include "data_manager/io/Wrapper.hh"
#include "data_manager/wire/ClockRouteSegmentRC.hh"
#include "gtest/gtest.h"

namespace icts_test {
namespace {

// Mirrors ICsprout55 N551P6M MET4: RPERSQ 0.0914 ohm/sq, WIDTH 0.1 um,
// CPERSQDIST 0.0011069 pF/um^2, EDGECAPACITANCE 0.0000409 pF/um, 1000 DBU/um.
constexpr int32_t kDbuPerUm = 1000;
constexpr int32_t kWidthDbu = 100;
constexpr double kWidthUm = 0.1;
constexpr double kRPerSqOhm = 0.0914;
constexpr double kCPerSqDistPf = 0.0011069;
constexpr double kEdgeCapPf = 0.0000409;

constexpr double kExpectedResistancePerUmOhm = kRPerSqOhm / kWidthUm;  // 0.914
constexpr double kRelTol = 1e-9;

auto expectedCapacitancePf(double length_um) -> double
{
  return (kCPerSqDistPf * length_um * kWidthUm) + (kEdgeCapPf * 2.0 * (length_um + kWidthUm));
}

class WrapperRcTestInterface : public ::testing::Test
{
 protected:
  void SetUp() override
  {
    _layout = std::make_unique<idb::IdbLayout>();
    auto layout_units = std::make_unique<idb::IdbUnits>();
    layout_units->set_microns_dbu(kDbuPerUm);
    _layout->set_units(layout_units.release());

    auto* layer = dynamic_cast<idb::IdbLayerRouting*>(_layout->get_layers()->set_layer("MET4", "ROUTING"));
    ASSERT_NE(layer, nullptr);
    layer->set_width(kWidthDbu);
    layer->set_resistance(kRPerSqOhm);
    layer->set_capacitance(kCPerSqDistPf);
    layer->set_edge_capacitance(kEdgeCapPf);
    // set_layer registers into the flat layer list only; the routing-layer
    // index used by Wrapper::queryRoutingLayer is maintained separately.
    _layout->get_layers()->add_routing_layer(layer);
    ASSERT_EQ(_layout->get_layers()->get_routing_layers_number(), 1);

    _design = std::make_unique<idb::IdbDesign>(_layout.get());
    auto design_units = std::make_unique<idb::IdbUnits>();
    design_units->set_microns_dbu(kDbuPerUm);
    _design->set_units(design_units.release());

    _wrapper.set_idb_layout(_layout.get());
    _wrapper.set_idb_design(_design.get());
  }

  void TearDown() override { _layout.reset(); }

  icts::Wrapper _wrapper;
  std::unique_ptr<idb::IdbLayout> _layout;
  std::unique_ptr<idb::IdbDesign> _design;
};

TEST_F(WrapperRcTestInterface, RequiredWireResistanceReturnsOhmsFromLefSheetResistance)
{
  const double resistance_one_um = _wrapper.queryRequiredWireResistance(1, 1.0, std::nullopt);
  EXPECT_NEAR(resistance_one_um, kExpectedResistancePerUmOhm, kExpectedResistancePerUmOhm * kRelTol);

  const double resistance_ten_um = _wrapper.queryRequiredWireResistance(1, 10.0, std::nullopt);
  EXPECT_NEAR(resistance_ten_um, 10.0 * kExpectedResistancePerUmOhm, 10.0 * kExpectedResistancePerUmOhm * kRelTol);
}

TEST_F(WrapperRcTestInterface, RequiredWireCapacitanceReturnsPlateAndFringePf)
{
  const double capacitance_one_um = _wrapper.queryRequiredWireCapacitance(1, 1.0, std::nullopt);
  EXPECT_NEAR(capacitance_one_um, expectedCapacitancePf(1.0), expectedCapacitancePf(1.0) * kRelTol);
}

TEST_F(WrapperRcTestInterface, LefPeripheralCapacitanceIsNotAnOppositeSwitchingAggressor)
{
  // LEF/DEF 5.8 EDGECAPACITANCE defines scalar peripheral capacitance.
  // Its grounded pre-route surrogate has no explicit aggressor or Miller factor.
  for (const double length_um : {0.0, 0.25, 1.0, 100.0}) {
    for (const double width_um : {kWidthUm, 2.0 * kWidthUm}) {
      const auto profile = _wrapper.queryRequiredClockTimingWireCapacitanceProfile(1, length_um, width_um);
      const double area = kCPerSqDistPf * length_um * width_um;
      const double edge = length_um == 0.0 ? 0.0 : kEdgeCapPf * 2.0 * (length_um + width_um);
      EXPECT_DOUBLE_EQ(profile.area_cap_pf, area);
      EXPECT_DOUBLE_EQ(profile.edge_cap_pf, edge);
      EXPECT_DOUBLE_EQ(profile.ground_cap_pf, area + edge);
      EXPECT_DOUBLE_EQ(profile.coupling_cap_pf, 0.0);
      EXPECT_DOUBLE_EQ(profile.timing_coupling_factor, 0.0);
      EXPECT_DOUBLE_EQ(profile.total_cap_pf, area + edge);
      EXPECT_DOUBLE_EQ(profile.timing_effective_cap_pf, profile.total_cap_pf);
    }
  }
}

TEST_F(WrapperRcTestInterface, AffineTimingModelCountsThePeripheralShareTwiceAndThePhysicalModelOnce)
{
  // The physical (limit) model is the grounded LEF value. The timing model is
  // the coupled corner: the peripheral share switches against a neighbor.
  icts::Config config;
  config.set_routing_layers({1U});
  config.set_wire_width(kWidthUm);
  const auto affine = _wrapper.queryConfiguredClockRouteSegmentRcAffine(config);
  const double end_cap = 2.0 * kEdgeCapPf * kWidthUm;
  const double per_length_cap = kCPerSqDistPf * kWidthUm + 2.0 * kEdgeCapPf;
  EXPECT_DOUBLE_EQ(affine.capacitance_end_pf, end_cap);
  EXPECT_DOUBLE_EQ(affine.timing_capacitance_end_pf, 2.0 * end_cap);
  EXPECT_NEAR(affine.capacitance_per_um_pf, per_length_cap, per_length_cap * kRelTol);
  const double coupled_per_length_cap = per_length_cap + 2.0 * kEdgeCapPf;
  EXPECT_NEAR(affine.timing_capacitance_per_um_pf, coupled_per_length_cap, coupled_per_length_cap * kRelTol);
}

TEST_F(WrapperRcTestInterface, ConfiguredClockRouteSegmentRcKeepsOhmScale)
{
  icts::Config config;
  config.set_routing_layers({1U});

  const auto segment_rc = _wrapper.queryConfiguredClockRouteSegmentRc(config);
  EXPECT_EQ(segment_rc.dbu_per_um, kDbuPerUm);
  EXPECT_NEAR(segment_rc.resistance_per_um_ohm, kExpectedResistancePerUmOhm, kExpectedResistancePerUmOhm * kRelTol);
  EXPECT_NEAR(segment_rc.capacitance_per_um_pf, expectedCapacitancePf(1.0), expectedCapacitancePf(1.0) * kRelTol);

  // Regression sentinel: the historical bug divided ohms by 1000 and yielded
  // 9.14e-4 ohm/um for this layer; any reappearance must trip this hard floor.
  EXPECT_GT(segment_rc.resistance_per_um_ohm, 0.1);
}

TEST_F(WrapperRcTestInterface, AffineClockSegmentMatchesLengthQueriesAndKeepsLegacySamples)
{
  icts::Config config;
  config.set_routing_layers({1U});
  for (const double width_um : {kWidthUm, 2.0 * kWidthUm}) {
    config.set_wire_width(width_um);
    const auto affine = _wrapper.queryConfiguredClockRouteSegmentRcAffine(config);
    const auto legacy = _wrapper.queryConfiguredClockRouteSegmentRc(config);
    EXPECT_DOUBLE_EQ(legacy.capacitance_end_pf, 0.0);
    EXPECT_DOUBLE_EQ(legacy.timing_capacitance_end_pf, 0.0);
    EXPECT_DOUBLE_EQ(affine.resistance_per_um_ohm, legacy.resistance_per_um_ohm);
    for (const double length_um : {0.0, 0.25, 1.0, 2.0, 100.0}) {
      const auto profile = _wrapper.queryRequiredClockTimingWireCapacitanceProfile(1, length_um, width_um);
      const double physical = length_um == 0.0 ? 0.0 : length_um * affine.capacitance_per_um_pf + affine.capacitance_end_pf;
      const double timing = length_um == 0.0 ? 0.0 : length_um * affine.timing_capacitance_per_um_pf + affine.timing_capacitance_end_pf;
      EXPECT_NEAR(physical, profile.total_cap_pf, profile.total_cap_pf * kRelTol);
      const double coupled = profile.total_cap_pf + profile.edge_cap_pf;
      EXPECT_NEAR(timing, coupled, coupled * kRelTol);
    }
    const auto unit = _wrapper.queryRequiredClockTimingWireCapacitanceProfile(1, 1.0, width_um);
    EXPECT_DOUBLE_EQ(legacy.capacitance_per_um_pf, unit.total_cap_pf);
    EXPECT_DOUBLE_EQ(legacy.timing_capacitance_per_um_pf, unit.timing_effective_cap_pf);
    const auto long_wire = _wrapper.queryRequiredClockTimingWireCapacitanceProfile(1, 100.0, width_um);
    EXPECT_GT(100.0 * legacy.timing_capacitance_per_um_pf, long_wire.timing_effective_cap_pf);
  }
}
TEST_F(WrapperRcTestInterface, ExplicitWireWidthOverridesLayerWidth)
{
  const double doubled_width_um = 2.0 * kWidthUm;
  const double resistance = _wrapper.queryRequiredWireResistance(1, 1.0, doubled_width_um);
  EXPECT_NEAR(resistance, kRPerSqOhm / doubled_width_um, (kRPerSqOhm / doubled_width_um) * kRelTol);
}

TEST_F(WrapperRcTestInterface, BoundRcOptionsCalibrateTechnologyWithoutConfig)
{
  auto* layer = dynamic_cast<idb::IdbLayerRouting*>(_layout->get_layers()->find_layer("MET4"));
  ASSERT_NE(layer, nullptr);
  layer->set_resistance(0.5);
  const auto itf_path = std::filesystem::temp_directory_path() / "icts_wrapper_bound_rc.itf";
  std::ofstream(itf_path) << R"(
TECHNOLOGY = RFC3B
GLOBAL_TEMPERATURE = 25
DIELECTRIC PASS { THICKNESS=.50 ER=4 }
CONDUCTOR MET4 { THICKNESS=.10 WMIN=.04 SMIN=.04 RPSQ=.0914 }
DIELECTRIC ILD { THICKNESS=.50 ER=4 }
)";
  icts::RcModelOptions options;
  options.itf_file = itf_path.string();
  _wrapper.setRcModelOptions(options);
  const auto technology = _wrapper.queryClockWireTechnology(1, {1U});
  ASSERT_TRUE(technology.has_value());
  ASSERT_EQ(technology->layers.size(), 1U);
  EXPECT_NEAR(technology->layers.front().sheet_resistance_ohm, kRPerSqOhm, kRPerSqOhm * kRelTol);

  _wrapper.reset();
  _wrapper.set_idb_layout(_layout.get());
  _wrapper.set_idb_design(_design.get());
  const auto reset_technology = _wrapper.queryClockWireTechnology(1, {1U});
  ASSERT_TRUE(reset_technology.has_value());
  ASSERT_EQ(reset_technology->layers.size(), 1U);
  EXPECT_DOUBLE_EQ(reset_technology->layers.front().sheet_resistance_ohm, 0.5);
}

TEST_F(WrapperRcTestInterface, LefLayerCapacitanceSentinelAcceptsMissingEdgeAndRejectsNegative)
{
  auto* layer = dynamic_cast<idb::IdbLayerRouting*>(_layout->get_layers()->find_layer("MET4"));
  ASSERT_NE(layer, nullptr);
  layer->set_direction(idb::IdbLayerDirection::kHorizontal);
  layer->set_edge_capacitance(-1.0);

  const auto signal_layer = icts::Wrapper::deriveSignalRoutingLayer(*layer, kDbuPerUm);
  if (!signal_layer.has_value()) {
    FAIL() << "Expected derived signal routing layer.";
  }
  EXPECT_DOUBLE_EQ(signal_layer->edge_capacitance_pf_per_um, 0.0);
  EXPECT_NEAR(signal_layer->capacitance_pf_per_um, kCPerSqDistPf * kWidthUm, (kCPerSqDistPf * kWidthUm) * kRelTol);

  const auto tech = _wrapper.queryClockWireTechnology(1, {1U});
  if (!tech.has_value()) {
    FAIL() << "Expected clock wire technology.";
  }
  ASSERT_EQ(tech->layers.size(), 1U);
  EXPECT_DOUBLE_EQ(tech->layers.front().edge_capacitance_pf_per_um, 0.0);

  const double cap_one_um = _wrapper.queryRequiredWireCapacitance(1, 1.0, std::nullopt);
  EXPECT_NEAR(cap_one_um, kCPerSqDistPf * kWidthUm, (kCPerSqDistPf * kWidthUm) * kRelTol);

  icts::Config config;
  config.set_routing_layers({1U});
  const auto affine = _wrapper.queryConfiguredClockRouteSegmentRcAffine(config, &*tech);
  EXPECT_DOUBLE_EQ(affine.capacitance_end_pf, 0.0);
  EXPECT_DOUBLE_EQ(affine.timing_capacitance_end_pf, 0.0);
  EXPECT_NEAR(affine.capacitance_per_um_pf, kCPerSqDistPf * kWidthUm, (kCPerSqDistPf * kWidthUm) * kRelTol);
  EXPECT_DOUBLE_EQ(affine.timing_capacitance_per_um_pf, affine.capacitance_per_um_pf);

  layer->set_edge_capacitance(-2.0);
  EXPECT_FALSE(icts::Wrapper::deriveSignalRoutingLayer(*layer, kDbuPerUm).has_value());
  EXPECT_FALSE(_wrapper.queryClockWireTechnology(1, {1U}).has_value());
}

}  // namespace
}  // namespace icts_test
