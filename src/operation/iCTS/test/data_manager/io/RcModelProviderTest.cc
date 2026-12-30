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
#include <gtest/gtest.h>

#include <cmath>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string_view>
#include <vector>

#include "../../../../iRCX/source/cap_table/signoff/CapLibraryIO.hpp"
#include "data_manager/wire/ClockWireTechnology.hh"
#include "wire/RcModelProvider.hh"

namespace icts {
namespace {
auto writeCaptab(std::string_view text) -> std::string
{
  const auto path = std::filesystem::temp_directory_path() / "icts_rfc3b_provider_test.captab";
  std::ofstream(path) << text;
  return path.string();
}
auto writeCaptabNamed(std::string_view text, std::string_view name) -> std::string
{
  const auto path = std::filesystem::temp_directory_path() / std::string(name);
  std::ofstream(path) << text;
  return path.string();
}
constexpr std::string_view kValid = R"(FORMAT OPEN_CAPTAB
PROCESS test
TEMP_C 25
BEGIN LAYER_RC
METAL M1 0.04 0.04 0.1 open 0.1 0 0 0.001
VIA V1 M1 M1 1 2 0 0
END LAYER_RC
BEGIN PREROUTE_CAP_TABLE
LAYER M1
open 0.04 inf 1 0 0 0
open 0.04 0.04 2 0 0 0.2
below 0.04 inf 1 1 0 0
below 0.04 0.04 2 1 0 0.2
above 0.04 inf 1 0 1 0
above 0.04 0.04 2 0 1 0.2
both 0.04 inf 1 1 1 0
both 0.04 0.04 2 1 1 0.2
END LAYER
END PREROUTE_CAP_TABLE
)";

constexpr std::string_view kItf = R"(
TECHNOLOGY = RFC3B
GLOBAL_TEMPERATURE = 25
DIELECTRIC PASS { THICKNESS=.50 ER=4 }
CONDUCTOR M1 { THICKNESS=.10 WMIN=.04 SMIN=.04 RPSQ=.10 }
DIELECTRIC ILD { THICKNESS=.50 ER=4 }
)";
auto writeSignoffFixture() -> std::pair<std::string, std::string>
{
  using namespace ircx::signoff;
  CapLibrary library;
  library.header.process_fingerprint = "rfc3b-signoff-fixture";
  library.header.lateral_window_um = 0.2;
  library.layers = {{"M1", .04, .04, .10, 0.0, .1, 0.0}, {"M2", .04, .04, .10, .2, .3, 0.0}};
  const std::vector<double> widths{.04, .10};
  const std::vector<double> gaps{.01, .10};
  forEachContext(ResponseKind::kIsolated, library.layers.size(), [&](ContextId context) -> void {
    const double area_above = context.master == 0U && context.upper == 1U ? 2.0 : 0.0;
    library.area_coeffs.push_back({context, 1.0, 0.0, area_above});
    auto isolated = library.makeTensor(ResponseKind::kIsolated, context, {widths});
    isolated.payload.assign(6, 0.0F);
    for (std::size_t i = 0; i < 2; ++i)
      isolated.payload[i * 3] = 1.0F;
    library.tensors.push_back(std::move(isolated));
  });
  forEachContext(ResponseKind::kLateralSide, library.layers.size(), [&](ContextId context) -> void {
    auto side = library.makeTensor(ResponseKind::kLateralSide, context, {widths, gaps, widths});
    side.payload.assign(32, 0.0F);
    for (std::size_t i = 0; i < 8; ++i)
      side.payload[i * 4 + 3] = 1.0F;
    library.tensors.push_back(std::move(side));
  });
  forEachContext(ResponseKind::kLateralInteraction, library.layers.size(), [&](ContextId context) -> void {
    auto interaction = library.makeTensor(ResponseKind::kLateralInteraction, context, {widths, gaps, gaps});
    interaction.payload.assign(40, 0.0F);
    library.tensors.push_back(std::move(interaction));
  });
  const std::vector<double> offsets{0.0, 0.1};
  const std::vector<double> coverage{0.0, 1.0};
  const std::vector<double> pitch{1.0};
  forEachContext(ResponseKind::kLayerPair, library.layers.size(), [&](ContextId context) -> void {
    auto pair = library.makeTensor(ResponseKind::kLayerPair, context, {widths, widths, offsets});
    pair.payload.assign(32, 0.0F);
    for (std::size_t i = 0; i < 8; ++i)
      pair.payload[i * 4] = 0.1F;
    library.tensors.push_back(std::move(pair));
  });
  forEachContext(ResponseKind::kLayerPairSide, library.layers.size(), [&](ContextId context) -> void {
    auto pair_side = library.makeTensor(ResponseKind::kLayerPairSide, context, {widths, widths, offsets, gaps});
    pair_side.payload.assign(80, 0.0F);
    library.tensors.push_back(std::move(pair_side));
  });
  forEachContext(ResponseKind::kLayerPairInteraction, library.layers.size(), [&](ContextId context) -> void {
    auto pair_interaction = library.makeTensor(ResponseKind::kLayerPairInteraction, context, {offsets, gaps, gaps});
    pair_interaction.payload.assign(48, 0.0F);
    library.tensors.push_back(std::move(pair_interaction));
  });
  forEachContext(ResponseKind::kTransmission, library.layers.size(), [&](ContextId context) -> void {
    auto transmission = library.makeTensor(ResponseKind::kTransmission, context, {coverage, pitch});
    transmission.payload.assign(2, 0.0F);
    library.tensors.push_back(std::move(transmission));
  });
  forEachContext(ResponseKind::kTransmissionInteraction, library.layers.size(), [&](ContextId context) -> void {
    auto transmission_interaction = library.makeTensor(ResponseKind::kTransmissionInteraction, context, {coverage, coverage, coverage});
    transmission_interaction.payload.assign(8, 0.0F);
    library.tensors.push_back(std::move(transmission_interaction));
  });
  library.validate();
  library.buildIndices();
  const auto base = std::filesystem::temp_directory_path() / "icts_rfc3b_signoff_fixture";
  const auto captab = base.string() + ".captab.gz";
  const auto itf = base.string() + ".itf";
  writeCapLibraryFile(captab, library, true);
  std::ofstream(itf) << R"(
TECHNOLOGY = RFC3B
GLOBAL_TEMPERATURE = 25
DIELECTRIC PASS { THICKNESS=.50 ER=4 }
CONDUCTOR M1 { THICKNESS=.10 WMIN=.04 SMIN=.04 RPSQ=.10 }
CONDUCTOR M2 { THICKNESS=.10 WMIN=.04 SMIN=.04 RPSQ=.10 }
DIELECTRIC ILD { THICKNESS=.50 ER=4 }
)";
  return {captab, itf};
}

