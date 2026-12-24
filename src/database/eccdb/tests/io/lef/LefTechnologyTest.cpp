#include <gtest/gtest.h>
#include <stdlib.h>

#include <array>
#include <filesystem>
#include <fstream>
#include <limits>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "antenna/AntennaService.h"
#include "lef/LefExportFormat.h"
#include "lef/LefTechExporter.h"
#include "lef/LefTechImporter.h"

namespace eccdb {
namespace {

namespace fs = std::filesystem;

constexpr std::string_view kUnits = "UNITS DATABASE MICRONS 1000 ; END UNITS\n";
constexpr std::string_view kStack = R"lef(
LAYER M1 TYPE ROUTING ; DIRECTION HORIZONTAL ; PITCH 0.2 ; WIDTH 0.1 ; END M1
LAYER V1 TYPE CUT ; WIDTH 0.04 ; END V1
LAYER M2 TYPE ROUTING ; DIRECTION VERTICAL ; PITCH 0.3 ; WIDTH 0.12 ; END M2
)lef";

std::string exportTech(const TechStore& technology)
{
  std::ostringstream output;
  LefTechExporter::write(output, technology);
  return output.str();
}

class LefTechnologyTest : public testing::Test
{
 protected:
  void SetUp() override
  {
    auto pattern = (fs::temp_directory_path() / "eccdb-tech-lef-XXXXXX").string();
    ASSERT_NE(::mkdtemp(pattern.data()), nullptr);
    _directory = pattern;
  }

  void TearDown() override
  {
    if (!_directory.empty()) {
      std::error_code error;
      fs::remove_all(_directory, error);
      EXPECT_FALSE(error) << error.message();
    }
  }

  fs::path writeInput(std::string_view body, std::string_view units = kUnits, std::string_view filename = "input.lef",
                      std::string_view version = "5.8") const
  {
    const auto path = _directory / filename;
    std::ofstream file(path);
    file.exceptions(std::ios::failbit | std::ios::badbit);
    file << "VERSION " << version << " ;\n" << units << body << "\nEND LIBRARY\n";
    file.close();
    return path;
  }

  std::string roundTrip()
  {
    const auto path = _directory / "canonical.lef";
    LefTechExporter::write(path, _source);
    LefTechImporter(_restored).import(path);
    const auto canonical = exportTech(_source);
    EXPECT_EQ(exportTech(_restored), canonical);
    return canonical;
  }

  void checkSynthesizedProperties(std::string_view layers)
  {
    LefTechImporter(_source).import(writeInput(layers));
    const auto preserved = exportTech(_source);
    for (const auto layer : _source.layerSequence()) {
      _source.layerProperties(layer).clear();
    }
    EXPECT_EQ(roundTrip(), preserved);
  }

  void expectRejected(std::string_view body, std::string_view diagnostic, std::string_view units = kUnits, std::string_view version = "5.8")
  {
    SCOPED_TRACE(body);
    const auto path = writeInput(body, units, "input.lef", version);
    try {
      LefTechImporter(_source).import(path);
      FAIL() << "accepted invalid LEF";
    } catch (const std::runtime_error& error) {
      EXPECT_NE(std::string_view(error.what()).find(diagnostic), std::string_view::npos) << error.what();
    }
    EXPECT_FALSE(_source.globalStorage().hasUnits());
    EXPECT_FALSE(_source.globalStorage().hasManufacturingGrid());
    EXPECT_FALSE(_source.globalStorage().hasUseMinSpacingObs());
    EXPECT_TRUE(_source.layerSequence().empty());
    EXPECT_TRUE(_source.viaMasterStorage().viaMasters().empty());
    EXPECT_TRUE(_source.viaRuleGenerateStorage().viaRuleGenerates().empty());
    EXPECT_TRUE(_source.nonDefaultRuleStorage().nonDefaultRules().empty());
  }

  void checkPropertyGrammar(std::string_view layer, std::string_view name, std::string_view malformed, std::string_view valid)
  {
    SCOPED_TRACE(valid);
    const auto prefix = std::string(layer) + " PROPERTY LEF58_" + std::string(name) + " \"";
    const auto diagnostic = "failed to parse LEF58_" + std::string(name);
    expectRejected(prefix + std::string(malformed) + "\" ; END TEST", diagnostic);
    expectRejected(prefix + std::string(valid) + " EXTRA ;\" ; END TEST", diagnostic);
    TechStore accepted;
    LefTechImporter(accepted).import(writeInput(prefix + std::string(valid) + "\" ; END TEST"));
    const auto& properties = accepted.layerProperties(accepted.findLayer("TEST"));
    ASSERT_EQ(properties.size(), 1u);
    EXPECT_EQ(properties.front().name, "LEF58_" + std::string(name));
    EXPECT_EQ(properties.front().value, valid);
  }