TEST(RcModelProvider, ReadsVersionlessOpenCapTabAndProvenance)
{
  RcModelOptions options;
  options.captab_file = writeCaptab(kValid);
  const auto provider = RcModelProvider::create(options);
  const auto result = provider->queryWire({"M1", 0.04, 0.04, 1.0, PlateContext::kBoth});
  ASSERT_TRUE(result.has_value());
  if (!result.has_value())
    return;
  const auto& result_value = result.value();
  EXPECT_GT(result_value.resistance_ohm, 0.0);
  EXPECT_GT(result_value.physical_load_pf, 0.0);
  EXPECT_GT(result_value.timing_load_pf, result_value.physical_load_pf);
  EXPECT_NEAR(result_value.physical_load_pf, result_value.ground_cap_pf + result_value.below_cap_pf + result_value.above_cap_pf + result_value.lateral_cap_pf,
              1e-15);
  EXPECT_NEAR(result_value.timing_load_pf, result_value.physical_load_pf + result_value.lateral_cap_pf, 1e-15);
  EXPECT_EQ(provider->report().selected_provider, "captab_open");
  EXPECT_EQ(provider->report().artifact_sha256.size(), 64U);
  EXPECT_EQ(provider->corner().process_fingerprint, provider->report().process_fingerprint);
}

TEST(RcModelProvider, Sha256MatchesNistKnownAnswers)
{
  EXPECT_EQ(RcModelProvider::sha256ForTest(""), "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  EXPECT_EQ(RcModelProvider::sha256ForTest("abc"), "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
}

TEST(RcModelProvider, CacheKeyIncludesCalibrationInputs)
{
  const auto captab = writeCaptabNamed(kValid, "icts_rfc3b_cache_key.captab");
  RcModelOptions options;
  options.captab_file = captab;
  options.temperature_c = 25.0;
  const auto temperature_a = RcModelProvider::create(options);
  options.temperature_c = 50.0;
  const auto temperature_b = RcModelProvider::create(options);
  EXPECT_NE(temperature_a.get(), temperature_b.get());

  const auto map_a = writeCaptabNamed("conducting_layers\n  MET1 M1\nvia_layers\n", "icts_rfc3b_cache_key_a.map");
  const auto map_b = writeCaptabNamed("conducting_layers\n  MET2 M1\nvia_layers\n", "icts_rfc3b_cache_key_b.map");
  options.temperature_c.reset();
  options.layer_map_file = map_a;
  const auto layer_map_a = RcModelProvider::create(options);
  options.layer_map_file = map_b;
  const auto layer_map_b = RcModelProvider::create(options);
  EXPECT_NE(layer_map_a.get(), layer_map_b.get());

  const auto itf_a = writeCaptabNamed(kItf, "icts_rfc3b_cache_key_a.itf");
  const auto itf_b = writeCaptabNamed(std::string(kItf) + "\n", "icts_rfc3b_cache_key_b.itf");
  options.layer_map_file.clear();
  options.itf_file = itf_a;
  const auto itf_pair_a = RcModelProvider::create(options);
  options.itf_file = itf_b;
  const auto itf_pair_b = RcModelProvider::create(options);
  EXPECT_NE(itf_pair_a.get(), itf_pair_b.get());
}

TEST(RcModelProvider, RejectsCaptabInvalidWidth)
{
  const auto open = RcModelProvider::create(RcModelOptions{.captab_file = writeCaptab(kValid)});
  EXPECT_THROW(open->queryWire({"M1", std::numeric_limits<double>::quiet_NaN(), .04, 1.0, PlateContext::kOpen}), std::invalid_argument);
  EXPECT_THROW(open->queryVia({"V1", "M1", "M1", std::numeric_limits<double>::infinity(), .04}), std::invalid_argument);
}

TEST(RcModelProvider, RejectsCaptabInvalidLengthAndOverflow)
{
  const auto open = RcModelProvider::create(RcModelOptions{.captab_file = writeCaptab(kValid)});
  EXPECT_THROW(open->queryWire({"M1", .04, .04, -1.0, PlateContext::kOpen}), std::invalid_argument);
  EXPECT_THROW(open->queryVia({"V1", "M1", "M1", .04, std::numeric_limits<double>::quiet_NaN()}), std::invalid_argument);
  EXPECT_THROW(open->queryWire({"M1", .04, .04, std::numeric_limits<double>::max(), PlateContext::kOpen}), std::exception);
}

TEST(RcModelProvider, RejectsItfInvalidSpacing)
{
  RcModelOptions options;
  options.itf_file = writeCaptabNamed(kItf, "icts_rfc3b_geometry.itf");
  const auto itf = RcModelProvider::create(options);
  EXPECT_THROW(itf->queryWire({"M1", .1, std::numeric_limits<double>::quiet_NaN(), 1.0, PlateContext::kOpen}), std::invalid_argument);
  EXPECT_THROW(itf->queryWire({"M1", .1, -1.0, 1.0, PlateContext::kOpen}), std::invalid_argument);
  EXPECT_NO_THROW(itf->queryWire({"M1", .1, std::numeric_limits<double>::infinity(), 1.0, PlateContext::kOpen}));
}

TEST(RcModelProvider, RejectsCaptabOpenInvalidSpacing)
{
  const auto provider = RcModelProvider::create(RcModelOptions{.captab_file = writeCaptab(kValid)});
  EXPECT_THROW(provider->queryWire({"M1", .04, std::numeric_limits<double>::quiet_NaN(), 1.0, PlateContext::kOpen}), std::invalid_argument);
  EXPECT_THROW(provider->queryWire({"M1", .04, -1.0, 1.0, PlateContext::kOpen}), std::invalid_argument);
}

TEST(RcModelProvider, RejectsCaptabSignoffInvalidSpacing)
{
  const auto [captab, itf] = writeSignoffFixture();
  RcModelOptions options;
  options.captab_file = captab;
  options.itf_file = itf;
  const auto provider = RcModelProvider::create(options);
  EXPECT_THROW(provider->queryWire({"M1", .08, std::numeric_limits<double>::quiet_NaN(), 1.0, PlateContext::kOpen}), std::invalid_argument);
  EXPECT_THROW(provider->queryWire({"M1", .08, -1.0, 1.0, PlateContext::kOpen}), std::invalid_argument);
}

TEST(RcModelProvider, RejectsItfOverflowAndViaGeometry)
{
  RcModelOptions options;
  options.itf_file = writeCaptabNamed(kItf, "icts_rfc3b_geometry_overflow.itf");
  const auto itf = RcModelProvider::create(options);
  EXPECT_THROW(itf->queryWire({"M1", std::numeric_limits<double>::max(), .1, std::numeric_limits<double>::max(), PlateContext::kOpen}), std::exception);
  EXPECT_THROW(itf->queryVia({"V1", "M1", "M1", 0.0, .1}), std::invalid_argument);
}

TEST(RcModelProvider, RejectsLefInvalidGeometryAndOverflow)
{
  RcModelOptions options;
  options.lef_layers.push_back({"M1", .2, 1.5, .25});
  const auto lef = RcModelProvider::create(options);
  EXPECT_THROW(lef->queryWire({"M1", .5, .1, std::numeric_limits<double>::max(), PlateContext::kOpen}), std::exception);
  EXPECT_THROW(lef->queryVia({"V1", "M1", "M2", std::numeric_limits<double>::quiet_NaN(), .1}), std::invalid_argument);
  EXPECT_THROW(lef->queryWire({"M1", .5, std::numeric_limits<double>::quiet_NaN(), 1.0, PlateContext::kOpen}), std::invalid_argument);
  EXPECT_THROW(lef->queryWire({"M1", .5, -1.0, 1.0, PlateContext::kOpen}), std::invalid_argument);
}
TEST(RcModelProvider, AppliesEtchAndSeparatesPlateCapacitance)
{
  RcModelOptions options;
  options.captab_file = writeCaptab(R"(FORMAT OPEN_CAPTAB
PROCESS test
TEMP_C 25
BEGIN LAYER_RC
METAL M1 0.04 0.04 0.1 open 0.1 0 0 0.01
VIA V1 M1 M1 1 2 0 0
END LAYER_RC
BEGIN PREROUTE_CAP_TABLE
LAYER M1
open 0.04 inf 1 0 0 0
open 0.04 0.04 2 0 0 0.2
below 0.04 inf 1 1 0 0
below 0.04 0.04 2 1 0 0.2
above 0.04 inf 1 0 1 0
above 0.04 0.04 2 0 1 0.2
both 0.04 inf 1 1 1 0
both 0.04 0.04 2 1 1 0.2
END LAYER
END PREROUTE_CAP_TABLE
)");
  const auto provider = RcModelProvider::create(options);
  const auto open = provider->queryWire({"M1", .08, std::numeric_limits<double>::infinity(), 1.0, PlateContext::kOpen});
  const auto below = provider->queryWire({"M1", .08, .04, 1.0, PlateContext::kBelow});
  const auto above = provider->queryWire({"M1", .08, .04, 1.0, PlateContext::kAbove});
  const auto both = provider->queryWire({"M1", .08, .04, 1.0, PlateContext::kBoth});
  ASSERT_TRUE(open.has_value());
  if (!open.has_value())
    return;
  ASSERT_TRUE(below.has_value());
  if (!below.has_value())
    return;
  ASSERT_TRUE(above.has_value());
  if (!above.has_value())
    return;
  ASSERT_TRUE(both.has_value());
  if (!both.has_value())
    return;
  const auto& open_value = open.value();
  const auto& below_value = below.value();
  const auto& both_value = both.value();
  EXPECT_NEAR(open_value.resistance_ohm, .1 / .06, 1e-12);
  EXPECT_LT(open_value.physical_load_pf, below_value.physical_load_pf);
  EXPECT_LT(below_value.physical_load_pf, both_value.physical_load_pf);
  EXPECT_LT(open_value.timing_load_pf, both_value.timing_load_pf);
  EXPECT_NEAR(open_value.physical_load_pf, open_value.ground_cap_pf + open_value.below_cap_pf + open_value.above_cap_pf + open_value.lateral_cap_pf, 1e-15);
  EXPECT_NEAR(open_value.timing_load_pf, open_value.physical_load_pf + open_value.lateral_cap_pf, 1e-15);
  EXPECT_NEAR(below_value.physical_load_pf, below_value.ground_cap_pf + below_value.below_cap_pf + below_value.above_cap_pf + below_value.lateral_cap_pf,
              1e-15);
  EXPECT_NEAR(below_value.timing_load_pf, below_value.physical_load_pf + below_value.lateral_cap_pf, 1e-15);
  EXPECT_NEAR(open_value.physical_load_pf + 2.0 * 0.5 * (below_value.physical_load_pf - open_value.physical_load_pf), below_value.physical_load_pf, 1e-15);
  const auto isolated = provider->queryWire({"M1", .08, std::numeric_limits<double>::infinity(), 1.0, PlateContext::kOpen});
  ASSERT_TRUE(isolated.has_value());
  if (!isolated.has_value())
    return;
  const auto& isolated_value = isolated.value();
  EXPECT_DOUBLE_EQ(isolated_value.physical_load_pf, isolated_value.timing_load_pf);
  const auto via = provider->queryVia({"V1", "M1", "M1", .04, .04});
  ASSERT_TRUE(via.has_value());
  if (!via.has_value())
    return;
  EXPECT_DOUBLE_EQ(via.value().resistance_ohm, 1.0);
}
TEST(RcModelProvider, RejectsLegacyHeaderAndMissingArtifact)
{
  RcModelOptions missing;
  missing.captab_file = "/definitely/missing/rfc3b.captab";
  EXPECT_THROW(RcModelProvider::create(missing), std::runtime_error);
  RcModelOptions legacy;
  legacy.captab_file = writeCaptab("FORMAT OPEN_CAPTAB 1.0\n");
  EXPECT_THROW(RcModelProvider::create(legacy), std::runtime_error);
  RcModelOptions malformed;
  malformed.captab_file = writeCaptab("FORMAT OPEN_CAPTAB\nPROCESS test\nBEGIN LAYER_RC\nMETAL M1 0.04 0.04 0.1 open 0.1 0 0\nEND LAYER_RC\n");
  EXPECT_THROW(RcModelProvider::create(malformed), std::runtime_error);
  RcModelOptions corrupt;
  corrupt.captab_file = writeCaptab("IRCX_CAPTAB\x01\x02\x03");
  EXPECT_THROW(RcModelProvider::create(corrupt), std::runtime_error);
  RcModelOptions nonfinite;
  nonfinite.captab_file = writeCaptab("FORMAT OPEN_CAPTAB\nPROCESS test\nTEMP_C nan\n");
  EXPECT_THROW(RcModelProvider::create(nonfinite), std::runtime_error);
}
TEST(RcModelProvider, ParsesItfWithOptionalLayerMap)
{
  const auto itf_path = writeCaptab(kItf);
  const auto map_path = (std::filesystem::temp_directory_path() / "icts_rfc3b_provider_test.map").string();
  std::ofstream(map_path) << "conducting_layers\n  MET1 M1\nvia_layers\n";
  RcModelOptions options;
  options.itf_file = itf_path;
  options.layer_map_file = map_path;
  const auto provider = RcModelProvider::create(options);
  const auto result = provider->queryWire({"MET1", .1, .1, 1.0, PlateContext::kOpen});
  ASSERT_TRUE(result.has_value());
  if (!result.has_value())
    return;
  const auto& result_value = result.value();
  EXPECT_EQ(provider->report().selected_provider, "itf_calibrated");
  EXPECT_GT(result_value.resistance_ohm, 0.0);
  EXPECT_GT(result_value.physical_load_pf, 1.0e-7);
  EXPECT_LT(result_value.physical_load_pf, 5.0e-4);
}
TEST(RcModelProvider, EvaluatesSignoffTensorContextsAndLateralCoupling)
{
  const auto [captab, itf] = writeSignoffFixture();
  RcModelOptions options;
  options.captab_file = captab;
  options.itf_file = itf;
  const auto provider = RcModelProvider::create(options);
  const auto open = provider->queryWire({"M1", .08, std::numeric_limits<double>::infinity(), 1.0, PlateContext::kOpen});
  const auto both = provider->queryWire({"M1", .08, .05, 1.0, PlateContext::kBoth});
  ASSERT_TRUE(open.has_value());
  ASSERT_TRUE(both.has_value());
  if (!open.has_value() || !both.has_value())
    return;
  EXPECT_GT(both->above_cap_pf, open->above_cap_pf);
  EXPECT_GT(both->resistance_ohm, 0.0);
  EXPECT_GT(both->lateral_cap_pf, 0.0);
  EXPECT_GT(both->timing_load_pf, both->physical_load_pf);
  EXPECT_NEAR(both->physical_load_pf, both->ground_cap_pf + both->below_cap_pf + both->above_cap_pf + both->lateral_cap_pf, 1e-15);
  EXPECT_NEAR(both->timing_load_pf, both->physical_load_pf + both->lateral_cap_pf, 1e-15);
}

TEST(RcModelProvider, ClockWireCouplingUsesCalibratedSidewallAndLegacyFallback)
{
  ClockWireTechnology technology;
  technology.dbu_per_um = 1000;
  technology.layers.push_back({.name = "M1",
                               .width_dbu = 100,
                               .area_capacitance_pf_per_um2 = 0.35,
                               .edge_capacitance_pf_per_um = 0.0409,
                               .spacing_dbu = 100,
                               .thickness_dbu = 100,
                               .height_dbu = 200});
  const auto legacy = DescribeClockWireCoupling(technology, 0);
  EXPECT_DOUBLE_EQ(legacy.sidewall_capacitance_pf_per_um, 0.35 * 0.2);
  technology.layers.front().sidewall_capacitance_pf_per_um = 0.0375;
  const auto calibrated = DescribeClockWireCoupling(technology, 0);
  EXPECT_DOUBLE_EQ(calibrated.sidewall_capacitance_pf_per_um, 0.0375);
}
TEST(RcModelProvider, RejectsCrossSectionLayerMapAmbiguity)
{
  const auto map_path = (std::filesystem::temp_directory_path() / "icts_rfc3b_provider_ambiguous.map").string();
  std::ofstream(map_path) << "conducting_layers\n  M1 MET1\nvia_layers\n  M1 V1\n";
  RcModelOptions options;
  options.captab_file = writeCaptab(kValid);
  options.layer_map_file = map_path;
  EXPECT_THROW(RcModelProvider::create(options), std::runtime_error);
}
TEST(RcModelProvider, LefFallbackIsSelectedOnlyWhenUnconfigured)
{
  const auto provider = RcModelProvider::create({});
  EXPECT_EQ(provider->report().selected_provider, "lef_fallback");
  EXPECT_FALSE(provider->queryWire({"M1", 0.04, 0.04, 1.0, PlateContext::kOpen}).has_value());
}
TEST(RcModelProvider, LefFallbackEvaluatesConfiguredScalars)
{
  RcModelOptions options;
  options.lef_layers.push_back({"M1", 0.2, 1.5, 0.25});
  options.lef_vias.push_back({"V1", "M1", "M2", 3.5});
  const auto provider = RcModelProvider::create(options);
  const auto wire = provider->queryWire({"M1", 0.5, 0.1, 2.0, PlateContext::kOpen});
  ASSERT_TRUE(wire.has_value());
  if (!wire.has_value())
    return;
  EXPECT_DOUBLE_EQ(wire->resistance_ohm, 0.8);
  EXPECT_DOUBLE_EQ(wire->physical_load_pf, 2.0 * 0.5 * 1.5 + 2.0 * 0.25 * 2.0);
  EXPECT_DOUBLE_EQ(wire->timing_load_pf, wire->physical_load_pf);
  const auto via = provider->queryVia({"V1", "M1", "M2", 0.1, 0.1});
  ASSERT_TRUE(via.has_value());
  if (via.has_value()) {
    EXPECT_DOUBLE_EQ(via->resistance_ohm, 3.5);
  }
  EXPECT_FALSE(provider->queryWire({"M9", 0.5, 0.1, 2.0, PlateContext::kOpen}).has_value());
  EXPECT_FALSE(provider->queryVia({"V9", "M1", "M9", 0.1, 0.1}).has_value());
}
}  // namespace
}  // namespace icts