  fs::path _directory;
  TechStore _source;
  TechStore _restored;
};

TEST_F(LefTechnologyTest, PreservesMasksImplantPeersAndTrimmedMetalOutsideOverlapOrder)
{
  LefTechImporter(_source).import(writeInput(R"lef(
LAYER ZONE_Z TYPE OVERLAP ; END ZONE_Z
LAYER PI TYPE IMPLANT ; WIDTH 0.03 ; SPACING 0.02 ; SPACING 0.04 LAYER NI ; END PI
LAYER NI TYPE IMPLANT ; END NI
LAYER TRIM_A TYPE MASTERSLICE ;
  PROPERTY LEF58_TRIMMEDMETAL "TRIMMEDMETAL R1 MASK 2 ;" ;
  PROPERTY LEF58_TYPE "TYPE TRIMMETAL ;" ;
END TRIM_A
LAYER TRIM_B TYPE MASTERSLICE ;
  PROPERTY LEF58_TRIMMEDMETAL "TRIMMEDMETAL R1 ;" ;
  PROPERTY LEF58_TYPE "TYPE TRIMMETAL ;" ;
END TRIM_B
LAYER R1 TYPE ROUTING ; MASK 2 ; DIRECTION VERTICAL ; PITCH 0.12 ; WIDTH 0.05 ;
  PROPERTY LEF58_TYPE "TYPE POLYROUTING ;" ;
  PROPERTY LEF58_BACKSIDE "BACKSIDE ;" ;
END R1
LAYER ZONE_A TYPE OVERLAP ; END ZONE_A
)lef"));
  const auto preserved = exportTech(_source);
  for (const auto name : {"TRIM_A", "TRIM_B", "R1"}) {
    _source.layerProperties(_source.findLayer(name)).clear();
  }
  const auto text = roundTrip();
  EXPECT_EQ(text, preserved);
  EXPECT_LT(text.find("LAYER R1\n"), text.find("LAYER ZONE_A\n"));
  EXPECT_LT(text.find("LAYER ZONE_A\n"), text.find("LAYER ZONE_Z\n"));
  EXPECT_EQ(_restored.layerSequence().size(), 5u);
  ASSERT_TRUE(_restored.findLayer("ZONE_Z"));
  EXPECT_FALSE(_restored.layerPosition(_restored.findLayer("ZONE_Z")));
  const auto routing = _restored.findLayer("R1");
  EXPECT_EQ(_restored.layerInfo(routing).mask_count, 2u);
  EXPECT_NE(_restored.layerInfo(routing).flags & TechLayerInfoFlag::kLef58Backside, 0u);
  const auto& trim = _restored.mastersliceLayerStorage().trimmedMetalRule(TechMastersliceLayerId{_restored.findLayer("TRIM_A").entity()});
  EXPECT_EQ(trim.metal_layer.entity(), routing.entity());
  EXPECT_EQ(trim.mask, 2u);
  const auto implant = TechImplantLayerId{_restored.findLayer("PI").entity()};
  const auto& spacings = _restored.implantLayerStorage().spacingRules(implant);
  ASSERT_EQ(spacings.size(), 2u);
  EXPECT_EQ(spacings[0].min_spacing, 20);
  EXPECT_FALSE(spacings[0].other_layer);
  EXPECT_EQ(spacings[1].other_layer.entity(), _restored.findLayer("NI").entity());
  EXPECT_EQ(spacings[1].min_spacing, 40);
}

TEST_F(LefTechnologyTest, SynthesizesLef58TypesAndMastersliceSubtypes)
{
  using LayerType = TechLef58LayerType;
  using Subtype = TechMastersliceType;
  struct Layer
  {
    const char* spelling;
    LayerType type;
    Subtype subtype = Subtype::kNone;
  };
  constexpr Layer layers[] = {{"TRIMPOLY", LayerType::kTrimPoly, Subtype::kTrimPoly},
                              {"NWELL", LayerType::kNWell, Subtype::kNWell},
                              {"PWELL", LayerType::kPWell, Subtype::kPWell},
                              {"BELOWDIEEDGE", LayerType::kBelowDieEdge, Subtype::kBelowDieEdge},
                              {"ABOVEDIEEDGE", LayerType::kAboveDieEdge, Subtype::kAboveDieEdge},
                              {"DIFFUSION", LayerType::kDiffusion, Subtype::kDiffusion},
                              {"TRIMMETAL", LayerType::kTrimMetal, Subtype::kTrimMetal},
                              {"MEOL", LayerType::kMeol},
                              {"WELLDISTANCE", LayerType::kWellDistance},
                              {"CPODE", LayerType::kCpode}};
  _source.globalStorage().setUnits({.flags = TechGlobalUnitsFlag::kHasDatabaseUnitsPerMicron, .database_units_per_micron = 1000});
  for (const auto& layer : layers) {
    const auto name = std::string("T_") + layer.spelling;
    static_cast<void>(_source.createMastersliceLayer({.name = name, .lef58_type = layer.type}, {.subtype = layer.subtype}));
    if (layer.subtype != Subtype::kNone) {
      static_cast<void>(_source.createMastersliceLayer({.name = name + "_SUB"}, {.subtype = layer.subtype}));
    }
  }
  const auto text = roundTrip();
  for (const auto& layer : layers) {
    SCOPED_TRACE(layer.spelling);
    const auto name = std::string("T_") + layer.spelling;
    EXPECT_NE(text.find("PROPERTY LEF58_TYPE \"TYPE " + std::string(layer.spelling) + " ;\" ;"), std::string::npos);
    EXPECT_EQ(_restored.layerInfo(_restored.findLayer(name)).lef58_type, layer.type);
    if (layer.subtype != Subtype::kNone) {
      const auto id = TechMastersliceLayerId{_restored.findLayer(name + "_SUB").entity()};
      EXPECT_EQ(_restored.mastersliceLayerStorage().mastersliceLayer(id).subtype, layer.subtype);
    }
  }
}

TEST_F(LefTechnologyTest, RejectsUnsequencedPhysicalLayersButAllowsOverlapOutsideTheStack)
{
  _source.globalStorage().setUnits({.flags = TechGlobalUnitsFlag::kHasDatabaseUnitsPerMicron, .database_units_per_micron = 1000});
  ASSERT_TRUE(_source.createOverlapLayer({.name = "OUTLINE"}));
  const auto cut = _source.cutLayerStorage().createLayer({.name = "V1"}, {});
  ASSERT_TRUE(_source.layerSequence().empty());
  try {
    (void) exportTech(_source);
    FAIL() << "accepted a CUT layer outside the physical stack";
  } catch (const std::logic_error& error) {
    EXPECT_STREQ(error.what(), "a non-OVERLAP technology layer is absent from TechLayerSequence");
  }
  auto& sequence = _source.techRegistry().registry().get<TechLayerSequence>(_source.techRootId().entity());
  sequence.layers.emplace_back(cut.entity());
  const auto text = exportTech(_source);
  EXPECT_NE(text.find("LAYER V1\n  TYPE CUT ;\nEND V1\n\nLAYER OUTLINE\n  TYPE OVERLAP ;\nEND OUTLINE\n"), std::string::npos) << text;
}

TEST_F(LefTechnologyTest, PreservesStoredMastersliceTypeInsteadOfDuplicatingTheSubtype)
{
  _source.globalStorage().setUnits({.flags = TechGlobalUnitsFlag::kHasDatabaseUnitsPerMicron, .database_units_per_micron = 1000});
  const auto well = _source.createMastersliceLayer({.name = "WELL"}, {.subtype = TechMastersliceType::kNWell});
  const TechLayerId layer{well.entity()};
  _source.appendLayerProperty(layer, {"LEF58_TYPE", "TYPE  NWELL ;"});
  const auto preserved = exportTech(_source);
  EXPECT_NE(preserved.find("LAYER WELL\n  TYPE MASTERSLICE ;\n  PROPERTY LEF58_TYPE \"TYPE  NWELL ;\" ;\nEND WELL\n"),
            std::string::npos) << preserved;
  _source.layerProperties(layer).clear();
  const auto regenerated = exportTech(_source);
  EXPECT_NE(regenerated.find("LAYER WELL\n  TYPE MASTERSLICE ;\n  PROPERTY LEF58_TYPE \"TYPE NWELL ;\" ;\nEND WELL\n"),
            std::string::npos) << regenerated;
}

TEST_F(LefTechnologyTest, RegeneratesRoutingAndCutTypesFromLayerMetadata)
{
  checkSynthesizedProperties(R"lef(
LAYER X1 TYPE ROUTING ; DIRECTION HORIZONTAL ; PITCH 0.2 ; WIDTH 0.1 ; PROPERTY LEF58_TYPE "TYPE PADMETAL ;" ; END X1
LAYER X2 TYPE ROUTING ; DIRECTION VERTICAL ; PITCH 0.2 ; WIDTH 0.1 ; PROPERTY LEF58_TYPE "TYPE TSVMETAL ;" ; END X2
LAYER X3 TYPE ROUTING ; DIRECTION VERTICAL ; PITCH 0.2 ; WIDTH 0.1 ; PROPERTY LEF58_TYPE "TYPE STACKEDMIMCAP ;" ; END X3
LAYER C1 TYPE CUT ; PROPERTY LEF58_TYPE "TYPE MIMCAP ;" ; END C1
LAYER C2 TYPE CUT ; PROPERTY LEF58_TYPE "TYPE TSV ;" ; END C2
LAYER C3 TYPE CUT ; PROPERTY LEF58_TYPE "TYPE PASSIVATION ;" ; END C3
LAYER C4 TYPE CUT ; PROPERTY LEF58_TYPE "TYPE SPECIALCUT ;" ; END C4
)lef");
  EXPECT_EQ(_restored.layerInfo(_restored.findLayer("X2")).lef58_type, TechLef58LayerType::kTsvMetal);
  EXPECT_EQ(_restored.layerInfo(_restored.findLayer("C4")).lef58_type, TechLef58LayerType::kSpecialCut);
}

TEST_F(LefTechnologyTest, ExportsExtendedTypeNamesAndRegionSubtype)
{
  LefTechImporter(_source).import(writeInput(kStack));
  _source.layerInfo(_source.findLayer("M2")).lef58_type = TechLef58LayerType::kHighR;
  static_cast<void>(_source.createMastersliceLayer({.name = "REGION_A"}, {.subtype = TechMastersliceType::kRegion}));
  static_cast<void>(_source.createOverlapLayer({.name = "REGION_B", .lef58_type = TechLef58LayerType::kRegion}));
  static_cast<void>(_source.createOverlapLayer({.name = "BLOCK_RC", .lef58_type = TechLef58LayerType::kRcBlockage}));
  static_cast<void>(_source.createOverlapLayer({.name = "FILL", .lef58_type = TechLef58LayerType::kAbutFiller}));
  static_cast<void>(_source.createOverlapLayer({.name = "LOGIC", .lef58_type = TechLef58LayerType::kAbutLogic}));
  const auto text = exportTech(_source);
  for (const auto* type : {"HIGHR", "RCBLOCKAGE", "ABUTFILLER", "ABUTLOGIC"}) {
    EXPECT_NE(text.find(std::string("PROPERTY LEF58_TYPE \"TYPE ") + type + " ;\" ;"), std::string::npos);
  }
  EXPECT_NE(text.find("TYPE REGION ;\" ;\nEND REGION_A"), std::string::npos);
  EXPECT_NE(text.find("TYPE REGION ;\" ;\nEND REGION_B"), std::string::npos);
}

TEST_F(LefTechnologyTest, PreservesOxideSlotsDiffuseOnlyFactorsAndPiecewiseLinearRatios)
{
  LefTechImporter(_source).import(writeInput(R"lef(
LAYER R1 TYPE ROUTING ; DIRECTION HORIZONTAL ; PITCH 0.12 ; WIDTH 0.05 ;
  ANTENNAMODEL OXIDE1 ;
  ANTENNAAREARATIO 11 ;
  ANTENNADIFFAREARATIO 12 ;
  ANTENNACUMAREARATIO 13 ;
  ANTENNACUMDIFFAREARATIO 14 ;
  ANTENNAAREAFACTOR 1.5 DIFFUSEONLY ;
  ANTENNASIDEAREARATIO 16 ;
  ANTENNADIFFSIDEAREARATIO 17 ;
  ANTENNACUMSIDEAREARATIO 18 ;
  ANTENNACUMDIFFSIDEAREARATIO 19 ;
  ANTENNASIDEAREAFACTOR 2.5 DIFFUSEONLY ;
  ANTENNACUMROUTINGPLUSCUT ;
  ANTENNAGATEPLUSDIFF 0.5 ;
  ANTENNAAREAMINUSDIFF 0.25 ;
  ANTENNAMODEL OXIDE3 ;
  ANTENNADIFFAREARATIO PWL ( ( 0 11 ) ( 1 12 ) ) ;
  ANTENNACUMDIFFAREARATIO PWL ( ( 0 13 ) ( 1 14 ) ) ;
  ANTENNADIFFSIDEAREARATIO PWL ( ( 0 15 ) ( 1 16 ) ) ;
  ANTENNACUMDIFFSIDEAREARATIO PWL ( ( 0 17 ) ( 1 18 ) ) ;
  ANTENNAAREADIFFREDUCEPWL ( ( 0 1 ) ( 1 0.5 ) ) ;
END R1
LAYER C1 TYPE CUT ;
  ANTENNAMODEL OXIDE2 ;
  ANTENNAAREAFACTOR 1.75 DIFFUSEONLY ;
END C1
)lef"));
  const auto text = roundTrip();
  EXPECT_NE(text.find("ANTENNASIDEAREAFACTOR 2.5 DIFFUSEONLY ;"), std::string::npos);
  EXPECT_NE(text.find("ANTENNACUMROUTINGPLUSCUT ;"), std::string::npos);
  const AntennaService antenna(_restored);
  const auto layer = _restored.findLayer("R1");
  const auto* oxide = antenna.layerAntennaModel(layer, "OXIDE1");
  ASSERT_NE(oxide, nullptr);
  ASSERT_EQ(oxide->values.size(), 13u);
  EXPECT_EQ(oxide->values[4].metric, AntennaMetric::kAreaFactor);
  EXPECT_EQ(oxide->values[4].flags, AntennaValueFlag::kDiffuseOnly);
  EXPECT_EQ(oxide->values[10].flags, AntennaValueFlag::kBoolean);
  EXPECT_EQ(antenna.layerAntennaModel(layer, "OXIDE2"), nullptr);
  const auto* curves = antenna.layerAntennaModel(layer, "OXIDE3");
  ASSERT_NE(curves, nullptr);
  ASSERT_EQ(curves->pwls.size(), 5u);
  const auto& reduction = curves->pwls.back();
  EXPECT_EQ(reduction.metric, AntennaMetric::kAreaDiffReducePwl);
  ASSERT_EQ(reduction.points.size(), 2u);
  EXPECT_EQ(reduction.points.back().x, 1.0);
  EXPECT_EQ(reduction.points.back().y, 0.5);
  const auto* cut = antenna.layerAntennaModel(_restored.findLayer("C1"), "OXIDE2");
  ASSERT_NE(cut, nullptr);
  ASSERT_EQ(cut->values.size(), 1u);
  EXPECT_EQ(cut->values.front().metric, AntennaMetric::kCutAreaFactor);
  EXPECT_EQ(cut->values.front().value, 1.75);
}

TEST_F(LefTechnologyTest, RejectsAntennaMetricsWithIncompatibleValueForms)
{
  LefTechImporter(_source).import(writeInput(kStack));
  AntennaService antenna(_source);
  const auto layer = _source.findLayer("M1");
  AntennaModel model;
  model.values = {{.metric = AntennaMetric::kLengthFactor, .value = 1.5}};
  antenna.setLayerAntennaModel(layer, model);
  EXPECT_NE(exportTech(_source).find("ANTENNALENGTHFACTOR 1.5 ;"), std::string::npos);
  model.values = {{.metric = AntennaMetric::kAreaRatio, .flags = AntennaValueFlag::kBoolean}};
  antenna.setLayerAntennaModel(layer, model);
  EXPECT_THROW(exportTech(_source), std::logic_error);
  model.values = {{.metric = AntennaMetric::kGateArea}};
  antenna.setLayerAntennaModel(layer, model);
  EXPECT_THROW(exportTech(_source), std::logic_error);
  model.values = {{.metric = AntennaMetric::kAreaRatio, .flags = AntennaValueFlag::kDiffuseOnly}};
  antenna.setLayerAntennaModel(layer, model);
  EXPECT_THROW(exportTech(_source), std::logic_error);
  model.values.clear();
  model.pwls = {{.metric = AntennaMetric::kAreaRatio, .points = {{0, 1}, {1, 2}}}};
  antenna.setLayerAntennaModel(layer, model);
  EXPECT_THROW(exportTech(_source), std::logic_error);
}

TEST_F(LefTechnologyTest, RoundTripsRoutingProtrusionWidthLengthAndSecondWidth)
{
  LefTechImporter(_source).import(writeInput(R"lef(
LAYER M1 TYPE ROUTING ; DIRECTION HORIZONTAL ; PITCH 0.2 ; WIDTH 0.1 ;
  PROTRUSIONWIDTH 0.12 LENGTH 0.34 WIDTH 0.56 ;
END M1
)lef"));
  const auto text = exportTech(_source);
  EXPECT_NE(text.find("PROTRUSIONWIDTH 0.12 LENGTH 0.34 WIDTH 0.56 ;"), std::string::npos) << text;
  roundTrip();
  const auto& layer = _restored.routingLayerStorage().routingLayer(TechRoutingLayerId{_restored.findLayer("M1").entity()});
  EXPECT_EQ(layer.protrusion_width1, 120);
  EXPECT_EQ(layer.protrusion_length, 340);
  EXPECT_EQ(layer.protrusion_width2, 560);
}

TEST_F(LefTechnologyTest, RoundTripsHorizontalAndVerticalCutClassOrientation)
{
  checkSynthesizedProperties(R"lef(
LAYER V1 TYPE CUT ;
  PROPERTY LEF58_CUTCLASS "CUTCLASS CH WIDTH 0.05 LENGTH 0.08 CUTS 2 ORIENT HORIZONTAL ;" ;
  PROPERTY LEF58_CUTCLASS "CUTCLASS CV WIDTH 0.06 LENGTH 0.1 CUTS 3 ORIENT VERTICAL ;" ;
END V1
)lef");
  const auto& cuts = _restored.cutLayerStorage();
  const auto classes = cuts.lef58CutClassRules(TechCutLayerId{_restored.findLayer("V1").entity()});
  ASSERT_EQ(classes.size(), 2u);
  EXPECT_EQ(cuts.lef58CutClassRule(classes[0]).orient, CutDirection::kHorizontal);
  EXPECT_EQ(cuts.lef58CutClassRule(classes[1]).orient, CutDirection::kVertical);
}

TEST_F(LefTechnologyTest, RoundTripsDiagonalRoutingScalarsAndNativeSpacingRules)
{
  LefTechImporter(_source).import(writeInput(R"lef(
LAYER R1 TYPE ROUTING ; DIRECTION DIAG45 ; PITCH 0.25 0.35 ; OFFSET 0.04 0.06 ;
  WIDTH 0.1 ; MINWIDTH 0.08 ; MAXWIDTH 1.6 ; DIAGWIDTH 0.12 ; DIAGSPACING 0.15 ; WIREEXTENSION 0.05 ;
  THICKNESS 0.075 ; HEIGHT 0.95 ; SHRINKAGE 0.01 ; CAPMULTIPLIER 1.25 ; FILLACTIVESPACING 0.45 ;
  AREA 0.0135 ; RESISTANCE RPERSQ 2.5 ; CAPACITANCE CPERSQDIST 0.125 ; EDGECAPACITANCE 0.0625 ;
  MINIMUMDENSITY 25 ; MAXIMUMDENSITY 80 ; DENSITYCHECKWINDOW 50 75 ; DENSITYCHECKSTEP 10 ;
  SPACING 0.1 ; SPACING 0.11 RANGE 0.1 0.4 ;
  SPACING 0.12 ENDOFLINE 0.2 WITHIN 0.3 ;
  SPACING 0.13 ENDOFLINE 0.2 WITHIN 0.3 PARALLELEDGE 0.4 WITHIN 0.5 ;
  SPACING 0.14 ENDOFLINE 0.2 WITHIN 0.3 PARALLELEDGE 0.4 WITHIN 0.5 TWOEDGES ;
  SPACING 0.15 NOTCHLENGTH 0.25 ;
  MINENCLOSEDAREA 0.04 ; MINENCLOSEDAREA 0.07 WIDTH 0.2 ;
  MINSTEP 0.04 INSIDECORNER LENGTHSUM 0.11 ; MINSTEP 0.05 OUTSIDECORNER ; MINSTEP 0.06 STEP ; MINSTEP 0.07 MAXEDGES 2 ;
  MINIMUMCUT 2 WIDTH 0.2 WITHIN 0.12 FROMABOVE LENGTH 0.3 WITHIN 0.5 ;
  MINIMUMCUT 3 WIDTH 0.4 FROMBELOW ; MINIMUMCUT 4 WIDTH 0.6 ;
END R1
LAYER R2 TYPE ROUTING ; DIRECTION DIAG135 ; PITCH 0.2 ; OFFSET 0.1 ; WIDTH 0.08 ; END R2
)lef"));
  const auto text = roundTrip();
  for (const auto* clause : {"DIRECTION DIAG135 ;", "OFFSET 0.1 ;", "SHRINKAGE 0.01 ;", "THICKNESS 0.075 ;", "DIAGSPACING 0.15 ;",
                             "CAPMULTIPLIER 1.25 ;", "FILLACTIVESPACING 0.45 ;", "DENSITYCHECKWINDOW 50 75 ;", "SPACING 0.11 RANGE 0.1 0.4 ;",
                             "SPACING 0.15 NOTCHLENGTH 0.25 ;", "MINENCLOSEDAREA 0.07 WIDTH 0.2 ;", "MINSTEP 0.04 INSIDECORNER LENGTHSUM 0.11 ;",
                             "MINIMUMCUT 2 WIDTH 0.2 WITHIN 0.12 FROMABOVE LENGTH 0.3 WITHIN 0.5 ;"}) {
    EXPECT_NE(text.find(clause), std::string::npos) << clause;
  }
  const auto& routing = _restored.routingLayerStorage();
  const auto owner = TechRoutingLayerId{_restored.findLayer("R1").entity()};
  const auto& layer = routing.routingLayer(owner);
  EXPECT_EQ(layer.direction, TechRoutingDirection::kDiag45);
  EXPECT_EQ(layer.pitch_x, 250);
  EXPECT_EQ(layer.pitch_y, 350);
  EXPECT_EQ(layer.offset_x, 40);
  EXPECT_EQ(layer.offset_y, 60);
  EXPECT_EQ(layer.area, 13500);
  EXPECT_EQ(layer.min_width, 80);
  EXPECT_EQ(layer.max_width, 1600);
  EXPECT_EQ(layer.edge_capacitance, 0.0625);
  EXPECT_EQ(routing.endOfLineSpacingRules(owner).size(), 3u);
  EXPECT_EQ(routing.minStepRules(owner).size(), 4u);
  EXPECT_EQ(routing.minimumCutRules(owner).size(), 3u);
}

TEST_F(LefTechnologyTest, RoundTripsPrlInfluenceAndTwoWidthsSpacingMatrices)
{
  LefTechImporter(_source).import(writeInput(R"lef(
LAYER M1 TYPE ROUTING ; DIRECTION HORIZONTAL ; PITCH 0.2 ; WIDTH 0.1 ;
  SPACINGTABLE PARALLELRUNLENGTH 0 0.5 WIDTH 0 0.1 0.2 WIDTH 0.3 0.15 0.25 ;
  SPACINGTABLE INFLUENCE WIDTH 0.15 WITHIN 0.1 SPACING 0.2 WIDTH 0.4 WITHIN 0.3 SPACING 0.5 ;
END M1
LAYER M2 TYPE ROUTING ; DIRECTION VERTICAL ; PITCH 0.3 ; WIDTH 0.12 ;
  SPACINGTABLE TWOWIDTHS WIDTH 0 0.1 0.2 WIDTH 0.3 PRL 0.4 0.2 0.35 ;
END M2
)lef"));
  const auto text = roundTrip();
  EXPECT_NE(text.find("WIDTH 0.3 PRL 0.4 0.2 0.35"), std::string::npos);
  const auto& rules = _restored.routingLayerStorage();
  const auto lower = TechRoutingLayerId{_restored.findLayer("M1").entity()};
  const auto upper = TechRoutingLayerId{_restored.findLayer("M2").entity()};
  const auto prl = rules.prlSpacingTableRules(lower);
  ASSERT_EQ(prl.size(), 1u);
  EXPECT_EQ(rules.prlSpacingTableCell(prl.front(), 0, 1), 200);
  EXPECT_EQ(rules.prlSpacingTableCell(prl.front(), 1, 0), 150);
  const auto influence = rules.influenceSpacingTableRules(lower);
  ASSERT_EQ(influence.size(), 1u);
  const auto rows = rules.influenceSpacingTableEntries(influence.front());
  ASSERT_EQ(rows.size(), 2u);
  EXPECT_EQ(rows[1].within, 300);
  EXPECT_EQ(rows[1].spacing, 500);
  const auto two_widths = rules.twoWidthsSpacingTableRules(upper);
  ASSERT_EQ(two_widths.size(), 1u);
  EXPECT_EQ(rules.twoWidthsSpacingTableCell(two_widths.front(), 1, 1), 350);
}

TEST_F(LefTechnologyTest, RoundTripsRoutingWidthAndCutAreaCurrentDensityAxes)
{
  LefTechImporter(_source).import(writeInput(R"lef(
LAYER R1 TYPE ROUTING ; DIRECTION HORIZONTAL ; PITCH 0.2 ; WIDTH 0.1 ;
  ACCURRENTDENSITY PEAK 5.25 ;
  ACCURRENTDENSITY RMS FREQUENCY 10 20 ; WIDTH 0.1 0.25 ; TABLEENTRIES 1 2 3 4 ;
  ACCURRENTDENSITY AVERAGE FREQUENCY 20 40 ; TABLEENTRIES 6 7 ;
  DCCURRENTDENSITY AVERAGE WIDTH 0.1 0.2 ; TABLEENTRIES 8 9 ;
END R1
LAYER V1 TYPE CUT ; RESISTANCE 0.125 ;
  ACCURRENTDENSITY RMS 4.75 ;
  ACCURRENTDENSITY PEAK FREQUENCY 10 20 ; CUTAREA 0.01 0.04 ; TABLEENTRIES 11 12 13 14 ;
  ACCURRENTDENSITY AVERAGE FREQUENCY 30 50 ; TABLEENTRIES 15 16 ;
  DCCURRENTDENSITY AVERAGE CUTAREA 0.02 0.05 ; TABLEENTRIES 17 18 ;
END V1
)lef"));
  const auto text = roundTrip();
  EXPECT_NE(text.find("RESISTANCE 0.125 ;"), std::string::npos);
  const auto& routing = _restored.routingLayerStorage();
  const auto wires = routing.currentDensityRules(TechRoutingLayerId{_restored.findLayer("R1").entity()});
  ASSERT_EQ(wires.size(), 4u);
  EXPECT_EQ(routing.rule(wires[0]).scalar, 5.25);
  EXPECT_EQ(routing.rule(wires[1]).widths, (std::vector<int32_t>{100, 250}));
  EXPECT_EQ(routing.currentDensityTableEntry(wires[1], 1, 0), 3);
  EXPECT_EQ(routing.currentDensityAt(wires[2], 40, 0), 7);
  EXPECT_EQ(routing.currentDensityAt(wires[3], 0, 200), 9);
  const auto& cut = _restored.cutLayerStorage();
  const auto vias = cut.currentDensityRules(TechCutLayerId{_restored.findLayer("V1").entity()});
  ASSERT_EQ(vias.size(), 4u);
  EXPECT_EQ(cut.currentDensityRule(vias[0]).scalar, 4.75);
  EXPECT_EQ(cut.currentDensityRule(vias[1]).cut_areas, (std::vector<int64_t>{10000, 40000}));
  EXPECT_EQ(cut.currentDensityTableEntry(vias[1], 0, 1), 12);
  EXPECT_EQ(cut.currentDensityAt(vias[2], 50, 0), 16);
  EXPECT_EQ(cut.currentDensityAt(vias[3], 0, 50000), 18);
}

TEST_F(LefTechnologyTest, RegeneratesRoutingAreaCornerAndMinimumCutQualifiers)
{
  checkSynthesizedProperties(R"lef(
LAYER R1 TYPE ROUTING ; MASK 2 ; DIRECTION VERTICAL ; PITCH 0.2 ; WIDTH 0.1 ;
  PROPERTY LEF58_RECTONLY "RECTONLY EXCEPTNONCOREPINS ;" ;
  PROPERTY LEF58_RIGHTWAYONGRIDONLY "RIGHTWAYONGRIDONLY CHECKMASK ;" ;
  PROPERTY LEF58_AREA "AREA 0.025 MASK 2 EXCEPTMINWIDTH 0.1 EXCEPTEDGELENGTH 0.05 0.2 EXCEPTMINSIZE 0.11 0.12 0.13 0.14 EXCEPTSTEP 0.01 0.02 ;" ;
  PROPERTY LEF58_AREA "AREA 0.01 EXCEPTEDGELENGTH 0.2 RECTWIDTH 0.22 EXCEPTRECTANGLE LAYER TRIM1 OVERLAP 2 ;" ;
  PROPERTY LEF58_CORNERFILLSPACING "CORNERFILLSPACING 0.045 EDGELENGTH 0.1 0.15 ADJACENTEOL 0.2 ;" ;
  PROPERTY LEF58_CORNERSPACING "CORNERSPACING CONVEXCORNER CORNERTOCORNER EXCEPTEOL 0.1 WIDTH 0.08 SPACING 0.1 WIDTH 0.2 SPACING 0.3 ;" ;
  PROPERTY LEF58_CORNERSPACING "CORNERSPACING CONCAVECORNER WIDTH 0.15 SPACING 0.25 ;" ;
  PROPERTY LEF58_MINIMUMCUT "MINIMUMCUT CUTCLASS C1 2 CUTCLASS C2 3 WIDTH 0.2 WITHIN 0.12 FROMBELOW LENGTH 0.5 WITHIN 0.6 SAMEMETALOVERLAP ;" ;
  PROPERTY LEF58_MINIMUMCUT "MINIMUMCUT 4 WIDTH 0.3 FROMABOVE AREA 0.05 WITHIN 0.18 FULLYENCLOSED ;" ;
  PROPERTY LEF58_WIDTHTABLE "WIDTHTABLE 0.1 0.15 0.2 WRONGDIRECTION ORTHOGONAL ;" ;
END R1
)lef");
  const auto& rules = _restored.routingLayerStorage();
  const auto layer = TechRoutingLayerId{_restored.findLayer("R1").entity()};
  const auto areas = rules.lef58AreaRules(layer);
  ASSERT_EQ(areas.size(), 2u);
  EXPECT_EQ(rules.rule(areas[0]).min_area, 25000);
  EXPECT_EQ(rules.rule(areas[0]).except_min_sizes.size(), 2u);
  EXPECT_EQ(rules.rule(areas[1]).trim_layer_name, "TRIM1");
  const auto cuts = rules.lef58MinimumCutRules(layer);
  ASSERT_EQ(cuts.size(), 2u);
  EXPECT_EQ(rules.rule(cuts[0]).cutclasses.size(), 2u);
  EXPECT_EQ(rules.rule(cuts[1]).area, 50000);
}

TEST_F(LefTechnologyTest, RegeneratesRoutingMinimumStepsAndNotchSpacing)
{
  checkSynthesizedProperties(R"lef(
LAYER R1 TYPE ROUTING ; DIRECTION VERTICAL ; PITCH 0.2 ; WIDTH 0.1 ;
  PROPERTY LEF58_MINSTEP "MINSTEP 0.02 INSIDECORNER LENGTHSUM 0.15 MAXEDGES 2 EXCEPTRECTANGLE ;" ;
  PROPERTY LEF58_MINSTEP "MINSTEP 0.03 OUTSIDECORNER MINADJACENTLENGTH 0.04 0.05 CONVEXCORNER EXCEPTWITHIN 0.06 ;" ;
  PROPERTY LEF58_MINSTEP "MINSTEP 0.04 STEP MINADJACENTLENGTH 0.07 CONCAVECORNER ;" ;
  PROPERTY LEF58_MINSTEP "MINSTEP 0.05 THREECONCAVECORNERS CENTERWIDTH 0.08 MINBETWEENLENGTH 0.09 EXCEPTSAMECORNERS ;" ;
  PROPERTY LEF58_MINSTEP "MINSTEP 0.06 NOADJACENTEOL 0.1 EXCEPTADJACENTLENGTH 0.11 MINADJACENTLENGTH 0.12 CONCAVECORNERS NOBETWEENEOL 0.13 ;" ;
  PROPERTY LEF58_SPACING "SPACING 0.09 NOTCHLENGTH 0.18 CONCAVEENDS 0.1 ;" ;
END R1
)lef");
  const auto& rules = _restored.routingLayerStorage();
  const auto layer = TechRoutingLayerId{_restored.findLayer("R1").entity()};
  const auto steps = rules.lef58MinStepRules(layer);
  ASSERT_EQ(steps.size(), 5u);
  EXPECT_EQ(rules.rule(steps[1]).min_adjacent_length2, 50);
  EXPECT_EQ(rules.rule(steps[4]).followup_min_adjacent_length, 120);
  EXPECT_EQ(rules.rule(steps[4]).no_between_eol_width, 130);
}

TEST_F(LefTechnologyTest, RegeneratesEndOfLineSubclausesAndSignedParallelLengths)
{
  checkSynthesizedProperties(R"lef(
LAYER R1 TYPE ROUTING ; DIRECTION HORIZONTAL ; PITCH 0.2 ; WIDTH 0.1 ;
  PROPERTY LEF58_SPACING "SPACING 0.1 ENDOFLINE 0.2 EXACTWIDTH WRONGDIRSPACING 0.11 OPPOSITEWIDTH 0.12 WITHIN 0.13 0.14 SAMEMASK EXCEPTEXACTWIDTH 0.15 0.16 FILLCONCAVECORNER 0.17 ;" ;
  PROPERTY LEF58_SPACING "SPACING 0.11 ENDOFLINE 0.2 WITHIN 0.1 WITHCUT CUTCLASS C1 ABOVE 0.02 ENCLOSUREEND 0.03 WITHIN 0.04 ENDPRLSPACING 0.05 PRL 0.06 ;" ;
  PROPERTY LEF58_SPACING "SPACING 0.12 ENDOFLINE 0.2 WITHIN 0.1 WITHCUT 0.03 ENDTOEND 0.13 0.14 0.15 EXTENSION 0.16 0.17 OTHERENDWIDTH 0.18 ;" ;
  PROPERTY LEF58_SPACING "SPACING 0.13 ENDOFLINE 0.2 WITHIN 0.1 MAXLENGTH 0.25 TWOSIDES EQUALRECTWIDTH PARALLELEDGE SUBTRACTEOLWIDTH 0.1 WITHIN 0.3 PRL -0.04 MINLENGTH 0.05 TWOEDGES SAMEMETAL NONEOLCORNERONLY PARALLELSAMEMASK ;" ;
  PROPERTY LEF58_SPACING "SPACING 0.14 ENDOFLINE 0.2 WITHIN 0.1 MINLENGTH -0.03 PARALLELEDGE 0.08 WITHIN 0.12 ENCLOSECUT ABOVE 0.2 CUTSPACING 0.03 ALLCUTS ;" ;
  PROPERTY LEF58_SPACING "SPACING 0.15 ENDOFLINE 0.2 WITHIN 0.1 ENCLOSECUT 0.2 CUTSPACING 0.04 ;" ;
  PROPERTY LEF58_SPACING "SPACING 0.16 ENDOFLINE 0.2 TOCONCAVECORNER MINLENGTH 0.3 MINADJACENTLENGTH 0.15 0.16 ;" ;
  PROPERTY LEF58_SPACING "SPACING 0.17 ENDOFLINE 0.2 TONOTCHLENGTH 0.23 ;" ;
END R1
)lef");
  const auto& rules = _restored.routingLayerStorage();
  const auto ids = rules.lef58SpacingEolRules(TechRoutingLayerId{_restored.findLayer("R1").entity()});
  ASSERT_EQ(ids.size(), 8u);
  EXPECT_EQ(rules.rule(ids[1]).with_cut_class_name, "C1");
  EXPECT_EQ(rules.rule(ids[3]).parallel_run_length, -40);
  EXPECT_EQ(rules.rule(ids[4]).adjacent_min_length, -30);
  EXPECT_EQ(rules.rule(ids[6]).to_concave_corner_min_adjacent_length2, 160);
}

TEST_F(LefTechnologyTest, DistinguishesNativeAndExtendedParallelRunLengths)
{
  checkSynthesizedProperties(R"lef(
LAYER R1 TYPE ROUTING ; DIRECTION HORIZONTAL ; PITCH 0.2 ; WIDTH 0.1 ;
  SPACINGTABLE PARALLELRUNLENGTH 0 0.4 WIDTH 0.1 0.02 0.04 ;
  PROPERTY LEF58_SPACINGTABLE "SPACINGTABLE PARALLELRUNLENGTH WRONGDIRECTION SAMEMASK EXCEPTEOL 0.08 0 0.4 WIDTH 0.2 0.05 0.09 ;" ;
  PROPERTY LEF58_SPACINGTABLE "SPACINGTABLE PARALLELRUNLENGTH 0 WIDTH 0.1 EXCEPTWITHIN 0.2 0.3 0.03 ;" ;
  PROPERTY LEF58_SPACINGTABLE "SPACINGTABLE PARALLELRUNLENGTH 0 WIDTH 0.1 0.04 SPACINGTABLE INFLUENCE WIDTH 0.12 WITHIN 0.2 SPACING 0.25 ; ;" ;
  PROPERTY LEF58_SPACINGTABLE "SPACINGTABLE JOGTOJOGSPACING 0.1 JOGWIDTH 0.2 SHORTJOGSPACING 0.3 WIDTH 0.4 PARALLEL 0.5 WITHIN 0.6 LONGJOGSPACING 0.7 ;" ;
END R1
)lef");
  const auto& rules = _restored.routingLayerStorage();
  const auto owner = TechRoutingLayerId{_restored.findLayer("R1").entity()};
  const auto tables = rules.prlSpacingTableRules(owner);
  ASSERT_EQ(tables.size(), 4u);
  EXPECT_EQ(rules.prlSpacingTableCell(tables[0], 0, 1), 40);
  EXPECT_EQ(rules.rule(tables[1]).eol_width, 80);
  ASSERT_EQ(rules.prlSpacingTableExceptWithins(tables[2]).size(), 1u);
  EXPECT_EQ(rules.prlSpacingTableExceptWithins(tables[2]).front().high, 300);
  ASSERT_EQ(rules.prlSpacingTableInfluences(tables[3]).size(), 1u);
  EXPECT_EQ(rules.prlSpacingTableInfluences(tables[3]).front().spacing, 250);
}

TEST_F(LefTechnologyTest, DetectsExtendedPrlFromEditedRowsAndStandaloneEolWidth)
{
  _source.globalStorage().setUnits({.flags = TechGlobalUnitsFlag::kHasDatabaseUnitsPerMicron, .database_units_per_micron = 1000});
  const auto layer = _source.createRoutingLayer({.name = "M1"});
  auto& storage = _source.routingLayerStorage();
  const auto id = storage.addPrlSpacingTableRule(layer, {.widths = {100}, .parallel_run_lengths = {0}, .cells = {40}});
  const auto expect_property = [&](std::string_view value) {
    const auto text = exportTech(_source);
    const auto property = "  PROPERTY LEF58_SPACINGTABLE \"" + std::string(value) + "\" ;\n";
    EXPECT_NE(text.find(property), std::string::npos) << text;
    EXPECT_EQ(text.find("  SPACINGTABLE\n"), std::string::npos) << text;
  };
  auto& rule = storage.rule(id);
  EXPECT_NE(exportTech(_source).find("  SPACINGTABLE\n    PARALLELRUNLENGTH 0"), std::string::npos);
  rule.except_withins.push_back({0, 200, 300});
  expect_property("SPACINGTABLE PARALLELRUNLENGTH 0 WIDTH 0.1 EXCEPTWITHIN 0.2 0.3 0.04 ;");
  rule.except_withins.clear();
  rule.influences.push_back({120, 200, 250});
  expect_property("SPACINGTABLE PARALLELRUNLENGTH 0 WIDTH 0.1 0.04 SPACINGTABLE INFLUENCE WIDTH 0.12 WITHIN 0.2 SPACING 0.25 ; ;");
  rule.influences.clear();
  rule.flags = TechRoutingPrlSpacingTableRuleFlag::kHasEolWidth;
  rule.eol_width = 80;
  expect_property("SPACINGTABLE PARALLELRUNLENGTH EXCEPTEOL 0.08 0 WIDTH 0.1 0.04 ;");
}

TEST_F(LefTechnologyTest, PreservesRawPrlPropertyWithoutRequiringATypedTable)
{
  _source.globalStorage().setUnits({.flags = TechGlobalUnitsFlag::kHasDatabaseUnitsPerMicron, .database_units_per_micron = 1000});
  const auto layer = _source.createRoutingLayer({.name = "M1"});
  _source.appendLayerProperty(TechLayerId{layer.entity()}, {"LEF58_SPACINGTABLE", "SPACINGTABLE PARALLELRUNLENGTH 0 WIDTH 0.1 0.04 ;"});
  ASSERT_TRUE(_source.routingLayerStorage().prlSpacingTableRules(layer).empty());
  const auto text = exportTech(_source);
  EXPECT_NE(text.find("LAYER M1\n  TYPE ROUTING ;\n  PROPERTY LEF58_SPACINGTABLE \"SPACINGTABLE PARALLELRUNLENGTH 0 WIDTH 0.1 0.04 ;\" ;\nEND M1\n"),
            std::string::npos) << text;
}

TEST_F(LefTechnologyTest, RoundTripsNativeCutSpacingEnclosuresAndArrayThresholds)
{
  LefTechImporter(_source).import(writeInput(R"lef(
LAYER V0 TYPE CUT ; ARRAYSPACING CUTSPACING 0.02 ARRAYCUTS 2 SPACING 0.04 ; END V0
LAYER V1 TYPE CUT ; WIDTH 0.06 ;
  SPACING 0.04 ; SPACING 0.05 SAMENET PGONLY ; SPACING 0.06 CENTERTOCENTER SAMENET AREA 0.012 ;
  SPACING 0.07 LAYER V0 ; SPACING 0.08 SAMENET LAYER V0 STACK ; SPACING 0.09 PARALLELOVERLAP ;
  SPACING 0.1 ADJACENTCUTS 2 WITHIN 0.3 ; SPACING 0.11 ADJACENTCUTS 3 WITHIN 0.4 EXCEPTSAMEPGNET ;
  ENCLOSURE 0.01 0.02 ; ENCLOSURE ABOVE 0.03 0.04 LENGTH 0.2 ;
  ENCLOSURE BELOW 0.04 0.05 WIDTH 0.06 EXCEPTEXTRACUT 0.07 ; ENCLOSURE ABOVE 0.05 0.06 WIDTH 0.1 ;
  ARRAYSPACING LONGARRAY WIDTH 0.08 CUTSPACING 0.09 ARRAYCUTS 2 SPACING 0.1 ARRAYCUTS 4 SPACING 0.12 ;
  SPACINGTABLE ORTHOGONAL WITHIN 0.3 SPACING 0.2 WITHIN 0.1 SPACING 0.15 ;
END V1
)lef"));
  const auto text = roundTrip();
  EXPECT_NE(text.find("SPACING 0.08 SAMENET LAYER V0 STACK ;"), std::string::npos);
  EXPECT_NE(text.find("SPACING 0.11 ADJACENTCUTS 3 WITHIN 0.4 EXCEPTSAMEPGNET ;"), std::string::npos);
  EXPECT_NE(text.find("ENCLOSURE BELOW 0.04 0.05 WIDTH 0.06 EXCEPTEXTRACUT 0.07 ;"), std::string::npos);
  EXPECT_NE(text.find("ARRAYSPACING LONGARRAY WIDTH 0.08"), std::string::npos);
  const auto& cuts = _restored.cutLayerStorage();
  const auto owner = TechCutLayerId{_restored.findLayer("V1").entity()};
  const auto spacing = cuts.spacingRules(owner);
  ASSERT_EQ(spacing.size(), 8u);
  EXPECT_EQ(cuts.spacingRule(spacing[2]).cut_area, 12000);
  const auto enclosures = cuts.enclosureRules(owner);
  ASSERT_EQ(enclosures.size(), 4u);
  EXPECT_EQ(cuts.enclosureRule(enclosures[1]).min_length, 200);
  const auto& array = cuts.arraySpacingRule(cuts.arraySpacingRule(owner));
  ASSERT_EQ(array.items.size(), 2u);
  EXPECT_EQ(array.items[1].array_cut_count, 4u);
  EXPECT_EQ(array.items[1].spacing, 120);
}

TEST_F(LefTechnologyTest, RegeneratesCutEnclosureExceptionsAndEndOfLineRules)
{
  checkSynthesizedProperties(R"lef(
LAYER V1 TYPE CUT ; WIDTH 0.05 ;
  PROPERTY LEF58_CUTCLASS "CUTCLASS C1 WIDTH 0.05 ;" ;
  PROPERTY LEF58_ENCLOSUREEDGE "ENCLOSUREEDGE CUTCLASS C1 ABOVE 0.02 WIDTH 0.08 PARALLEL 0.09 WITHIN 0.1 EXCEPTEXTRACUT 0.11 EXCEPTTWOEDGES 0.12 ;" ;
  PROPERTY LEF58_ENCLOSUREEDGE "ENCLOSUREEDGE 0.03 WIDTH 0.04 PARALLEL 0.05 WITHIN 0.06 ;" ;
  PROPERTY LEF58_ENCLOSUREEDGE "ENCLOSUREEDGE 0.08 CONVEXCORNERS 0.06 0.04 PARALLEL 0.035 LENGTH 0.02 ;" ;
  PROPERTY LEF58_EOLENCLOSURE "EOLENCLOSURE 0.08 MINEOLWIDTH 0.04 VERTICAL EQUALRECTWIDTH CUTCLASS C1 BELOW 0.01 0.02 PARALLELEDGE 0.03 EXTENSION 0.04 0.05 MINLENGTH 0.06 ALLSIDES ;" ;
  PROPERTY LEF58_EOLSPACING "EOLSPACING 0.01 0.02 CUTCLASS C1 TO C2 0.03 0.04 TO C3 0.05 0.06 ENDWIDTH 0.07 PRL 0.08 ENCLOSURE 0.09 0.1 EXTENSION 0.11 0.12 SPANLENGTH 0.13 ;" ;
  PROPERTY LEF58_ENCLOSURE "ENCLOSURE CUTCLASS C1 ABOVE 0.01 0.02 WIDTH 0.1 INCLUDEABUTTED EXCEPTEXTRACUT 0.03 PRL ;" ;
  PROPERTY LEF58_ENCLOSURE "ENCLOSURE BELOW 0.03 0.04 WIDTH 0.2 EXCEPTEXTRACUT 0.05 NOSHAREDEDGE ;" ;
  PROPERTY LEF58_ENCLOSURE "ENCLOSURE END 0.06 SIDE 0.07 LENGTH 0.08 REDUNDANTCUT 0.09 ;" ;
  PROPERTY LEF58_ENCLOSURE "ENCLOSURE 0.05 0.06 WIDTH 0.1 EXCEPTEXTRACUT 0.03 ;" ;
END V1
LAYER V2 TYPE CUT ; PROPERTY LEF58_EOLENCLOSURE "EOLENCLOSURE 0.2 HORIZONTAL ABOVE LONGEDGEONLY 0.05 ;" ; END V2
LAYER V3 TYPE CUT ; PROPERTY LEF58_EOLENCLOSURE "EOLENCLOSURE 0.3 SHORTEDGEONLY 0.07 ;" ; END V3
)lef");
  const auto& cuts = _restored.cutLayerStorage();
  const auto layer = TechCutLayerId{_restored.findLayer("V1").entity()};
  const auto enclosures = cuts.lef58EnclosureRules(layer);
  ASSERT_EQ(enclosures.size(), 4u);
  EXPECT_EQ(cuts.lef58EnclosureRule(enclosures[2]).redundant_cut_within, 90);
  const auto& eol = cuts.lef58EolEnclosureRule(cuts.lef58EolEnclosureRule(layer));
  EXPECT_EQ(eol.backward_ext, 40);
  EXPECT_EQ(eol.forward_ext, 50);
  const auto& spacing = cuts.lef58EolSpacingRule(cuts.lef58EolSpacingRule(layer));
  ASSERT_EQ(spacing.to_classes.size(), 2u);
  EXPECT_EQ(spacing.to_classes[1].cutclass_name, "C3");
  EXPECT_EQ(spacing.to_classes[1].cut_spacing2, 60);
}

TEST_F(LefTechnologyTest, RegeneratesSparseCutClassTablesWithIndependentAxisEdges)
{
  checkSynthesizedProperties(R"lef(
LAYER V0 TYPE CUT ; END V0
LAYER V1 TYPE CUT ;
  SPACINGTABLE ORTHOGONAL WITHIN 0.1 SPACING 0.15 ;
  PROPERTY LEF58_SPACINGTABLE "SPACINGTABLE ORTHOGONAL WITHIN 0.15 SPACING 0.2 WITHIN 0.25 SPACING 0.3 ;" ;
  PROPERTY LEF58_SPACINGTABLE "SPACINGTABLE DEFAULT 0.1 SAMEMASK SAMENET LAYER V0 NOSTACK PRLFORALIGNEDCUT C1 TO C2 C3 TO C4 PRL -0.01 VERTICAL MAXXY C1 TO C2 0.3 C3 TO C4 -0.02 CUTCLASS C1 SIDE C1 END C2
C3 END 0.1 0.2 - 0.3 0.4 -
C4 0.5 - 0.6 0.7 - 0.8 ;" ;
  PROPERTY LEF58_SPACINGTABLE "SPACINGTABLE SAMEMETAL LAYER V0 PRL 0.05 CUTCLASS C1
C2 SIDE 0.1 0.2 ;" ;
  PROPERTY LEF58_SPACINGTABLE "SPACINGTABLE SAMEVIA CUTCLASS C1
C2 0.2 0.3 ;" ;
END V1
)lef");
  const auto& cuts = _restored.cutLayerStorage();
  const auto layer = TechCutLayerId{_restored.findLayer("V1").entity()};
  EXPECT_EQ(cuts.orthogonalSpacingTableRules(layer).size(), 2u);
  const auto tables = cuts.lef58SpacingTableRules(layer);
  ASSERT_EQ(tables.size(), 3u);
  const auto& table = cuts.lef58SpacingTableRule(tables.front());
  EXPECT_EQ(table.prl, -10);
  ASSERT_EQ(table.prl_entries.size(), 2u);
  EXPECT_EQ(table.prl_entries.back().prl, -20);
  EXPECT_EQ(table.cutclass1_edges, (std::vector<CutClassEdge>{CutClassEdge::kSide, CutClassEdge::kEnd, CutClassEdge::kUnspecified}));
  const auto& first = cuts.lef58SpacingTableCell(tables.front(), 1, 0);
  EXPECT_FALSE(first.has_cut_spacing1);
  EXPECT_EQ(first.cut_spacing2, 300);
  const auto& second = cuts.lef58SpacingTableCell(tables.front(), 0, 1);
  EXPECT_EQ(second.cut_spacing1, 500);
  EXPECT_FALSE(second.has_cut_spacing2);
}

TEST_F(LefTechnologyTest, TreatsOmittedCutEdgeAxesLikeExplicitUnspecifiedEdges)
{
  _source.globalStorage().setUnits({.flags = TechGlobalUnitsFlag::kHasDatabaseUnitsPerMicron, .database_units_per_micron = 1000});
  const auto layer = _source.createCutLayer({.name = "V1"});
  auto& storage = _source.cutLayerStorage();
  TechCutLef58SpacingTableRule table;
  table.cutclass1_names = {"C1"};
  table.cutclass2_names = {"C2"};
  table.cells = {{.cut_spacing1 = 125, .has_cut_spacing1 = true}};
  const auto omitted = storage.addLef58SpacingTableRule(layer, table);
  const auto text = exportTech(_source);
  EXPECT_NE(text.find("  PROPERTY LEF58_SPACINGTABLE \"SPACINGTABLE CUTCLASS C1\nC2 0.125 - ;\" ;\n"), std::string::npos) << text;
  ASSERT_TRUE(storage.destroyLef58SpacingTableRule(omitted));
  table.cutclass1_edges = {CutClassEdge::kUnspecified};
  table.cutclass2_edges = {CutClassEdge::kUnspecified};
  ASSERT_TRUE(storage.addLef58SpacingTableRule(layer, table));
  EXPECT_EQ(exportTech(_source), text);
}

TEST_F(LefTechnologyTest, RequiresCompleteRoutingRulesAndConsumesTheWholeProperty)
{
  constexpr std::string_view layer = "LAYER TEST TYPE ROUTING ; DIRECTION HORIZONTAL ; PITCH 0.2 ; WIDTH 0.1 ;";
  checkPropertyGrammar(layer, "AREA", "AREA ;", "AREA 0.01 ;");
  checkPropertyGrammar(layer, "CORNERFILLSPACING", "CORNERFILLSPACING 0.1 EDGELENGTH 0.2 0.3 ;",
                       "CORNERFILLSPACING 0.1 EDGELENGTH 0.2 0.3 ADJACENTEOL 0.4 ;");
  checkPropertyGrammar(layer, "CORNERSPACING", "CORNERSPACING CONVEXCORNER WIDTH 0.2 ;",
                       "CORNERSPACING CONVEXCORNER WIDTH 0.2 SPACING 0.1 ;");
  checkPropertyGrammar(layer, "MINIMUMCUT", "MINIMUMCUT 2 WIDTH ;", "MINIMUMCUT 2 WIDTH 0.1 ;");
  checkPropertyGrammar(layer, "MINSTEP", "MINSTEP ;", "MINSTEP 0.15 ;");
  checkPropertyGrammar(layer, "SPACING", "SPACING 0.1 NOTCHLENGTH ;", "SPACING 0.1 NOTCHLENGTH 0.2 ;");
  checkPropertyGrammar(layer, "SPACING", "SPACING 0.1 ENDOFLINE ;", "SPACING 0.1 ENDOFLINE 0.2 WITHIN 0.3 ;");
  checkPropertyGrammar(layer, "SPACINGTABLE", "SPACINGTABLE PARALLELRUNLENGTH 0 ;", "SPACINGTABLE PARALLELRUNLENGTH 0 WIDTH 0.1 0.2 ;");
  checkPropertyGrammar(layer, "SPACINGTABLE", "SPACINGTABLE JOGTOJOGSPACING 0.1 ;",
                       "SPACINGTABLE JOGTOJOGSPACING 0.1 JOGWIDTH 0.2 SHORTJOGSPACING 0.3 WIDTH 0.4 PARALLEL 0.5 WITHIN 0.6 LONGJOGSPACING 0.7 ;");
  checkPropertyGrammar(layer, "WIDTHTABLE", "WIDTHTABLE WRONGDIRECTION ;", "WIDTHTABLE 0.1 0.2 WRONGDIRECTION ;");
  expectRejected(std::string(layer) + R"( PROPERTY LEF58_MINIMUMCUT "MINIMUMCUT 2 WIDTH 0.1 FROMABOVE WITHIN 0.3 ;" ; END TEST)",
                 "failed to parse LEF58_MINIMUMCUT");
  expectRejected(std::string(layer) + R"( PROPERTY LEF58_AREA " " ; END TEST)", "failed to parse LEF58_AREA");
  expectRejected(std::string(layer) + R"( PROPERTY LEF58_WIDTHTABLE "WIDTHTABLE inf ;" ; END TEST)", "must be finite");
  expectRejected(std::string(layer) + R"( PROPERTY LEF58_WIDTHTABLE "WIDTHTABLE 1e307 ;" ; END TEST)", "outside int32 DBU range");
  checkPropertyGrammar(layer, "AREA", "AREA unknown", "AREA 0.25");
  checkPropertyGrammar(layer, "SPACING", "SPACING 0.1 ENDOFLINE 0.2 ENDTOEND ;", "SPACING 0.1 ENDOFLINE 0.2 ENDTOEND 0.3 ;");
  checkPropertyGrammar(layer, "SPACING", "SPACING ENDOFLINE 0.2 TOCONCAVECORNER ;", "SPACING 0.1 ENDOFLINE 0.2 TOCONCAVECORNER ;");
}

TEST_F(LefTechnologyTest, RequiresCompleteCutRulesAndRejectsExtraFieldsAfterAValidRule)
{
  constexpr std::string_view layer = "LAYER TEST TYPE CUT ;";
  checkPropertyGrammar(layer, "CUTCLASS", "CUTCLASS C WIDTH ;", "CUTCLASS C WIDTH 0.1 ;");
  checkPropertyGrammar(layer, "ENCLOSURE", "ENCLOSURE ABOVE WIDTH ;", "ENCLOSURE ABOVE 0.01 0.02 ;");
  checkPropertyGrammar(layer, "ENCLOSUREEDGE", "ENCLOSUREEDGE 0.01 WIDTH 0.1 ;",
                       "ENCLOSUREEDGE 0.01 WIDTH 0.1 PARALLEL 0.2 WITHIN 0.3 ;");
  checkPropertyGrammar(layer, "EOLENCLOSURE", "EOLENCLOSURE 0.1 LONGEDGEONLY ;", "EOLENCLOSURE 0.1 LONGEDGEONLY 0.2 ;");
  checkPropertyGrammar(layer, "EOLSPACING", "EOLSPACING 0.1 0.2 ENDWIDTH 0.3 ;",
                       "EOLSPACING 0.1 0.2 ENDWIDTH 0.3 PRL 0.4 ENCLOSURE 0.5 0.6 EXTENSION 0.7 0.8 SPANLENGTH 0.9 ;");
  checkPropertyGrammar(layer, "SPACINGTABLE", "SPACINGTABLE ORTHOGONAL WITHIN 0.1 ;", "SPACINGTABLE ORTHOGONAL WITHIN 0.1 SPACING 0.2 ;");
  checkPropertyGrammar(layer, "SPACINGTABLE", "SPACINGTABLE CUTCLASS C1 ;", "SPACINGTABLE CUTCLASS C1\nC2 0.1 0.2 ;");
  expectRejected(R"(LAYER TEST TYPE CUT ; PROPERTY LEF58_EOLENCLOSURE "EOLENCLOSURE 0.1 0.01 0.02 PARALLELEDGE 0.03 0.04 ;" ; END TEST)",
                 "EXTENSION requires two values");
  expectRejected(R"(LAYER TEST TYPE CUT ; PROPERTY LEF58_EOLENCLOSURE "EOLENCLOSURE 0.1 LONGEDGEONLY 0.2 ;" ;
                      PROPERTY LEF58_EOLENCLOSURE "EOLENCLOSURE 0.3 SHORTEDGEONLY 0.4 ;" ; END TEST)", "duplicate LEF58_EOLENCLOSURE");
  expectRejected(R"(LAYER TEST TYPE CUT ;
    PROPERTY LEF58_EOLSPACING "EOLSPACING 0.1 0.2 ENDWIDTH 0.3 PRL 0.4 ENCLOSURE 0.5 0.6 EXTENSION 0.7 0.8 SPANLENGTH 0.9 ;" ;
    PROPERTY LEF58_EOLSPACING "EOLSPACING 0.2 0.3 ENDWIDTH 0.4 PRL 0.5 ENCLOSURE 0.6 0.7 EXTENSION 0.8 0.9 SPANLENGTH 1 ;" ;
    END TEST)", "duplicate LEF58_EOLSPACING");
}

TEST_F(LefTechnologyTest, DistinguishesMalformedUnknownAndConflictingLef58Types)
{
  expectRejected("LAYER V1 TYPE CUT ; MASK 0 ; END V1", "MASK must be positive");
  expectRejected(R"(LAYER V1 TYPE CUT ; PROPERTY lef58_type "TYPE ;" ; END V1)", "failed to parse LEF58_TYPE");
  expectRejected(R"(LAYER V1 TYPE CUT ; PROPERTY lef58_type "TYPE TSV ; EXTRA ;" ; END V1)", "failed to parse LEF58_TYPE");
  expectRejected(R"(LAYER V1 TYPE CUT ; PROPERTY lef58_type "TYPE UNKNOWN ;" ; END V1)", "unsupported LEF58_TYPE UNKNOWN");
  expectRejected(R"(LAYER V1 TYPE CUT ; PROPERTY LEF58_TYPE "TYPE TSV ;" ; PROPERTY lef58_type "TYPE MIMCAP ;" ; END V1)",
                 "conflicting LEF58_TYPE");
  LefTechImporter(_source).import(writeInput(R"lef(
LAYER AREA1 TYPE MASTERSLICE ; PROPERTY lef58_type "TYPE REGION ;" ; END AREA1
LAYER AREA2 TYPE OVERLAP ; PROPERTY lef58_type "TYPE RCBLOCKAGE ;" ; END AREA2
LAYER AREA3 TYPE OVERLAP ; PROPERTY lef58_type "TYPE ABUTFILLER ;" ; END AREA3
LAYER AREA4 TYPE OVERLAP ; PROPERTY lef58_type "TYPE ABUTLOGIC ;" ; END AREA4
)lef"));
  const auto region = _source.findLayer("AREA1");
  EXPECT_EQ(_source.layerInfo(region).lef58_type, TechLef58LayerType::kRegion);
  EXPECT_EQ(_source.mastersliceLayerStorage().mastersliceLayer(TechMastersliceLayerId{region.entity()}).subtype, TechMastersliceType::kRegion);
  EXPECT_EQ(_source.layerInfo(_source.findLayer("AREA2")).lef58_type, TechLef58LayerType::kRcBlockage);
  EXPECT_EQ(_source.layerInfo(_source.findLayer("AREA3")).lef58_type, TechLef58LayerType::kAbutFiller);
  EXPECT_EQ(_source.layerInfo(_source.findLayer("AREA4")).lef58_type, TechLef58LayerType::kAbutLogic);
}

TEST_F(LefTechnologyTest, AttachesLegacyLengthFactorToNewOrExistingDefaultOxide)
{
  LefTechImporter(_source).import(writeInput(R"lef(
LAYER R1 TYPE ROUTING ; DIRECTION HORIZONTAL ; PITCH 0.2 ; WIDTH 0.1 ; ANTENNALENGTHFACTOR 0.5 ; END R1
LAYER R2 TYPE ROUTING ; DIRECTION VERTICAL ; PITCH 0.2 ; WIDTH 0.1 ; ANTENNAAREAFACTOR 1.5 ; ANTENNALENGTHFACTOR 0.75 ; END R2
)lef", kUnits, "legacy.lef", "5.3"));
  const AntennaService antennas(_source);
  const auto* first = antennas.layerAntennaModel(_source.findLayer("R1"), "OXIDE1");
  ASSERT_NE(first, nullptr);
  ASSERT_EQ(first->values.size(), 1u);
  EXPECT_EQ(first->values.front().metric, AntennaMetric::kLengthFactor);
  EXPECT_EQ(first->values.front().value, 0.5);
  const auto* second = antennas.layerAntennaModel(_source.findLayer("R2"), "OXIDE1");
  ASSERT_NE(second, nullptr);
  ASSERT_EQ(second->values.size(), 2u);
  EXPECT_EQ(second->values.front().metric, AntennaMetric::kAreaFactor);
  EXPECT_EQ(second->values.front().value, 1.5);
  EXPECT_EQ(second->values.back().metric, AntennaMetric::kLengthFactor);
  EXPECT_EQ(second->values.back().value, 0.75);
  EXPECT_NE(exportTech(_source).find("ANTENNALENGTHFACTOR 0.75 ;"), std::string::npos);
}

TEST_F(LefTechnologyTest, KeepsLegacyLengthFactorSeparateFromExplicitSecondOxide)
{
  LefTechImporter(_source).import(writeInput(R"lef(
LAYER R1 TYPE ROUTING ; DIRECTION HORIZONTAL ; PITCH 0.2 ; WIDTH 0.1 ;
  ANTENNAMODEL OXIDE2 ; ANTENNAAREAFACTOR 1.5 ; ANTENNALENGTHFACTOR 0.75 ;
END R1
)lef", kUnits, "legacy-oxide.lef", "5.3.1"));
  const AntennaService antennas(_source);
  const auto layer = _source.findLayer("R1");
  const auto* first = antennas.layerAntennaModel(layer, "OXIDE1");
  ASSERT_NE(first, nullptr);
  ASSERT_EQ(first->values.size(), 1u);
  EXPECT_EQ(first->values.front().metric, AntennaMetric::kLengthFactor);
  EXPECT_EQ(first->values.front().value, 0.75);
  const auto* second = antennas.layerAntennaModel(layer, "OXIDE2");
  ASSERT_NE(second, nullptr);
  ASSERT_EQ(second->values.size(), 1u);
  EXPECT_EQ(second->values.front().metric, AntennaMetric::kAreaFactor);
  EXPECT_EQ(second->values.front().value, 1.5);
}

TEST_F(LefTechnologyTest, RejectsMalformedCutPropertiesAndBindsNoLayersBeforeRetry)
{
  for (const auto* orientation : {"VERTICAL", "ORIENT", "ORIENT DIAGONAL", "ORIENT HORIZONTAL VERTICAL"}) {
    expectRejected(std::string("LAYER V1 TYPE CUT ; PROPERTY LEF58_CUTCLASS \"CUTCLASS C1 WIDTH 0.05 ") + orientation + " ;\" ; END V1",
                   "failed to parse LEF58_CUTCLASS");
  }
  expectRejected(R"(LAYER V1 TYPE CUT ; PROPERTY LEF58_CUTCLASS "CUTCLASS C1 WIDTH 0.05 CUTS 0 ;" ; END V1)", "CUTS must be positive");
  expectRejected(R"(LAYER V1 TYPE CUT ; PROPERTY LEF58_ENCLOSURE "ENCLOSURE 0.05 PRL ;" ; END V1)", "requires EXCEPTEXTRACUT");
  expectRejected(R"(LAYER V1 TYPE CUT ; PROPERTY LEF58_EOLENCLOSURE "EOLENCLOSURE 0.1 0.2 EXTENSION 0.3 ;" ; END V1)",
                 "EXTENSION requires two values");
  expectRejected(R"(LAYER V1 TYPE CUT ; PROPERTY LEF58_SPACINGTABLE "SPACINGTABLE ORTHOGONAL WITHIN 0.1 SPACING 0.2" ; END V1)",
                 "unterminated LEF58_SPACINGTABLE");
  expectRejected(R"(LAYER V1 TYPE CUT ; PROPERTY LEF58_SPACINGTABLE "SPACINGTABLE PRL 3000000 CUTCLASS C1
C2 0.1 0.2 ;" ; END V1)",
                 "outside int32 DBU range");
  LefTechImporter(_source).import(writeInput(kStack));
  EXPECT_EQ(_source.layerSequence().size(), 3u);
}

TEST_F(LefTechnologyTest, RejectsInconsistentCutEnclosureFlags)
{
  LefTechImporter(_source).import(writeInput(kStack));
  const auto layer = TechCutLayerId{_source.findLayer("V1").entity()};
  auto& cuts = _source.cutLayerStorage();
  const auto native = cuts.addEnclosureRule(layer, {.flags = TechCutEnclosureRuleFlag::kHasMinWidth | TechCutEnclosureRuleFlag::kExceptExtraCut,
                                                    .overhang1 = 10, .overhang2 = 20, .min_width = 50});
  EXPECT_THROW(exportTech(_source), std::logic_error);
  ASSERT_TRUE(cuts.destroyEnclosureRule(native));

  TechCutLef58EnclosureRule enclosure;
  enclosure.flags = TechCutLef58EnclosureRuleFlag::kHasOverhang2;
  enclosure.overhang2 = 20;
  const auto id = cuts.addLef58EnclosureRule(layer, enclosure);
  EXPECT_THROW(exportTech(_source), std::logic_error);
  auto& rule = cuts.lef58EnclosureRule(id);
  rule.flags = TechCutLef58EnclosureRuleFlag::kExceptExtraCut;
  EXPECT_THROW(exportTech(_source), std::logic_error);
  rule.flags |= TechCutLef58EnclosureRuleFlag::kHasCutWithin | TechCutLef58EnclosureRuleFlag::kPrl | TechCutLef58EnclosureRuleFlag::kNoSharedEdge;
  EXPECT_THROW(exportTech(_source), std::logic_error);
}

TEST_F(LefTechnologyTest, MergesIdenticalGlobalsAndRejectsEveryConflictingUnit)
{
  constexpr std::string_view units = R"lef(UNITS
  TIME NANOSECONDS 1 ;
  CAPACITANCE PICOFARADS 2 ;
  RESISTANCE OHMS 3 ;
  POWER MILLIWATTS 4 ;
  CURRENT MILLIAMPS 5 ;
  VOLTAGE VOLTS 6 ;
  DATABASE MICRONS 1000 ;
  FREQUENCY MEGAHERTZ 8 ;
END UNITS
)lef";
  constexpr std::string_view globals = "USEMINSPACING OBS ON ;\nMANUFACTURINGGRID 0.005 ;\n";
  const auto base = writeInput(globals, units, "base.lef");
  const auto reject = [&](std::string_view statements, std::string_view other_units) {
    SCOPED_TRACE(statements);
    SCOPED_TRACE(other_units);
    const std::array files{base, writeInput(statements, other_units)};
    EXPECT_THROW(LefTechImporter(_source).import(files), std::runtime_error);
    EXPECT_FALSE(_source.globalStorage().hasUnits());
    EXPECT_FALSE(_source.globalStorage().hasManufacturingGrid());
    EXPECT_FALSE(_source.globalStorage().hasUseMinSpacingObs());
  };
  reject(globals, kUnits);
  for (const std::string_view field : {"1 ;", "2 ;", "3 ;", "4 ;", "5 ;", "6 ;", "1000 ;", "8 ;"}) {
    std::string modified(units);
    modified.replace(modified.find(field), field.size(), "2000 ;");
    reject(globals, modified);
  }
  reject("MANUFACTURINGGRID 0.01 ;", units);
  reject("USEMINSPACING OBS OFF ;", units);

  const std::array files{base, writeInput(std::string(globals) + std::string(kStack) + "MAXVIASTACK 2 RANGE M1 M2 ;", units)};
  LefTechImporter(_source).import(files);
  const auto text = roundTrip();
  EXPECT_NE(text.find(units), std::string::npos);
  EXPECT_NE(text.find("MAXVIASTACK 2 RANGE M1 M2 ;"), std::string::npos);
  const auto& settings = _restored.globalStorage();
  EXPECT_EQ(settings.getManufacturingGrid().value, 5);
  EXPECT_TRUE(settings.getUseMinSpacingObs());
  const auto& stack = settings.getMaxViaStack();
  EXPECT_EQ(stack.max_stack_count, 2u);
  EXPECT_EQ(stack.bottom_layer.entity(), _restored.findLayer("M1").entity());
  EXPECT_EQ(stack.top_layer.entity(), _restored.findLayer("M2").entity());
}

TEST_F(LefTechnologyTest, ValidatesStackBoundsBeforePublishingLayerReferences)
{
  for (const auto* range : {"ABSENT M2", "M1 ABSENT", "V1 M2", "M1 V1"}) {
    expectRejected(std::string(kStack) + "MAXVIASTACK 2 RANGE " + range + " ;", "requires two ROUTING layers");
  }
  expectRejected(std::string(kStack) + "MAXVIASTACK 2 RANGE M2 M1 ;", "must precede");
  expectRejected(std::string(kStack) + "MAXVIASTACK 2 RANGE M1 M1 ;", "must precede");
  expectRejected(std::string(kStack) + "MAXVIASTACK 0 ;", "must be positive");

  const auto first = writeInput(std::string(kStack) + "MAXVIASTACK 2 ;", kUnits, "base.lef");
  for (const auto* extra : {"MAXVIASTACK 3 ;", "MAXVIASTACK 2 RANGE M1 M2 ;"}) {
    const std::array files{first, writeInput(std::string("LAYER V2 TYPE CUT ; END V2\n") + extra)};
    EXPECT_THROW(LefTechImporter(_source).import(files), std::runtime_error);
    EXPECT_FALSE(_source.globalStorage().hasMaxViaStack());
    EXPECT_TRUE(_source.layerSequence().empty());
  }
  const std::array files{first, writeInput("LAYER V2 TYPE CUT ; END V2\nMAXVIASTACK 2 ;")};
  LefTechImporter(_source).import(files);
  EXPECT_NE(roundTrip().find("MAXVIASTACK 2 ;"), std::string::npos);
  EXPECT_EQ(_restored.globalStorage().getMaxViaStack().flags, 0u);
}

TEST_F(LefTechnologyTest, ValidatesUnitGridWidthAndAreaBeforeCommittingLayers)
{
  expectRejected(kStack, "requires UNITS DATABASE MICRONS", {});
  expectRejected(kStack, "requires UNITS DATABASE MICRONS", "UNITS TIME NANOSECONDS 1 ; END UNITS\n");
  expectRejected({}, "TIME NANOSECONDS must be positive", "UNITS TIME NANOSECONDS 0 ; END UNITS\n");
  expectRejected({}, "outside int32 range", "UNITS TIME NANOSECONDS 0.1 ; END UNITS\n");
  expectRejected({}, "outside int32 range", "UNITS FREQUENCY MEGAHERTZ 3e9 ; END UNITS\n");
  expectRejected({}, "FREQUENCY MEGAHERTZ must be positive", "UNITS FREQUENCY MEGAHERTZ 1e400 ; END UNITS\n");
  expectRejected("MANUFACTURINGGRID 0 ;", "must be positive");
  expectRejected("MANUFACTURINGGRID 0.0001 ;", "rounds to zero DBU");
  expectRejected("LAYER PI TYPE IMPLANT ; WIDTH 0.0001 ; END PI", "WIDTH rounds to zero DBU");
  expectRejected("LAYER PI TYPE IMPLANT ; SPACING 0.0001 ; END PI", "SPACING rounds to zero DBU");
  expectRejected("LAYER PI TYPE IMPLANT ; SPACING 0.01 LAYER PI ; END PI", "must differ from its owner");
  for (const auto* peer : {"M1", "MISSING"}) {
    expectRejected(std::string(kStack) + "LAYER PI TYPE IMPLANT ; SPACING 0.01 LAYER " + peer + " ; END PI", "missing or non-IMPLANT");
  }
  expectRejected(std::string(kStack) + "LAYER M1 TYPE CUT ; END M1", "duplicate LEF LAYER");
  expectRejected("LAYER V1 TYPE CUT ; WIDTH -0.1 ; END V1", "must be non-negative");
  expectRejected("LAYER V1 TYPE CUT ; WIDTH 3000000 ; END V1", "outside int32 DBU range");
  expectRejected("LAYER M1 TYPE ROUTING ; DIRECTION VERTICAL ; WIDTH 0.1 ; PITCH 0.2 ; AREA -0.1 ; END M1", "must be non-negative");
  expectRejected("LAYER M1 TYPE ROUTING ; DIRECTION VERTICAL ; WIDTH 0.1 ; PITCH 0.2 ; AREA 1e14 ; END M1", "outside int64 DBU area range");
}

TEST_F(LefTechnologyTest, RejectsInvalidPathsReuseAndPopulatedTargets)
{
  LefTechImporter importer(_source);
  EXPECT_THROW(importer.import(std::span<const fs::path>{}), std::invalid_argument);
  const auto good = writeInput(kStack);
  EXPECT_THROW(importer.import(good), std::logic_error);
  EXPECT_THROW(LefTechImporter(_source).import(fs::path{}), std::invalid_argument);
  EXPECT_THROW(LefTechImporter(_source).import(_directory / "absent.lef"), std::runtime_error);
  LefTechImporter(_source).import(good);
  const auto text = exportTech(_source);
  EXPECT_THROW(LefTechImporter(_source).import(good), std::logic_error);
  EXPECT_EQ(exportTech(_source), text);
  auto& globals = _restored.globalStorage();
  globals.setUnits({.flags = TechGlobalUnitsFlag::kHasDatabaseUnitsPerMicron, .database_units_per_micron = 2000});
  EXPECT_THROW(LefTechImporter(_restored).import(good), std::logic_error);
  EXPECT_EQ(globals.getUnits().database_units_per_micron, 2000);
  globals.removeUnits();
  globals.setManufacturingGrid(15);
  EXPECT_THROW(LefTechImporter(_restored).import(good), std::logic_error);
  globals.removeManufacturingGrid();
  globals.setUseMinSpacingObs(false);
  EXPECT_THROW(LefTechImporter(_restored).import(good), std::logic_error);
  globals.removeUseMinSpacingObs();
  globals.setUseMinSpacingPin(true);
  EXPECT_THROW(LefTechImporter(_restored).import(good), std::logic_error);
  globals.removeUseMinSpacingPin();
  globals.setMaxViaStack({.max_stack_count = 3, .bottom_layer = {}, .top_layer = {}});
  EXPECT_THROW(LefTechImporter(_restored).import(good), std::logic_error);
  EXPECT_EQ(globals.getMaxViaStack().max_stack_count, 3u);
}

TEST_F(LefTechnologyTest, ReportsOutputAndUnrepresentableGlobalErrors)
{
  EXPECT_THROW(exportTech(_source), std::logic_error);
  _source.globalStorage().setUnits({.flags = TechGlobalUnitsFlag::kHasOhms, .ohms = 100});
  EXPECT_THROW(exportTech(_source), std::logic_error);
  LefTechImporter(_restored).import(writeInput(kStack));
  EXPECT_THROW(LefTechExporter::write(_directory / "absent" / "out.lef", _restored), std::runtime_error);
  std::ostringstream failed;
  failed.setstate(std::ios::badbit);
  EXPECT_THROW(LefTechExporter::write(failed, _restored), std::runtime_error);
  _restored.globalStorage().setMaxViaStack({.flags = TechMaxViaStackFlag::kNoSingle, .max_stack_count = 1, .bottom_layer = {}, .top_layer = {}});
  EXPECT_THROW(exportTech(_restored), std::logic_error);
}

TEST(LefTechnologyFormatTest, RejectsRestoredZeroDatabaseUnitsBeforeWritingAndRetriesAfterRepair)
{
  TechStore tech;
  tech.techRegistry().registry().emplace<TechGlobalUnits>(
      tech.techRootId().entity(), TechGlobalUnits{.flags = TechGlobalUnitsFlag::kHasDatabaseUnitsPerMicron, .database_units_per_micron = 0});
  std::ostringstream output;
  EXPECT_THROW(LefTechExporter::write(output, tech), std::logic_error);
  EXPECT_TRUE(output.view().empty());

  tech.globalStorage().setUnits({.flags = TechGlobalUnitsFlag::kHasDatabaseUnitsPerMicron, .database_units_per_micron = 1000});
  LefTechExporter::write(output, tech);
  EXPECT_NE(output.view().find("DATABASE MICRONS 1000 ;"), std::string_view::npos);
  EXPECT_TRUE(output.view().ends_with("END LIBRARY\n"));
}

TEST(LefTechnologyFormatTest, PreservesSignedDatabaseDistancesAndEscapesQuotedProperties)
{
  EXPECT_EQ(lef_export_detail::distance(std::numeric_limits<int64_t>::min(), 1000), "-9223372036854775.808");
  EXPECT_EQ(lef_export_detail::distance(1, 2), "0.5");
  EXPECT_EQ(lef_export_detail::distance(1, 3), "0.333333333333333333");
  EXPECT_EQ(lef_export_detail::area(1, 2000), "0.00000025");
  EXPECT_THROW(static_cast<void>(lef_export_detail::distance(1, 0)), std::invalid_argument);
  EXPECT_THROW(static_cast<void>(lef_export_detail::area(1, -1)), std::invalid_argument);
  EXPECT_THROW(static_cast<void>(lef_export_detail::number(std::numeric_limits<double>::infinity())), std::invalid_argument);
  EXPECT_THROW(static_cast<void>(lef_export_detail::number(std::numeric_limits<double>::quiet_NaN())), std::invalid_argument);
  std::ostringstream output;
  lef_export_detail::writeQuoted(output, R"(a"b\c)");
  EXPECT_EQ(output.str(), R"("a\"b\\c")");
}

TEST_F(LefTechnologyTest, OrdersFixedViaShapesAndOrdinaryRuleCandidatesByProcessLayer)
{
  LefTechImporter(_source).import(writeInput(std::string(kStack) + R"lef(
VIA VZ DEFAULT
  RESISTANCE 0.125 ;
  LAYER M2 ; RECT -0.05 -0.06 0.05 0.06 ;
  LAYER V1 ; POLYGON -0.02 -0.02 0.02 -0.02 0.02 0.02 -0.02 0.02 ;
  LAYER M1 ; RECT -0.07 -0.03 0.07 0.03 ;
  LAYER M1 ; RECT -0.02 -0.04 0.02 0.04 ;
  LAYER V1 ; RECT 0.1 0.1 0.14 0.14 ;
  PROPERTY NOTE "multi-cut" ;
END VZ
VIA VA
  LAYER M1 ; RECT -0.05 -0.05 0.05 0.05 ;
  LAYER V1 ; RECT -0.02 -0.02 0.02 0.02 ;
  LAYER M2 ; RECT -0.06 -0.06 0.06 0.06 ;
END VA
VIARULE Z_RULE
  LAYER M2 ; DIRECTION VERTICAL ; WIDTH 0.1 TO 0.4 ;
  LAYER M1 ; DIRECTION HORIZONTAL ; WIDTH 0.08 TO 0.5 ;
  VIA VZ ; VIA VA ; PROPERTY PURPOSE "clock" ;
END Z_RULE
VIARULE A_RULE
  LAYER M1 ; DIRECTION HORIZONTAL ;
  LAYER M2 ; DIRECTION VERTICAL ;
  VIA VA ;
END A_RULE
)lef"));
  const auto text = roundTrip();
  EXPECT_LT(text.find("VIA VA\n"), text.find("VIA VZ DEFAULT\n"));
  EXPECT_LT(text.find("VIARULE A_RULE\n"), text.find("VIARULE Z_RULE\n"));
  const auto& vias = _restored.viaMasterStorage();
  const auto via = vias.findViaMaster("VZ");
  ASSERT_TRUE(via);
  EXPECT_EQ(vias.viaMaster(via).resistance, 0.125);
  ASSERT_EQ(vias.viaMaster(via).properties.size(), 1u);
  EXPECT_EQ(vias.viaMaster(via).properties[0].value, "multi-cut");
  const auto& geometry = vias.geometry(via);
  EXPECT_EQ(geometry.bottom_layer.layer(), _restored.findLayer("M1"));
  EXPECT_EQ(geometry.bottom_geometry.rects, (std::vector<Rect>{{-70, -30, 70, 30}, {-20, -40, 20, 40}}));
  EXPECT_EQ(geometry.cut_geometry.rects, (std::vector<Rect>{{100, 100, 140, 140}}));
  ASSERT_EQ(geometry.cut_geometry.polygons.size(), 1u);
  EXPECT_EQ(geometry.cut_geometry.polygons.front().points, (std::vector<Point>{{-20, -20}, {20, -20}, {20, 20}, {-20, 20}}));
  auto& rules = _restored.viaRuleStorage();
  const auto rule = rules.findViaRule("Z_RULE");
  ASSERT_TRUE(rule);
  EXPECT_EQ(rules.lowerLayer(rule).direction, RoutingDirection::kHorizontal);
  EXPECT_EQ(rules.lowerLayer(rule).min_width, 80);
  EXPECT_EQ(rules.upperLayer(rule).max_width, 400);
  ASSERT_EQ(rules.candidates(rule).size(), 2u);
  EXPECT_EQ(rules.candidates(rule)[0], via);
  EXPECT_EQ(rules.candidates(rule)[1], vias.findViaMaster("VA"));
  ASSERT_EQ(rules.properties(rule).size(), 1u);
  EXPECT_EQ(rules.properties(rule)[0].value, "clock");
  rules.upperLayer(rule).direction = RoutingDirection::kUnknown;
  EXPECT_THROW(exportTech(_restored), std::invalid_argument);
}

constexpr std::string_view kGenerate = R"lef(
VIARULE GEN12 GENERATE DEFAULT
  LAYER M2 ; ENCLOSURE 0.005 0.006 ; WIDTH 0.1 TO 1 ;
  LAYER M1 ; ENCLOSURE 0.003 0.004 ;
  LAYER V1 ; RECT -0.005 -0.006 0.005 0.006 ; SPACING 0.03 BY 0.034 ; RESISTANCE 0.5 ;
  PROPERTY PURPOSE "array" ;
END GEN12
)lef";

TEST_F(LefTechnologyTest, MaterializesGeneratedViaPatternsOffsetsAndMastersliceConductors)
{
  const auto input = std::string("LAYER BASE TYPE MASTERSLICE ; END BASE\nLAYER CONTACT TYPE CUT ; END CONTACT\n")
                     + std::string(kStack) + std::string(kGenerate) + R"lef(
VIARULE CONTACT_GEN GENERATE
  LAYER BASE ; ENCLOSURE 0.01 0.02 ;
  LAYER M1 ; ENCLOSURE 0.03 0.04 ;
  LAYER CONTACT ; RECT -0.02 -0.02 0.02 0.02 ;
END CONTACT_GEN
VIA VIA_ARRAY
  VIARULE GEN12 ; CUTSIZE 0.01 0.012 ; LAYERS M1 V1 M2 ; CUTSPACING 0.02 0.022 ; ENCLOSURE 0.003 0.004 0.005 0.006 ;
  ROWCOL 2 3 ; ORIGIN 0.007 -0.008 ; OFFSET 0.009 0.01 -0.011 -0.012 ; PATTERN 1_80_1_60_MR ;
END VIA_ARRAY
VIA BASE_CONTACT
  VIARULE CONTACT_GEN ; CUTSIZE 0.04 0.04 ; LAYERS BASE CONTACT M1 ; CUTSPACING 0.01 0.01 ; ENCLOSURE 0.01 0.02 0.03 0.04 ;
END BASE_CONTACT
)lef";
  LefTechImporter(_source).import(writeInput(input));
  const auto text = roundTrip();
  EXPECT_LT(text.find("VIARULE CONTACT_GEN GENERATE"), text.find("VIARULE GEN12 GENERATE DEFAULT"));
  EXPECT_LT(text.find("VIA BASE_CONTACT\n"), text.find("VIA VIA_ARRAY\n"));
  EXPECT_NE(text.find("OFFSET 0.009 0.01 -0.011 -0.012 ;"), std::string::npos);
  const auto& rules = _restored.viaRuleGenerateStorage();
  const auto rule = rules.findViaRuleGenerate("GEN12");
  ASSERT_TRUE(rule);
  EXPECT_TRUE(rules.viaRuleGenerate(rule).isDefault());
  EXPECT_EQ(rules.bottomLayer(rule).layer.layer(), _restored.findLayer("M1"));
  EXPECT_EQ(rules.topLayer(rule).min_width, 100);
  EXPECT_EQ(rules.cutLayer(rule).spacing_y, 34);
  EXPECT_EQ(rules.cutLayer(rule).resistance_per_cut, 0.5);
  auto& vias = _restored.viaMasterStorage();
  const auto contact = vias.findViaMaster("BASE_CONTACT");
  ASSERT_TRUE(contact);
  EXPECT_EQ(vias.geometry(contact).bottom_layer.kind, TechConductorLayerKind::kMasterslice);
  EXPECT_EQ(vias.geometry(contact).cut_geometry.rects, (std::vector<Rect>{{-20, -20, 20, 20}}));
  const auto array = vias.findViaMaster("VIA_ARRAY");
  ASSERT_TRUE(array);
  auto& generated = vias.generatedViaMaster(array);
  EXPECT_EQ(generated.via_rule_generate, rule);
  EXPECT_EQ(generated.pattern, "1_80_1_60_MR");
  EXPECT_EQ(generated.origin_y, -8);
  EXPECT_EQ(vias.geometry(array).cut_geometry.rects, (std::vector<Rect>{{-28, -31, -18, -19}, {2, 3, 12, 15}, {32, 3, 42, 15}}));
  generated.pattern.clear();
  EXPECT_THROW(exportTech(_restored), std::logic_error);
  generated.pattern = "1_80_1_60_MR";
  generated.via_rule_generate = {};
  EXPECT_THROW(exportTech(_restored), std::logic_error);
}

TEST_F(LefTechnologyTest, PreservesNonDefaultRuleOwnershipReferencesAndViaFormulas)
{
  const auto input = std::string(kStack) + std::string(kGenerate) + R"lef(
VIA GENERIC
  LAYER M1 ; RECT -0.05 -0.05 0.05 0.05 ;
  LAYER V1 ; RECT -0.02 -0.02 0.02 0.02 ;
  LAYER M2 ; RECT -0.06 -0.06 0.06 0.06 ;
END GENERIC
NONDEFAULTRULE WIDE
  HARDSPACING ;
  LAYER M1 WIDTH 0.2 ; DIAGWIDTH 0.25 ; SPACING 0.22 ; WIREEXTENSION 0.15 ; END M1
  VIA LOCAL DEFAULT
    LAYER M1 ; RECT -0.08 -0.08 0.08 0.08 ;
    LAYER V1 ; RECT -0.03 -0.03 0.03 0.03 ;
    LAYER M2 ; RECT -0.09 -0.09 0.09 0.09 ;
  END LOCAL
  VIA ARRAY_LOCAL
    VIARULE GEN12 ; CUTSIZE 0.01 0.012 ; LAYERS M1 V1 M2 ; CUTSPACING 0.02 0.022 ; ENCLOSURE 0.003 0.004 0.005 0.006 ;
    ROWCOL 1 2 ;
  END ARRAY_LOCAL
  USEVIA LOCAL ; USEVIA GENERIC ; USEVIARULE GEN12 ; MINCUTS V1 2 ; PROPERTY OWNER "supply" ;
END WIDE
NONDEFAULTRULE CLOCK_WIRE
  LAYER M2 WIDTH 0.24 ; END M2
  USEVIA GENERIC ;
END CLOCK_WIRE
)lef";
  LefTechImporter(_source).import(writeInput(input));
  const auto text = roundTrip();
  EXPECT_LT(text.find("NONDEFAULTRULE CLOCK_WIRE"), text.find("NONDEFAULTRULE WIDE"));
  const auto& rules = _restored.nonDefaultRuleStorage();
  const auto wide = rules.findNonDefaultRule("WIDE");
  ASSERT_TRUE(wide);
  EXPECT_TRUE(rules.nonDefaultRule(wide).isHardSpacing());
  ASSERT_EQ(rules.routingRules(wide).size(), 1u);
  EXPECT_EQ(rules.routingRules(wide).front().diag_width, 250);
  EXPECT_EQ(rules.routingRules(wide).front().wire_extension, 150);
  EXPECT_EQ(rules.viaDefinitions(wide).size(), 2u);
  const auto local = rules.findViaDefinition("LOCAL");
  ASSERT_TRUE(local);
  EXPECT_EQ(rules.viaDefinitionOwner(local), wide);
  EXPECT_FALSE(_restored.viaMasterStorage().findViaMaster("LOCAL"));
  const auto array = rules.findViaDefinition("ARRAY_LOCAL");
  ASSERT_TRUE(array);
  ASSERT_NE(rules.generatedViaDefinition(array), nullptr);
  EXPECT_EQ(rules.generatedViaDefinition(array)->column_count, 2u);
  EXPECT_EQ(rules.viaDefinitionGeometry(array).cut_geometry.rects.size(), 2u);
  EXPECT_EQ(rules.useVias(wide), (std::vector<TechViaMasterId>{local, _restored.viaMasterStorage().findViaMaster("GENERIC")}));
  ASSERT_EQ(rules.useViaRules(wide).size(), 1u);
  EXPECT_EQ(rules.useViaRules(wide).front(), _restored.viaRuleGenerateStorage().findViaRuleGenerate("GEN12"));
  ASSERT_EQ(rules.minCutsRules(wide).size(), 1u);
  EXPECT_EQ(rules.minCutsRules(wide).front().cut_count, 2u);
  ASSERT_EQ(rules.properties(wide).size(), 1u);
  EXPECT_EQ(rules.properties(wide).front().value, "supply");
}

TEST_F(LefTechnologyTest, RejectsEachObsoleteNonDefaultElectricalFieldBeforeWriting)
{
  LefTechImporter(_source).import(writeInput(kStack));
  auto& rules = _source.nonDefaultRuleStorage();
  const auto owner = rules.createNonDefaultRule({.name = "LEGACY"});
  const auto layer = TechRoutingLayerId{_source.findLayer("M1").entity()};
  for (const auto flag : {TechNdrRoutingRuleFlag::kHasResistance, TechNdrRoutingRuleFlag::kHasCapacitance,
                          TechNdrRoutingRuleFlag::kHasEdgeCapacitance}) {
    SCOPED_TRACE(flag);
    rules.setRoutingRule(owner, {.layer = layer, .flags = flag, .width = 100, .resistance = 2, .capacitance = 0.5, .edge_capacitance = 0.25});
    std::ostringstream output;
    EXPECT_THROW(LefTechExporter::write(output, _source), std::logic_error);
    EXPECT_TRUE(output.view().empty());
  }
  rules.setRoutingRule(owner, {.layer = layer, .width = 100});
  EXPECT_NE(roundTrip().find("NONDEFAULTRULE LEGACY"), std::string::npos);
}

constexpr std::string_view kLegacyUnits = R"lef(
NAMESCASESENSITIVE ON ; BUSBITCHARS "[]" ; DIVIDERCHAR "/" ;
UNITS DATABASE MICRONS 1000 ; END UNITS
)lef";

TEST_F(LefTechnologyTest, RejectsLegacyForeignViaAndRetainsTopOfStackAndNumericPropertyTextOnRetry)
{
  const auto prefix = R"lef(
LAYER M1 TYPE ROUTING ; DIRECTION HORIZONTAL ; PITCH 0.2 ; WIDTH 0.1 ; PROPERTY HEIGHT_FACTOR 1.25 ; END M1
LAYER V1 TYPE CUT ; WIDTH 0.04 ; END V1
LAYER M2 TYPE ROUTING ; DIRECTION VERTICAL ; PITCH 0.3 ; WIDTH 0.12 ; END M2
VIA LEGACY
)lef";
  const auto body = R"lef(
  LAYER M1 ; RECT -0.08 -0.08 0.08 0.08 ;
  LAYER V1 ; RECT -0.03 -0.03 0.03 0.03 ;
  LAYER M2 ; RECT -0.09 -0.09 0.09 0.09 ;
  PROPERTY COST 2.5 ;
END LEGACY
)lef";
  expectRejected(std::string(prefix) + "FOREIGN OTHER 0 0 N ;\n" + body, "VIA FOREIGN", kLegacyUnits, "5.5");
  LefTechImporter(_source).import(writeInput(std::string(prefix) + "TOPOFSTACKONLY\n" + body, kLegacyUnits, "stack.lef", "5.5"));
  const auto& properties = _source.layerProperties(_source.findLayer("M1"));
  ASSERT_EQ(properties.size(), 1u);
  EXPECT_EQ(properties.front().name, "HEIGHT_FACTOR");
  EXPECT_EQ(properties.front().value, "1.25");
  const auto& vias = _source.viaMasterStorage();
  const auto id = vias.findViaMaster("LEGACY");
  ASSERT_TRUE(id);
  const auto& via = vias.viaMaster(id);
  EXPECT_NE(via.flags & TechViaMasterFlag::kTopOfStackOnly, 0u);
  ASSERT_EQ(via.properties.size(), 1u);
  EXPECT_EQ(via.properties.front().name, "COST");
  EXPECT_EQ(via.properties.front().value, "2.5");
}

TEST_F(LefTechnologyTest, ImportsLegacyViaRuleGenerateDirectionsAndOverhangs)
{
  const auto body = std::string(kStack) + R"lef(
VIARULE LEGACY_GEN GENERATE
  LAYER M1 ; DIRECTION HORIZONTAL ; OVERHANG 0.02 ; METALOVERHANG 0.03 ;
  LAYER M2 ; DIRECTION VERTICAL ; OVERHANG 0.04 ; METALOVERHANG 0.05 ;
  LAYER V1 ; RECT -0.02 -0.02 0.02 0.02 ; SPACING 0.08 BY 0.08 ;
END LEGACY_GEN
)lef";
  LefTechImporter(_source).import(writeInput(body, kLegacyUnits, "legacy-generate.lef", "5.5"));
  const auto& rules = _source.viaRuleGenerateStorage();
  const auto id = rules.findViaRuleGenerate("LEGACY_GEN");
  ASSERT_TRUE(id);
  const auto& bottom = rules.bottomLayer(id);
  const auto& top = rules.topLayer(id);
  EXPECT_EQ(bottom.direction, TechRoutingDirection::kHorizontal);
  EXPECT_EQ(top.direction, TechRoutingDirection::kVertical);
  EXPECT_NE(bottom.flags & TechViaRuleGenerateRoutingLayerFlag::kHasDirection, 0u);
  EXPECT_NE(top.flags & TechViaRuleGenerateRoutingLayerFlag::kHasDirection, 0u);
  EXPECT_EQ(bottom.overhang, 20);
  EXPECT_EQ(top.metal_overhang, 50);
  const auto text = exportTech(_source);
  EXPECT_NE(text.find("DIRECTION HORIZONTAL ;\n  OVERHANG 0.02 ;\n  METALOVERHANG 0.03 ;"), std::string::npos) << text;
  EXPECT_NE(text.find("DIRECTION VERTICAL ;\n  OVERHANG 0.04 ;\n  METALOVERHANG 0.05 ;"), std::string::npos);
}

TEST_F(LefTechnologyTest, RetainsLegacySpacingAndElectricalRulesButRejectsLossyExport)
{
  const auto body = "USEMINSPACING PIN OFF ;\n" + std::string(kStack) + R"lef(
SPACING SAMENET M1 M2 0.04 ; END SPACING
NONDEFAULTRULE POWER_WIRE
  LAYER M1 WIDTH 0.2 ; SPACING 0.22 ; RESISTANCE RPERSQ 2 ; CAPACITANCE CPERSQDIST 0.5 ; EDGECAPACITANCE 0.25 ; END M1
  VIA OLD
    LAYER M1 ; RECT -0.08 -0.08 0.08 0.08 ;
    LAYER V1 ; RECT -0.03 -0.03 0.03 0.03 ;
    LAYER M2 ; RECT -0.09 -0.09 0.09 0.09 ;
  END OLD
  SPACING SAMENET M1 M2 0.12 ; SAMENET M1 M1 0.05 STACK ; END SPACING
END POWER_WIRE
)lef";
  LefTechImporter(_source).import(writeInput(body, kLegacyUnits, "legacy-ndr.lef", "5.5"));
  EXPECT_FALSE(_source.globalStorage().getUseMinSpacingPin());
  const auto& rules = _source.nonDefaultRuleStorage();
  const auto id = rules.findNonDefaultRule("POWER_WIRE");
  ASSERT_TRUE(id);
  const auto& spacing = rules.sameNetSpacingRules(id);
  ASSERT_EQ(spacing.size(), 2u);
  EXPECT_EQ(spacing[0].spacing, 120);
  EXPECT_EQ(spacing[1].flags, TechNdrSameNetSpacingRuleFlag::kStack);
  ASSERT_EQ(rules.routingRules(id).size(), 1u);
  const auto& wire = rules.routingRules(id).front();
  EXPECT_EQ(wire.resistance, 2);
  EXPECT_EQ(wire.capacitance, 0.5);
  EXPECT_EQ(wire.edge_capacitance, 0.25);
  std::ostringstream output;
  EXPECT_THROW(LefTechExporter::write(output, _source), std::logic_error);
  EXPECT_TRUE(output.view().empty());
}

TEST_F(LefTechnologyTest, RollsBackPartiallyCommittedViasAndNonDefaultRulesBeforeRetry)
{
  const auto base = "USEMINSPACING OBS ON ; MANUFACTURINGGRID 0.005 ;\n" + std::string(kStack) + std::string(kGenerate) + R"lef(
VIA OK_VIA
  LAYER M1 ; RECT -0.05 -0.05 0.05 0.05 ;
  LAYER V1 ; RECT -0.02 -0.02 0.02 0.02 ;
  LAYER M2 ; RECT -0.06 -0.06 0.06 0.06 ;
END OK_VIA
)lef";
  expectRejected(base + "VIA BAD LAYER UNKNOWN ; RECT 0 0 1 1 ; END BAD", "undefined LAYER UNKNOWN");
  expectRejected(base + "VIA BAD LAYER M1 ; RECT 0 0 1 1 ; END BAD", "requires two conductor layers");
  expectRejected(base + "VIA BAD LAYER V1 ; RECT 0 0 0.0001 1 ; END BAD", "no area after DBU conversion");
  expectRejected(base + "VIA BAD LAYER V1 ; RECT -3000000 0 1 1 ; END BAD", "outside int32 DBU range");
  expectRejected(base + "VIA BAD LAYER M1 ; RECT MASK 1 0 0 1 1 ; END BAD", "VIA RECT MASK");
  expectRejected(base + "VIA BAD LAYER M1 ; POLYGON MASK 1 0 0 1 0 1 1 0 1 ; END BAD", "VIA POLYGON MASK");
  expectRejected(base + "VIARULE BAD LAYER M1 ; DIRECTION HORIZONTAL ; LAYER M2 ; DIRECTION VERTICAL ; VIA MISSING ; END BAD",
                 "undefined VIA MISSING");
  const auto ndr = base + "NONDEFAULTRULE BAD LAYER M1 WIDTH 0.2 ; END M1 ";
  expectRejected(ndr + "USEVIA MISSING ; END BAD", "USEVIA references undefined VIA");
  expectRejected(ndr + "USEVIARULE MISSING ; END BAD", "USEVIARULE references undefined VIARULE");
  expectRejected(ndr + "MINCUTS M2 2 ; END BAD", "requires CUT LAYER");
  expectRejected(ndr + "MINCUTS V1 0 ; END BAD", "MINCUTS count must be positive");
  expectRejected(base + "NONDEFAULTRULE BAD LAYER V1 WIDTH 0.2 ; END V1 END BAD", "requires ROUTING LAYER");
  LefTechImporter(_source).import(writeInput(base));
  EXPECT_EQ(_source.layerSequence().size(), 3u);
  ASSERT_TRUE(_source.viaMasterStorage().findViaMaster("OK_VIA"));
  EXPECT_NE(roundTrip().find("VIARULE GEN12 GENERATE DEFAULT"), std::string::npos);
}

TEST_F(LefTechnologyTest, RejectsIndividualGenerateOnlyFieldsOnOrdinaryRules)
{
  const auto prefix = std::string(kStack) + "VIARULE BAD LAYER M1 ; DIRECTION HORIZONTAL ; ";
  const std::string suffix = " LAYER M2 ; DIRECTION VERTICAL ; END BAD";
  for (const auto* field : {"RECT 0 0 1 1 ;", "SPACING 0.1 BY 0.1 ;", "RESISTANCE 1 ;"}) {
    expectRejected(prefix + field + suffix, "GENERATE-only layer fields");
  }
  for (const auto* field : {"OVERHANG 0.1 ;", "METALOVERHANG 0.1 ;"}) {
    expectRejected(prefix + field + suffix, "GENERATE-only layer fields", kUnits, "5.3");
  }
  expectRejected(prefix + "END BAD", "requires exactly two ROUTING layers");
  expectRejected(prefix + "WIDTH -0.01 TO 0.5 ;" + suffix, "WIDTH minimum must be non-negative");
  expectRejected(prefix + "WIDTH 0.01 TO 3000000 ;" + suffix, "WIDTH maximum is outside int32");
  expectRejected(prefix + "RESISTANCE -0.1 ;" + suffix, "RESISTANCE must be non-negative");
}

TEST_F(LefTechnologyTest, RollsBackConflictingCutLayersAndInvalidGenerateLayerSets)
{
  const auto stack = std::string(kStack) + "LAYER V2 TYPE CUT ; END V2\nLAYER FILL TYPE OVERLAP ; END FILL\n";
  expectRejected(stack + "VIA BAD LAYER V1 ; RECT 0 0 1 1 ; LAYER V2 ; RECT 0 0 1 1 ; END BAD", "exactly one CUT layer");
  expectRejected(stack + "VIA BAD LAYER FILL ; RECT 0 0 1 1 ; END BAD", "requires a ROUTING or MASTERSLICE");
  const auto generate = stack + "VIARULE BAD GENERATE LAYER M1 ; LAYER ";
  expectRejected(generate + "V1 ; LAYER V2 ; RECT 0 0 1 1 ; END BAD", "more than one CUT");
  expectRejected(generate + "FILL ; LAYER V1 ; RECT 0 0 1 1 ; END BAD", "must be ROUTING/MASTERSLICE/CUT");
  expectRejected(generate + "M2 ; LAYER M1 ; RECT 0 0 1 1 ; END BAD", "requires two conductor layers");
  expectRejected(stack + "VIARULE BAD GENERATE LAYER M1 ; DIRECTION HORIZONTAL ; LAYER V1 ; DIRECTION VERTICAL ; END BAD",
                 "requires two conductor layers", kUnits, "5.5");
}

TEST_F(LefTechnologyTest, ValidatesGeneratedViaDimensionsAndRuleReferencesBeforeCommit)
{
  const auto stack = std::string(kStack) + std::string(kGenerate);
  const auto formula = std::string(" ; CUTSIZE 0.01 0.012 ; LAYERS M1 V1 M2 ; CUTSPACING 0.02 0.022 ; ENCLOSURE 0.003 0.004 0.005 0.006 ; ");
  const auto via = "VIA ARRAY12 VIARULE GEN12" + formula;
  expectRejected(stack + via + "ROWCOL 0 1 ; END ARRAY12", "ROWCOL must be positive");
  expectRejected(stack + via + "ROWCOL 1 0 ; END ARRAY12", "ROWCOL must be positive");
  const auto missing = "VIA BAD VIARULE MISSING" + formula + "END BAD";
  expectRejected(stack + missing, "generated VIA references undefined VIARULE GENERATE");
  expectRejected(stack + "NONDEFAULTRULE WIDE LAYER M1 WIDTH 0.2 ; END M1 " + missing + " END WIDE",
                 "generated NONDEFAULTRULE VIA references undefined VIARULE GENERATE");
  LefTechImporter(_source).import(writeInput(stack + via + "ROWCOL 1 1 ; END ARRAY12"));
  EXPECT_NE(roundTrip().find("ROWCOL 1 1 ;"), std::string::npos);
}

TEST_F(LefTechnologyTest, RejectsMalformedTrimmedMetalAndNonRoutingTargets)
{
  const auto prefix = std::string(kStack) + R"(LAYER TRIM TYPE MASTERSLICE ; PROPERTY LEF58_TYPE "TYPE TRIMMETAL ;" ; )";
  for (const auto* value : {"TRIMMEDMETAL ;", "TRIMMEDMETAL M1 MASK ;", "TRIMMEDMETAL M1 ; EXTRA", "METAL M1 ;",
                            "TRIMMEDMETAL M1 LEVEL 1 ;", "TRIMMEDMETAL M1 MASK X ;", "TRIMMEDMETAL M1 MASK 2X ;", "TRIMMEDMETAL M1 MASK 0 ;"}) {
    expectRejected(prefix + "PROPERTY LEF58_TRIMMEDMETAL \"" + value + "\" ; END TRIM", "failed to parse LEF58_TRIMMEDMETAL");
  }
  for (const auto* target : {"ABSENT", "V1"}) {
    expectRejected(prefix + "PROPERTY LEF58_TRIMMEDMETAL \"TRIMMEDMETAL " + target + " ;\" ; END TRIM", "missing or non-ROUTING layer");
  }
  expectRejected(prefix + R"(PROPERTY LEF58_TRIMMEDMETAL "TRIMMEDMETAL M1 ;" ; PROPERTY LEF58_TRIMMEDMETAL "TRIMMEDMETAL M2 ;" ; END TRIM)",
                 "duplicate LEF58_TRIMMEDMETAL");
}

TEST_F(LefTechnologyTest, RejectsIncompleteAndOutOfRangeRoutingProperties)
{
  struct InvalidProperty
  {
    const char* name;
    const char* value;
    const char* reason;
  };
  constexpr InvalidProperty cases[] = {
      {"AREA", "AREA -0.1 ;", "must be non-negative"},
      {"AREA", "AREA nan ;", "must be non-negative"},
      {"AREA", "AREA 1e305 ;", "outside int64 DBU area range"},
      {"AREA", "AREA 1e14 ;", "outside int64 DBU area range"},
      {"AREA", "AREA 0.1 MASK 0 ;", "MASK must be positive"},
      {"AREA", "AREA 0.1 LAYER MASK1 OVERLAP -1 ;", "OVERLAP must be non-negative"},
      {"MINIMUMCUT", "MINIMUMCUT 0 WIDTH 0.1 ;", "count must be positive"},
      {"MINIMUMCUT", "MINIMUMCUT CUTCLASS C1 0 WIDTH 0.1 ;", "CUTCLASS count must be positive"},
      {"MINIMUMCUT", "MINIMUMCUT 1 CUTCLASS C1 2 WIDTH 0.1 ;", "failed to parse"},
      {"MINIMUMCUT", "MINIMUMCUT WIDTH 0.1 ;", "failed to parse"},
      {"MINIMUMCUT", "MINIMUMCUT 2 WIDTH 0.1 LENGTH 0.2 ;", "failed to parse"},
      {"MINSTEP", "MINSTEP 0.2 MAXEDGES -1 ;", "MAXEDGES must be non-negative"},
      {"SPACING", "SPACING 0.1 ENDOFLINE 0.2 MINLENGTH -3000000 ;", "outside int32 DBU range"},
      {"SPACING", "SPACING 0.1 ENDOFLINE 0.2 MINLENGTH 3000000 ;", "outside int32 DBU range"},
      {"SPACING", "SPACING 0.1 ENDOFLINE 0.2 MINLENGTH inf ;", "outside int32 DBU range"},
      {"SPACINGTABLE", "SPACINGTABLE PARALLELRUNLENGTH 0 0.2 WIDTH 0.1 0.05 ;", "failed to parse"},
      {"SPACINGTABLE", "SPACINGTABLE UNSUPPORTED ;", "unsupported LEF58_SPACINGTABLE"},
      {"WIDTHTABLE", "WIDTHTABLE -0.1 ;", "must be non-negative"},
      {"RECTONLY", "RECTONLY EXTRA ;", "failed to parse"},
      {"RECTONLY", "RECTONLY ; EXTRA ;", "failed to parse"},
      {"BACKSIDE", "WRONG ;", "failed to parse"},
      {"BACKSIDE", "BACKSIDE ; EXTRA ;", "failed to parse"},
      {"RIGHTWAYONGRIDONLY", "RIGHTWAYONGRIDONLY WRONG ;", "failed to parse"},
      {"RIGHTWAYONGRIDONLY", "RIGHTWAYONGRIDONLY ; EXTRA ;", "failed to parse"},
  };
  for (const auto& property : cases) {
    const std::string prefix = "LAYER R1 TYPE ROUTING ; DIRECTION HORIZONTAL ; WIDTH 0.1 ; PITCH 0.2 ; PROPERTY LEF58_";
    expectRejected(prefix + property.name + " \"" + property.value + "\" ; END R1", property.reason);
  }
}

TEST_F(LefTechnologyTest, RejectsInvalidCurrentDensityAndAmbiguousParallelRunLengthSources)
{
  LefTechImporter(_source).import(writeInput(R"lef(
LAYER R1 TYPE ROUTING ; DIRECTION VERTICAL ; WIDTH 0.1 ; PITCH 0.2 ;
  SPACINGTABLE PARALLELRUNLENGTH 0 WIDTH 0.1 0.05 ;
  DCCURRENTDENSITY AVERAGE WIDTH 0.1 ; TABLEENTRIES 3 ;
END R1
LAYER V1 TYPE CUT ; END V1
)lef"));
  auto& rules = _source.routingLayerStorage();
  const auto layer = TechRoutingLayerId{_source.findLayer("R1").entity()};
  const auto ids = rules.currentDensityRules(layer);
  ASSERT_EQ(ids.size(), 1u);
  auto& density = rules.rule(ids.front());
  density.type = TechRoutingCurrentDensityType::kUnknown;
  EXPECT_THROW(exportTech(_source), std::invalid_argument);
  density.type = TechRoutingCurrentDensityType::kPeak;
  EXPECT_THROW(exportTech(_source), std::logic_error);
  density.type = TechRoutingCurrentDensityType::kAverage;
  density.table_entries.clear();
  EXPECT_THROW(exportTech(_source), std::logic_error);
  density.table_entries = {3};
  auto& routing = rules.routingLayer(layer);
  routing.flags |= TechRoutingLayerFlag::kHasPowerSegmentWidth;
  EXPECT_THROW(exportTech(_source), std::logic_error);
  routing.flags &= ~TechRoutingLayerFlag::kHasPowerSegmentWidth;
  TechRoutingPrlSpacingTableRule second;
  second.widths = {150};
  second.parallel_run_lengths = {0};
  second.cells = {70};
  static_cast<void>(rules.addPrlSpacingTableRule(layer, second));
  _source.appendLayerProperty(TechLayerId{layer.entity()}, {"LEF58_SPACINGTABLE", "SPACINGTABLE PARALLELRUNLENGTH 0 WIDTH 0.15 0.07 ;"});
  EXPECT_THROW(exportTech(_source), std::logic_error);
  _source.layerProperties(TechLayerId{layer.entity()}).clear();
  auto& cuts = _source.cutLayerStorage();
  const auto via = TechCutLayerId{_source.findLayer("V1").entity()};
  TechCutCurrentDensityRule current;
  current.signal = TechCutCurrentDensitySignal::kDc;
  current.flags = TechCutCurrentDensityRuleFlag::kHasScalar;
  current.scalar = 2.5;
  const auto invalid = cuts.addCurrentDensityRule(via, current);
  EXPECT_THROW(exportTech(_source), std::invalid_argument);
  ASSERT_TRUE(cuts.destroyCurrentDensityRule(invalid));
  current.type = TechCutCurrentDensityType::kRms;
  const auto rms = cuts.addCurrentDensityRule(via, current);
  EXPECT_THROW(exportTech(_source), std::logic_error);
  ASSERT_TRUE(cuts.destroyCurrentDensityRule(rms));
  current.type = TechCutCurrentDensityType::kAverage;
  static_cast<void>(cuts.addCurrentDensityRule(via, current));
  EXPECT_NE(exportTech(_source).find("DCCURRENTDENSITY AVERAGE 2.5 ;"), std::string::npos);
}

}
}
