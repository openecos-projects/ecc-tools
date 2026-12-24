// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include <gtest/gtest.h>
#include <stdlib.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "And2Fixture.h"
#include "GcdFixture.h"
#include "antenna/AntennaService.h"
#include "binary/BinaryDatabaseExporter.h"
#include "lef/LefCombinedImporter.h"
#include "lef/LefLibraryExporter.h"
#include "lef/LefLibraryImporter.h"
#include "lef/LefTechImporter.h"
#include "session/ChipSession.h"

namespace eccdb {
namespace {

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

constexpr std::string_view kHeader = "VERSION 5.7 ;\nBUSBITCHARS \"[]\" ;\nDIVIDERCHAR \"/\" ;\n";
constexpr std::string_view kEnd = "END LIBRARY\n";
constexpr std::string_view kTechnology = R"lef(
UNITS
  DATABASE MICRONS 1000 ;
END UNITS
MANUFACTURINGGRID 0.001 ;
LAYER M1
  TYPE ROUTING ;
  DIRECTION HORIZONTAL ;
  PITCH 0.2 ;
  WIDTH 0.101 ;
  SPACING 0.1 ;
END M1
LAYER V1
  TYPE CUT ;
  SPACING 0.1 ;
END V1
LAYER M2
  TYPE ROUTING ;
  DIRECTION VERTICAL ;
  PITCH 0.2 ;
  WIDTH 0.1 ;
END M2
VIA V12 DEFAULT
  LAYER M1 ;
    RECT -0.05 -0.05 0.05 0.05 ;
  LAYER V1 ;
    RECT -0.02 -0.02 0.02 0.02 ;
  LAYER M2 ;
    RECT -0.05 -0.05 0.05 0.05 ;
END V12
)lef";

constexpr std::string_view kCells = R"lef(
SITE core_site
  CLASS CORE ;
  SIZE 0.2 BY 1.8 ;
  SYMMETRY Y ;
END core_site
MACRO INV
  CLASS CORE ;
  ORIGIN -0.02 0.1 ;
  FOREIGN INV 0 0 ;
  SIZE 0.4 BY 1.8 ;
  SYMMETRY X Y ;
  SITE core_site ;
  PIN A
    DIRECTION INPUT ;
    USE SIGNAL ;
    ANTENNAGATEAREA 0.03 LAYER M1 ;
    PORT
      CLASS CORE ;
      LAYER M1 ;
        PATH 0.1 0.1 0.2 0.1 ;
        RECT ITERATE 0.1 0.2 0.2 0.3 DO 2 BY 1 STEP 0.2 0.1 ;
        POLYGON 0.0 0.0 0.1 0.0 0.1 0.1 0.0 0.1 ;
        VIA 0.15 0.15 V12 ;
      LAYER M2 ;
        RECT 0.05 0.05 0.2 0.1 ;
    END
  END A
  PIN Y
    DIRECTION OUTPUT ;
    USE SIGNAL ;
    PORT
      LAYER M2 ;
        RECT 0.2 0.3 0.3 0.5 ;
    END
  END Y
  OBS
    LAYER M2 EXCEPTPGNET SPACING 0.05 ;
      RECT 0.05 0.2 0.35 1.4 ;
  END
END INV
)lef";

class LefCombinedImporterTest : public testing::Test
{
 protected:
  void SetUp() override
  {
    auto pattern = (fs::temp_directory_path() / "eccdb-combined-lef-XXXXXX").string();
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

  fs::path writeLef(const char* name, std::string_view body, std::string_view following = {}, std::string_view header = kHeader)
  {
    const auto path = _directory / name;
    std::ofstream output(path);
    output << header << body << following << kEnd;
    output.close();
    if (!output) {
      throw std::runtime_error("could not write " + path.string());
    }
    return path;
  }

  void expectLibraryRollback(std::string_view body, std::string_view diagnostic, std::string_view first = kCells)
  {
    SCOPED_TRACE(body);
    ChipSession session;
    auto& tech = session.technology();
    auto& library = session.library();
    LefTechImporter(tech).import(writeLef("tech.lef", kTechnology));
    const std::array files{writeLef("first.lef", first), writeLef("bad.lef", body)};
    LefLibraryImporter importer(tech, library);
    try {
      importer.import(files);
      FAIL() << "accepted invalid library";
    } catch (const std::runtime_error& error) {
      EXPECT_NE(std::string_view(error.what()).find(diagnostic), std::string_view::npos) << error.what();
    }
    EXPECT_TRUE(importer.diagnostics().empty());
    EXPECT_TRUE(library.siteStorage().sites().empty());
    EXPECT_TRUE(library.cellMasterStorage().cellMasters().empty());
    EXPECT_TRUE(library.masterTermStorage().masterTerms().empty());
    EXPECT_TRUE(library.masterPortStorage().masterPorts().empty());
    EXPECT_THROW(importer.import(files.front()), std::logic_error);
    ASSERT_NO_THROW(LefLibraryImporter(tech, library).import(files.front()));
    EXPECT_TRUE(library.siteStorage().findSite("core_site"));
  }

  void expectEquivalent(const ChipSession& combined, const ChipSession& separate,
                        const std::vector<LefLibraryImportDiagnostic>& combined_diagnostics,
                        const std::vector<LefLibraryImportDiagnostic>& separate_diagnostics)
  {
    const auto combined_file = _directory / "combined.edb";
    const auto separate_file = _directory / "separate.edb";
    BinaryDatabaseExporter::saveTech(combined_file, combined.technology());
    BinaryDatabaseExporter::saveTech(separate_file, separate.technology());
    expectSameFile(combined_file, separate_file, "technology");
    BinaryDatabaseExporter::saveLibrary(combined_file, combined.library());
    BinaryDatabaseExporter::saveLibrary(separate_file, separate.library());
    expectSameFile(combined_file, separate_file, "library");

    ASSERT_EQ(combined_diagnostics.size(), separate_diagnostics.size());
    for (size_t index = 0; index < combined_diagnostics.size(); ++index) {
      EXPECT_EQ(combined_diagnostics[index].statement, separate_diagnostics[index].statement);
      EXPECT_EQ(combined_diagnostics[index].occurrence_count, separate_diagnostics[index].occurrence_count);
    }
  }

 private:
  static void expectSameFile(const fs::path& left_path, const fs::path& right_path, const char* domain)
  {
    ASSERT_EQ(fs::file_size(left_path), fs::file_size(right_path)) << domain;
    std::ifstream left(left_path, std::ios::binary);
    std::ifstream right(right_path, std::ios::binary);
    ASSERT_TRUE(left && right);
    std::array<char, 64 * 1024> left_buffer{};
    std::array<char, 64 * 1024> right_buffer{};
    size_t offset = 0;
    while (left.read(left_buffer.data(), left_buffer.size()) || left.gcount() != 0) {
      right.read(right_buffer.data(), right_buffer.size());
      ASSERT_EQ(left.gcount(), right.gcount()) << domain << " at byte " << offset;
      const auto diff = std::mismatch(left_buffer.begin(), left_buffer.begin() + left.gcount(), right_buffer.begin());
      ASSERT_TRUE(diff.first == left_buffer.begin() + left.gcount())
          << domain << " differs at byte " << offset + (diff.first - left_buffer.begin());
      offset += static_cast<size_t>(left.gcount());
    }
    EXPECT_EQ(offset, fs::file_size(left_path)) << domain;
  }

  fs::path _directory;
};

TEST_F(LefCombinedImporterTest, LibraryTimingStartsEmptyAndRemainsEmptyForRejectedInput)
{
  ChipSession session;
  LefLibraryImporter importer(session.technology(), session.library());
  const auto& timing = importer.timing();
  EXPECT_EQ(timing.parser_microseconds, 0u);
  const std::array<fs::path, 0> empty{};
  EXPECT_THROW(importer.import(empty), std::invalid_argument);
  EXPECT_EQ(&importer.timing(), &timing);
  EXPECT_EQ(timing.parser_microseconds, 0u);
  EXPECT_EQ(timing.site_callback_microseconds, 0u);
  EXPECT_EQ(timing.macro_callback_microseconds, 0u);
  EXPECT_EQ(timing.pin_callback_microseconds, 0u);
  EXPECT_EQ(timing.obstruction_callback_microseconds, 0u);
  EXPECT_EQ(timing.geometry_prepare_microseconds, 0u);
  EXPECT_EQ(timing.geometry_write_microseconds, 0u);
}

TEST_F(LefCombinedImporterTest, SplitAndCombinedFilesProduceIdenticalStores)
{
  const std::array files{writeLef("technology.lef", kTechnology), writeLef("cells.lef", kCells)};
  const auto combined_file = writeLef("combined.lef", kTechnology, kCells);

  ChipSession separate;
  LefTechImporter(separate.technology()).import(files);
  LefLibraryImporter library(separate.technology(), separate.library());
  library.import(files);

  ChipSession split;
  LefCombinedImporter split_importer(split.technology(), split.library());
  split_importer.import(files);
  expectEquivalent(split, separate, split_importer.diagnostics(), library.diagnostics());

  ChipSession single;
  LefCombinedImporter single_importer(single.technology(), single.library());
  single_importer.import(combined_file);
  expectEquivalent(single, separate, single_importer.diagnostics(), library.diagnostics());

  auto& tech = single.technology();
  auto& cell_library = single.library();
  EXPECT_EQ(tech.globalStorage().getUnits().database_units_per_micron, 1000);
  EXPECT_EQ(tech.layerSequence().size(), 3u);
  const auto master_id = cell_library.cellMasterStorage().findCellMaster("INV");
  ASSERT_TRUE(master_id);
  const auto& master = cell_library.cellMasterStorage().cellMaster(master_id);
  EXPECT_EQ(master.site, cell_library.siteStorage().findSite("core_site"));
  EXPECT_EQ(master.origin_x, -20);
  EXPECT_EQ(master.height, 1800u);
  const auto pin = cell_library.masterTermStorage().findMasterTerm(master_id, "A");
  ASSERT_TRUE(pin);
  const auto& ports = cell_library.masterTermStorage().masterTerm(pin).ports;
  ASSERT_EQ(ports.size(), 1u);
  const auto& port = cell_library.masterPortStorage().masterPort(ports.front());
  ASSERT_EQ(port.vias.size(), 1u);
  EXPECT_EQ(port.vias.front().via, tech.viaMasterStorage().findViaMaster("V12"));
  ASSERT_EQ(port.layer_clauses.size(), 2u);
  ASSERT_EQ(port.layer_clauses.front().geometry.rects.size(), 3u);
  ASSERT_EQ(port.layer_clauses.front().geometry.polygons.size(), 1u);
  EXPECT_EQ(port.layer_clauses.front().geometry.rects.front(), (Rect{50, 50, 250, 150}));
  EXPECT_EQ(port.layer_clauses.front().geometry.polygons.front().points, (std::vector<Point>{{0, 0}, {100, 0}, {100, 100}, {0, 100}}));
  const auto& obs = cell_library.cellMasterStorage().obs(master_id);
  ASSERT_EQ(obs.layer_clauses.size(), 1u);
  EXPECT_EQ(obs.layer_clauses.front().spacing, 50);
  EXPECT_THROW(single_importer.import(combined_file), std::logic_error);
}

TEST_F(LefCombinedImporterTest, ResolvesTechnologyFromLaterFiles)
{
  const std::array files{writeLef("cells.lef", kCells), writeLef("technology.lef", kTechnology)};
  ChipSession combined;
  LefCombinedImporter importer(combined.technology(), combined.library());
  ASSERT_NO_THROW(importer.import(files));

  ChipSession separate;
  LefTechImporter(separate.technology()).import(files);
  LefLibraryImporter library(separate.technology(), separate.library());
  library.import(files);
  expectEquivalent(combined, separate, importer.diagnostics(), library.diagnostics());
}

class BundledAnd2LefTest : public LefCombinedImporterTest, public testing::WithParamInterface<test::And2Fixture>
{
};

TEST_P(BundledAnd2LefTest, SplitInputsAgreeWithSeparateImportAndFrozenGeometry)
{
  const auto& sample = GetParam();
  const auto files = sample.lefs();
  const auto golden_path = sample.root / "golden/and2.geometry.txt";
  std::ifstream golden(golden_path, std::ios::binary);
  ASSERT_TRUE(golden) << golden_path;
  const std::string expected_geometry{std::istreambuf_iterator<char>(golden), std::istreambuf_iterator<char>()};
  ASSERT_FALSE(expected_geometry.empty()) << golden_path;

  ChipSession combined;
  LefCombinedImporter combined_importer(combined.technology(), combined.library());
  ASSERT_NO_THROW(combined_importer.import(files));

  ChipSession separate;
  ASSERT_NO_THROW(LefTechImporter(separate.technology()).import(files));
  LefLibraryImporter library_importer(separate.technology(), separate.library());
  ASSERT_NO_THROW(library_importer.import(files));

  const auto& diagnostics = combined_importer.diagnostics();
  if (sample.master == test::kIhpAnd2.master) {
    ASSERT_EQ(diagnostics.size(), 3u);
    EXPECT_EQ(diagnostics[0].statement, "MACRO FOREIGN");
    EXPECT_EQ(diagnostics[0].occurrence_count, 1u);
    EXPECT_EQ(diagnostics[1].statement, "MACRO PROPERTY");
    EXPECT_EQ(diagnostics[1].occurrence_count, 1u);
    EXPECT_EQ(diagnostics[2].statement, "PIN NETEXPR");
    EXPECT_EQ(diagnostics[2].occurrence_count, 2u);
  } else {
    EXPECT_TRUE(diagnostics.empty());
  }
  expectEquivalent(combined, separate, diagnostics, library_importer.diagnostics());
  EXPECT_EQ(combined.technology().globalStorage().getUnits().database_units_per_micron, 1000);
  EXPECT_EQ(combined.library().siteStorage().sites().size(), 1u);
  EXPECT_EQ(combined.library().cellMasterStorage().cellMasters().size(), 1u);
  test::expectAnd2Library(combined.technology(), combined.library(), sample, expected_geometry);
}

INSTANTIATE_TEST_SUITE_P(BundledLef, BundledAnd2LefTest, testing::Values(test::kSky130And2, test::kIhpAnd2),
                         [](const testing::TestParamInfo<test::And2Fixture>& info) { return info.param.name; });

struct MiniLefTechnology
{
  std::string name;
  fs::path directory;
  int dbu;
  int grid;
  std::vector<std::string> layers;
  std::string via;
  std::array<Rect, 3> via_rects;
  std::string site;
  int site_width;
  int site_height;
};

void PrintTo(const MiniLefTechnology& sample, std::ostream* output)
{
  *output << sample.name;
}

class BundledMiniTechLefTest : public LefCombinedImporterTest, public testing::WithParamInterface<MiniLefTechnology>
{
};

TEST_P(BundledMiniTechLefTest, SingleInputAgreesWithSeparateImportAndFixtureContent)
{
  const auto& sample = GetParam();
  const auto input = fs::path(ECCDB_FIXTURE_ROOT) / sample.directory / "input/tech.lef";

  ChipSession combined;
  auto& tech = combined.technology();
  auto& library = combined.library();
  LefCombinedImporter combined_importer(tech, library);
  ASSERT_NO_THROW(combined_importer.import(input));

  ChipSession separate;
  ASSERT_NO_THROW(LefTechImporter(separate.technology()).import(input));
  LefLibraryImporter library_importer(separate.technology(), separate.library());
  ASSERT_NO_THROW(library_importer.import(input));

  EXPECT_TRUE(combined_importer.diagnostics().empty());
  expectEquivalent(combined, separate, combined_importer.diagnostics(), library_importer.diagnostics());
  EXPECT_EQ(tech.globalStorage().getUnits().database_units_per_micron, sample.dbu);
  EXPECT_EQ(tech.globalStorage().getManufacturingGrid().value, sample.grid);
  std::vector<std::string> layers;
  for (const auto layer : tech.layerSequence()) {
    layers.push_back(tech.layerInfo(layer).name);
  }
  EXPECT_EQ(layers, sample.layers);

  const auto& vias = tech.viaMasterStorage();
  EXPECT_EQ(vias.viaMasters().size(), 1u);
  const auto via = vias.findViaMaster(sample.via);
  ASSERT_TRUE(via);
  const auto& geometry = vias.geometry(via);
  const auto offset = sample.layers.size() - 3;
  EXPECT_EQ(geometry.bottom_layer.layer(), tech.findLayer(sample.layers[offset]));
  EXPECT_EQ(geometry.cut_layer.entity(), tech.findLayer(sample.layers[offset + 1]).entity());
  EXPECT_EQ(geometry.top_layer.layer(), tech.findLayer(sample.layers[offset + 2]));
  EXPECT_EQ(geometry.bottom_geometry.rects, (std::vector<Rect>{sample.via_rects[0]}));
  EXPECT_EQ(geometry.cut_geometry.rects, (std::vector<Rect>{sample.via_rects[1]}));
  EXPECT_EQ(geometry.top_geometry.rects, (std::vector<Rect>{sample.via_rects[2]}));

  const auto& sites = library.siteStorage();
  EXPECT_EQ(sites.sites().size(), 1u);
  EXPECT_TRUE(library.cellMasterStorage().cellMasters().empty());
  const auto site_id = sites.findSite(sample.site);
  ASSERT_TRUE(site_id);
  const auto& site = sites.site(site_id);
  EXPECT_EQ(site.site_class, LibrarySiteClass::kCore);
  EXPECT_EQ(site.width, sample.site_width);
  EXPECT_EQ(site.height, sample.site_height);
  EXPECT_FALSE(site.symmetry_x);
  EXPECT_TRUE(site.symmetry_y);
  EXPECT_FALSE(site.symmetry_r90);
}

INSTANTIATE_TEST_SUITE_P(
    BundledLef, BundledMiniTechLefTest,
    testing::Values(
        MiniLefTechnology{"Ics55V2", "pdk-derived/ics55-v2", 1000, 1, {"MET1", "VIA1", "MET2"}, "MET2_MET1_VIA1_0",
                          {{{-50, -85, 50, 85}, {-45, -45, 45, 45}, {-50, -85, 50, 85}}}, "CoreSite", 200, 1400},
        MiniLefTechnology{"Sky130HD", "pdk-derived/sky130hd", 1000, 5, {"li1", "mcon", "met1", "via", "met2"}, "M1M2_PR",
                          {{{-160, -130, 160, 130}, {-75, -75, 75, 75}, {-130, -160, 130, 160}}}, "unithd", 460, 2720},
        MiniLefTechnology{"IhpSg13g2", "pdk-derived/ihp-sg13g2", 1000, 5, {"Metal1", "Via1", "Metal2"}, "Via1_XXE_so",
                          {{{-100, -105, 190, 105}, {-50, -95, 140, 95}, {-100, -100, 190, 100}}}, "CoreSite", 480, 3780},
        MiniLefTechnology{"DualMetal2k", "synthetic/dual-metal-2k", 2000, 2, {"metal1", "cut12", "metal2"}, "via1_0",
                          {{{-160, -80, 160, 80}, {-60, -60, 60, 60}, {-120, -180, 120, 180}}},
                          "FreePDK45_38x28_10R_NP_162NW_34O", 400, 3200}),
    [](const testing::TestParamInfo<MiniLefTechnology>& info) { return info.param.name; });

TEST_F(LefCombinedImporterTest, LibraryRoundTripPreservesRepeatedObsRulesPolygonsAndViaPlacements)
{
  constexpr std::string_view cells = R"lef(
MACRO REPEATED_OBS
  CLASS BLOCK ;
  SIZE 1.0 BY 1.0 ;
  PIN A
    DIRECTION INPUT ;
    PORT
      LAYER M1 ;
        RECT 0.01 0.02 0.05 0.06 ;
        POLYGON 0.02 0.01 0.02 0.03 0.04 0.03 0.04 0.01 ;
      VIA 0.10 0.20 V12 ;
    END
  END A
  OBS
    LAYER M1 EXCEPTPGNET SPACING 0.007 ;
      RECT 0.01 0.02 0.05 0.06 ;
    LAYER M1 DESIGNRULEWIDTH 0.009 ;
      WIDTH 0.011 ;
      POLYGON 0.02 0.01 0.04 0.01 0.04 0.03 0.02 0.03 ;
    VIA 0.30 0.40 V12 ;
  END
END REPEATED_OBS
)lef";
  ChipSession source;
  LefCombinedImporter(source.technology(), source.library()).import(writeLef("repeated-obs.lef", kTechnology, cells));
  const auto exported = writeLef("repeated-obs-exported.lef", {});
  LefLibraryExporter::write(exported, source.technology(), source.library());
  LibraryStore restored(source.technology().techRegistry());
  LefLibraryImporter(source.technology(), restored).import(exported);

  for (const auto* library : {&source.library(), &restored}) {
    const auto master = library->cellMasterStorage().findCellMaster("REPEATED_OBS");
    ASSERT_TRUE(master);
    const auto term = library->masterTermStorage().findMasterTerm(master, "A");
    ASSERT_TRUE(term);
    const auto& ports = library->masterTermStorage().masterTerm(term).ports;
    ASSERT_EQ(ports.size(), 1u);
    const auto& port = library->masterPortStorage().masterPort(ports.front());
    ASSERT_EQ(port.layer_clauses.size(), 1u);
    EXPECT_EQ(port.layer_clauses.front().layer, source.technology().findLayer("M1"));
    EXPECT_EQ(port.layer_clauses.front().geometry.rects, (std::vector<Rect>{{10, 20, 50, 60}}));
    ASSERT_EQ(port.layer_clauses.front().geometry.polygons.size(), 1u);
    EXPECT_EQ(port.layer_clauses.front().geometry.polygons.front().points, (std::vector<Point>{{20, 10}, {20, 30}, {40, 30}, {40, 10}}));
    ASSERT_EQ(port.vias.size(), 1u);
    EXPECT_EQ(port.vias.front().via, source.technology().viaMasterStorage().findViaMaster("V12"));
    EXPECT_EQ(port.vias.front().origin, (Point{100, 200}));

    const auto& obs = library->cellMasterStorage().obs(master);
    ASSERT_EQ(obs.layer_clauses.size(), 2u);
    EXPECT_EQ(obs.layer_clauses[0].layer, source.technology().findLayer("M1"));
    EXPECT_EQ(obs.layer_clauses[0].flags, LibraryObsLayerFlag::kExceptPgNet | LibraryObsLayerFlag::kHasSpacing);
    EXPECT_EQ(obs.layer_clauses[0].spacing, 7);
    EXPECT_EQ(obs.layer_clauses[0].geometry.rects, (std::vector<Rect>{{10, 20, 50, 60}}));
    EXPECT_EQ(obs.layer_clauses[1].layer, source.technology().findLayer("M1"));
    EXPECT_EQ(obs.layer_clauses[1].flags, LibraryObsLayerFlag::kHasDesignRuleWidth | LibraryObsLayerFlag::kHasPathWidth);
    EXPECT_EQ(obs.layer_clauses[1].design_rule_width, 9);
    EXPECT_EQ(obs.layer_clauses[1].path_width, 11);
    ASSERT_EQ(obs.layer_clauses[1].geometry.polygons.size(), 1u);
    EXPECT_EQ(obs.layer_clauses[1].geometry.polygons.front().points, (std::vector<Point>{{20, 10}, {40, 10}, {40, 30}, {20, 30}}));
    ASSERT_EQ(obs.vias.size(), 1u);
    EXPECT_EQ(obs.vias.front().via, source.technology().viaMasterStorage().findViaMaster("V12"));
    EXPECT_EQ(obs.vias.front().origin, (Point{300, 400}));
  }
}

TEST_F(LefCombinedImporterTest, AppliesObsPathWidthOnlyToItsLayerClause)
{
  constexpr std::string_view cells = R"lef(
MACRO PATH_OBS
  CLASS BLOCK ;
  SIZE 1 BY 1 ;
  OBS
    LAYER M1 ;
      PATH 0.1 0.2 0.3 0.2 0.3 0.4 ;
    LAYER M1 ;
      WIDTH 0.020 ;
      PATH 0.1 0.7 0.3 0.7 ;
    LAYER M1 ;
      PATH 0.1 0.9 0.3 0.9 ;
  END
END PATH_OBS
)lef";
  ChipSession session;
  auto& tech = session.technology();
  auto& library = session.library();
  LefTechImporter(tech).import(writeLef("tech.lef", kTechnology));
  LefLibraryImporter importer(tech, library);
  importer.import(writeLef("obs-path.lef", cells));
  EXPECT_TRUE(importer.diagnostics().empty());

  const auto master = library.cellMasterStorage().findCellMaster("PATH_OBS");
  ASSERT_TRUE(master);
  const auto& clauses = library.cellMasterStorage().obs(master).layer_clauses;
  ASSERT_EQ(clauses.size(), 3u);
  for (const auto& clause : clauses) {
    EXPECT_EQ(clause.layer, tech.findLayer("M1"));
  }
  EXPECT_EQ(clauses[0].flags, 0u);
  EXPECT_EQ(clauses[0].path_width, 0);
  EXPECT_EQ(clauses[0].geometry.rects, (std::vector<Rect>{{50, 150, 350, 250}, {250, 150, 350, 450}}));
  EXPECT_EQ(clauses[1].flags, LibraryObsLayerFlag::kHasPathWidth);
  EXPECT_EQ(clauses[1].path_width, 20);
  EXPECT_EQ(clauses[1].geometry.rects, (std::vector<Rect>{{90, 690, 310, 710}}));
  EXPECT_EQ(clauses[2].flags, 0u);
  EXPECT_EQ(clauses[2].path_width, 0);
  EXPECT_EQ(clauses[2].geometry.rects, (std::vector<Rect>{{50, 850, 350, 950}}));
}

TEST_F(LefCombinedImporterTest, RollsBackBothStoresAfterUnresolvedGeometry)
{
  std::string bad_cells(kCells);
  bad_cells.replace(bad_cells.rfind("LAYER M2"), sizeof("LAYER M2") - 1, "LAYER UNKNOWN");
  const auto bad = writeLef("bad.lef", kTechnology, bad_cells);
  const auto good = writeLef("good.lef", kTechnology, kCells);

  ChipSession session;
  EXPECT_THROW(LefCombinedImporter(session.technology(), session.library()).import(bad), std::runtime_error);
  EXPECT_FALSE(session.technology().globalStorage().hasUnits());
  EXPECT_TRUE(session.technology().layerSequence().empty());
  EXPECT_TRUE(session.technology().viaMasterStorage().viaMasters().empty());
  EXPECT_TRUE(session.technology().viaMasterStorage().viaMasters().empty());
  EXPECT_TRUE(session.library().siteStorage().sites().empty());
  EXPECT_TRUE(session.library().cellMasterStorage().cellMasters().empty());
  EXPECT_TRUE(session.library().masterTermStorage().masterTerms().empty());
  EXPECT_TRUE(session.library().masterPortStorage().masterPorts().empty());
  EXPECT_NO_THROW(LefCombinedImporter(session.technology(), session.library()).import(good));
}

TEST_F(LefCombinedImporterTest, RollsBackBothStoresAfterInvalidSourcePolygon)
{
  std::string bad_cells(kCells);
  const std::string_view valid = "POLYGON 0.0 0.0 0.1 0.0 0.1 0.1 0.0 0.1";
  bad_cells.replace(bad_cells.find(valid), valid.size(), "POLYGON 0.0 0.0 0.1 0.1 0.0 0.1 0.1 0.0");
  const auto bad = writeLef("self-intersecting.lef", kTechnology, bad_cells);
  const auto good = writeLef("after-invalid-polygon.lef", kTechnology, kCells);
  ChipSession session;
  EXPECT_THROW(LefCombinedImporter(session.technology(), session.library()).import(bad), std::invalid_argument);
  EXPECT_FALSE(session.technology().globalStorage().hasUnits());
  EXPECT_TRUE(session.technology().layerSequence().empty());
  EXPECT_TRUE(session.library().cellMasterStorage().cellMasters().empty());
  EXPECT_TRUE(session.library().masterTermStorage().masterTerms().empty());
  EXPECT_TRUE(session.library().masterPortStorage().masterPorts().empty());
  EXPECT_NO_THROW(LefCombinedImporter(session.technology(), session.library()).import(good));
}

TEST_F(LefCombinedImporterTest, RollsBackBothStoresAfterSourceCoordinateOverflow)
{
  std::string bad_cells(kCells);
  const std::string_view valid = "RECT 0.05 0.05 0.2 0.1";
  bad_cells.replace(bad_cells.find(valid), valid.size(), "RECT 0.05 0.05 3000000.0 0.1");
  const auto bad = writeLef("coordinate-overflow.lef", kTechnology, bad_cells);
  const auto good = writeLef("after-coordinate-overflow.lef", kTechnology, kCells);
  ChipSession session;
  EXPECT_THROW(LefCombinedImporter(session.technology(), session.library()).import(bad), std::runtime_error);
  EXPECT_FALSE(session.technology().globalStorage().hasUnits());
  EXPECT_TRUE(session.technology().layerSequence().empty());
  EXPECT_TRUE(session.library().cellMasterStorage().cellMasters().empty());
  EXPECT_TRUE(session.library().masterTermStorage().masterTerms().empty());
  EXPECT_TRUE(session.library().masterPortStorage().masterPorts().empty());
  EXPECT_NO_THROW(LefCombinedImporter(session.technology(), session.library()).import(good));
}

TEST_F(LefCombinedImporterTest, AcceptsMatchingSitesAcrossFilesAndRejectsConflicts)
{
  const auto technology = writeLef("technology.lef", kTechnology);
  const auto cells = writeLef("cells.lef", kCells);
  const auto repeat = writeLef("repeat.lef", "SITE core_site CLASS CORE ; SIZE 0.2 BY 1.8 ; SYMMETRY Y ; END core_site\n");
  const auto conflict = writeLef("conflict.lef", "SITE core_site CLASS CORE ; SIZE 0.3 BY 1.8 ; SYMMETRY Y ; END core_site\n");

  ChipSession combined;
  const std::array matching{technology, cells, repeat};
  LefCombinedImporter importer(combined.technology(), combined.library());
  ASSERT_NO_THROW(importer.import(matching));
  EXPECT_EQ(combined.library().siteStorage().sites().size(), 1u);

  ChipSession rejected;
  const std::array conflicting{technology, cells, conflict};
  EXPECT_THROW(LefCombinedImporter(rejected.technology(), rejected.library()).import(conflicting), std::runtime_error);
  EXPECT_FALSE(rejected.technology().globalStorage().hasUnits());
  EXPECT_TRUE(rejected.library().siteStorage().sites().empty());

  LefTechImporter(rejected.technology()).import(technology);
  EXPECT_THROW(LefLibraryImporter(rejected.technology(), rejected.library()).import(conflicting), std::runtime_error);
  EXPECT_TRUE(rejected.library().siteStorage().sites().empty());
  EXPECT_TRUE(rejected.library().cellMasterStorage().cellMasters().empty());
}

TEST_F(LefCombinedImporterTest, ChecksLibraryTargetAndTechnologyBeforePopulatingIt)
{
  ChipSession session;
  auto& tech = session.technology();
  auto& library = session.library();
  const auto cells = writeLef("cells.lef", kCells);
  std::ostringstream output;
  EXPECT_THROW(LefCombinedImporter(tech, library).import(std::span<const fs::path>{}), std::invalid_argument);
  EXPECT_THROW(LefLibraryImporter(tech, library).import(std::span<const fs::path>{}), std::invalid_argument);
  EXPECT_THROW(LefLibraryImporter(tech, library).import(cells), std::runtime_error);
  EXPECT_THROW(LefLibraryExporter::write(output, tech, library), std::logic_error);
  tech.globalStorage().setUnits({.flags = TechGlobalUnitsFlag::kHasNanoseconds, .nanoseconds = 1});
  EXPECT_THROW(LefLibraryImporter(tech, library).import(cells), std::runtime_error);
  EXPECT_THROW(LefLibraryExporter::write(output, tech, library), std::logic_error);
  EXPECT_TRUE(output.str().empty());
  tech.globalStorage().removeUnits();
  LefCombinedImporter combined(tech, library);
  const auto complete = writeLef("complete.lef", kTechnology, kCells);
  combined.import(complete);
  const auto master = library.cellMasterStorage().findCellMaster("INV");
  ASSERT_TRUE(master);
  EXPECT_THROW(combined.import(complete), std::logic_error);
  EXPECT_THROW(LefLibraryImporter(tech, library).import(cells), std::logic_error);
  EXPECT_EQ(library.cellMasterStorage().findCellMaster("INV"), master);
  EXPECT_EQ(library.masterTermStorage().masterTerms(master).size(), 2u);
  EXPECT_THROW(LefLibraryExporter::write(cells.parent_path(), tech, library), std::runtime_error);
  output.setstate(std::ios::badbit);
  EXPECT_THROW(LefLibraryExporter::write(output, tech, library), std::runtime_error);
}

TEST_F(LefCombinedImporterTest, ComparesLibraryUnitsAcrossFilesAndAgainstTechnology)
{
  constexpr std::string_view other_units = "UNITS DATABASE MICRONS 2000 ; END UNITS\n";
  const auto first = std::string("UNITS DATABASE MICRONS 1000 ; END UNITS\n") + std::string(kCells);
  expectLibraryRollback(other_units, "conflicting LEF DATABASE MICRONS", first);
  expectLibraryRollback(other_units, "conflicts with the Tech database");
  expectLibraryRollback("UNITS DATABASE MICRONS 1000.5 ; END UNITS\n", "must be a positive integer");
  ChipSession session;
  LefTechImporter(session.technology()).import(writeLef("tech.lef", kTechnology));
  const std::array files{writeLef("first.lef", first), writeLef("second.lef", "UNITS DATABASE MICRONS 1000 ; END UNITS\n")};
  LefLibraryImporter(session.technology(), session.library()).import(files);
  const auto& sites = session.library().siteStorage();
  EXPECT_EQ(sites.site(sites.findSite("core_site")).height, 1800);
}

TEST_F(LefCombinedImporterTest, UsesTechnologyDatabaseUnitsWhenLibrarySpecifiesOnlyTime)
{
  ChipSession session;
  auto& tech = session.technology();
  LefTechImporter(tech).import(writeLef("tech.lef", kTechnology));
  const auto cells = writeLef("cells.lef", "UNITS TIME NANOSECONDS 1 ; END UNITS\n", kCells);
  LefLibraryImporter(tech, session.library()).import(cells);

  EXPECT_EQ(tech.globalStorage().getUnits().database_units_per_micron, 1000);
  const auto& masters = session.library().cellMasterStorage();
  const auto inverter = masters.findCellMaster("INV");
  ASSERT_TRUE(inverter);
  EXPECT_EQ(masters.cellMaster(inverter).width, 400u);
  EXPECT_EQ(masters.cellMaster(inverter).height, 1800u);
}

TEST_F(LefCombinedImporterTest, ComparesSiteClassEachSymmetryAndBothRowPatterns)
{
  constexpr std::string_view plain = "SITE core_site CLASS CORE ; SIZE 1 BY 1 ; END core_site\n";
  constexpr std::string_view patterned = "SITE core_site CLASS CORE ; SIZE 1 BY 1 ; ROWPATTERN base N ; END core_site\n";
  for (const auto* fields : {"CLASS PAD ;", "CLASS CORE ; SYMMETRY X ;", "CLASS CORE ; SYMMETRY Y ;", "CLASS CORE ; SYMMETRY R90 ;"}) {
    expectLibraryRollback(std::string("SITE core_site ") + fields + " SIZE 1 BY 1 ; END core_site\n", "conflicting LEF SITE", plain);
  }
  expectLibraryRollback(patterned, "conflicting LEF SITE", plain);
  expectLibraryRollback(plain, "conflicting LEF SITE", patterned);
  expectLibraryRollback("SITE dup CLASS CORE ; SIZE 1 BY 1 ; END dup\nSITE dup CLASS CORE ; SIZE 1 BY 1 ; END dup\n", "duplicate LEF SITE");
  expectLibraryRollback("SITE neg CLASS CORE ; SIZE -1 BY 1 ; END neg\n", "SITE SIZE must be non-negative");
  expectLibraryRollback("SITE neg CLASS CORE ; SIZE 1 BY -1 ; END neg\n", "SITE SIZE must be non-negative");
}

TEST_F(LefCombinedImporterTest, RollsBackInvalidMasterReferencesAndDbuConversions)
{
  expectLibraryRollback("MACRO INV CLASS CORE ; END INV\n", "duplicate LEF MACRO");
  expectLibraryRollback("MACRO BAD SITE absent ; END BAD\n", "unknown SITE");
  expectLibraryRollback("MACRO BAD CLASS VIRTUAL ; END BAD\n", "unsupported LEF MACRO CLASS");
  expectLibraryRollback("MACRO BAD SIZE -0.001 BY 1 ; END BAD\n", "MACRO width must be non-negative");
  expectLibraryRollback("MACRO BAD SIZE 1 BY 4294967.296 ; END BAD\n", "MACRO height is outside uint32");
  expectLibraryRollback("MACRO BAD ORIGIN -2147483649 0 ; END BAD\n", "SI2 failed to parse");
  expectLibraryRollback("MACRO BAD ORIGIN 0 2147483648 ; END BAD\n", "SI2 failed to parse");
  expectLibraryRollback("MACRO BAD OBS LAYER M1 ; PATH -2147483.640 0 0 0 ; END END BAD\n", "geometry PATH is outside int32");
  expectLibraryRollback("MACRO BAD OBS LAYER M1 ; PATH 0 0 2147483.640 0 ; END END BAD\n", "geometry PATH is outside int32");
  expectLibraryRollback("MACRO BAD OBS LAYER M1 ; RECT -2147483.649 0 0 1 ; END END BAD\n", "RECT X1 is outside int32");
  expectLibraryRollback("MACRO BAD OBS VIA 0 0 missing ; END END BAD\n", "unknown Tech VIA");
  expectLibraryRollback("MACRO BAD PIN A PORT CLASS BLOCK ; VIA 0 0 V12 ; END END A END BAD\n", "unsupported LEF PORT CLASS");
}

TEST_F(LefCombinedImporterTest, RejectsEachConflictingAttributeOfASplitPin)
{
  constexpr std::string_view prefix = "MACRO SPLIT PIN DATA_IN DIRECTION INPUT ; USE SIGNAL ; SHAPE ABUTMENT ; END DATA_IN PIN DATA_IN ";
  for (const auto* attributes : {"DIRECTION OUTPUT ; USE SIGNAL ; SHAPE ABUTMENT ;", "DIRECTION INPUT ; USE CLOCK ; SHAPE ABUTMENT ;",
                                 "DIRECTION INPUT ; USE SIGNAL ; SHAPE RING ;"}) {
    expectLibraryRollback(std::string(prefix) + attributes + " END DATA_IN END SPLIT\n", "conflicting attributes: SPLIT/DATA_IN");
  }
}

TEST_F(LefCombinedImporterTest, PreservesWideOriginsUnsignedSizesAndAllSiteSymmetries)
{
  const auto cells = R"lef(
SITE virtual_site CLASS VIRTUAL ; SIZE 1 BY 2 ; SYMMETRY R90 ; END virtual_site
SITE pad_site CLASS PAD ; SIZE 2 BY 4 ; SYMMETRY Y ; END pad_site
SITE core_site CLASS CORE ; SIZE 1 BY 1 ; SYMMETRY X ; END core_site
MACRO WIDE CLASS PAD SPACER ; ORIGIN -2147483648 0 ; SIZE 4294967.295 BY 1 ; SITE pad_site ; END WIDE
MACRO TALL CLASS CORE SPACER ; ORIGIN 0 2147483647 ; SIZE 0 BY 1 ; SITE core_site ; END TALL
MACRO EMPTY END EMPTY
)lef";
  ChipSession source;
  auto& tech = source.technology();
  LefCombinedImporter(tech, source.library()).import(writeLef("wide.lef", kTechnology, cells));
  const auto path = writeLef("exported.lef", {});
  LefLibraryExporter::write(path, tech, source.library());
  LibraryStore restored(tech.techRegistry());
  LefLibraryImporter(tech, restored).import(path);
  const auto& sites = restored.siteStorage();
  const auto& masters = restored.cellMasterStorage();
  const auto& wide = masters.cellMaster(masters.findCellMaster("WIDE"));
  const auto& tall = masters.cellMaster(masters.findCellMaster("TALL"));
  EXPECT_EQ(wide.origin_x, -2147483648000LL);
  EXPECT_EQ(wide.width, 4294967295u);
  EXPECT_TRUE(wide.pad_filler);
  EXPECT_EQ(tall.origin_y, 2147483647000LL);
  EXPECT_EQ(tall.height, 1000u);
  EXPECT_TRUE(tall.core_filler);
  ASSERT_TRUE(wide.site);
  ASSERT_TRUE(tall.site);
  EXPECT_TRUE(sites.site(*wide.site).symmetry_y);
  EXPECT_TRUE(sites.site(*tall.site).symmetry_x);
  const auto& virtual_site = sites.site(sites.findSite("virtual_site"));
  EXPECT_EQ(virtual_site.site_class, LibrarySiteClass::kVirtual);
  EXPECT_TRUE(virtual_site.symmetry_r90);
  EXPECT_EQ(masters.cellMaster(masters.findCellMaster("EMPTY")).type, LibraryCellMasterType::kNone);
}

TEST_F(LefCombinedImporterTest, ExpandsIteratedPathsPolygonsAndViasBeforeRoundTrip)
{
  const auto cells = R"lef(
MACRO ARRAY_PORT
  PIN FEED DIRECTION FEEDTHRU ; USE ANALOG ; SHAPE FEEDTHRU ;
    PORT CLASS BUMP ;
      LAYER M1 ; WIDTH 0.021 ;
      PATH ITERATE 0.1 0.1 0.1 0.2 0.2 0.3 DO 2 BY 1 STEP 0.5 0 ;
      PATH 0.4 0.4 ;
      POLYGON ITERATE 0 0 0.1 0 0.1 0.1 0 0.1 DO 1 BY 2 STEP 0 0.5 ;
    END
    PORT CLASS NONE ; VIA ITERATE 0.1 0.2 V12 DO 2 BY 2 STEP 0.3 0.4 ; END
  END FEED
  DENSITY LAYER M1 ; RECT 0 0 1 1 0.25 ; END
END ARRAY_PORT
)lef";
  ChipSession source;
  auto& tech = source.technology();
  LefCombinedImporter combined(tech, source.library());
  combined.import(writeLef("iterated.lef", kTechnology, cells));
  ASSERT_EQ(combined.diagnostics().size(), 1u);
  EXPECT_EQ(combined.diagnostics().front().statement, "MACRO DENSITY");
  const auto path = writeLef("exported.lef", {});
  LefLibraryExporter::write(path, tech, source.library());
  LibraryStore restored(tech.techRegistry());
  LefLibraryImporter(tech, restored).import(path);
  const auto master = restored.cellMasterStorage().findCellMaster("ARRAY_PORT");
  const auto& terms = restored.masterTermStorage();
  const auto& pin = terms.masterTerm(terms.findMasterTerm(master, "FEED"));
  EXPECT_EQ(pin.direction, LibraryMasterTermDirection::kFeedThru);
  EXPECT_EQ(pin.use, LibraryMasterTermUse::kAnalog);
  EXPECT_EQ(pin.shape, LibraryMasterTermShape::kFeedThru);
  ASSERT_EQ(pin.ports.size(), 2u);
  const auto& first = restored.masterPortStorage().masterPort(pin.ports.front());
  EXPECT_EQ(first.port_class, LibraryMasterPortClass::kBump);
  ASSERT_EQ(first.layer_clauses.size(), 1u);
  const auto& geometry = first.layer_clauses.front().geometry;
  EXPECT_EQ(geometry.rects, (std::vector<Rect>{{90, 90, 110, 210}, {590, 90, 610, 210}, {390, 390, 410, 410}}));
  ASSERT_EQ(geometry.polygons.size(), 2u);
  EXPECT_EQ(geometry.polygons[1].points, (std::vector<Point>{{0, 500}, {100, 500}, {100, 600}, {0, 600}}));
  const auto& second = restored.masterPortStorage().masterPort(pin.ports.back());
  EXPECT_EQ(second.port_class, LibraryMasterPortClass::kNone);
  EXPECT_TRUE(second.layer_clauses.empty());
  const std::array<Point, 4> origins{{{100, 200}, {100, 600}, {400, 200}, {400, 600}}};
  ASSERT_EQ(second.vias.size(), origins.size());
  for (size_t index = 0; index < origins.size(); ++index) {
    EXPECT_EQ(second.vias[index].via, tech.viaMasterStorage().findViaMaster("V12"));
    EXPECT_EQ(second.vias[index].origin, origins[index]);
  }
}

TEST_F(LefCombinedImporterTest, ImportsLegacyPinAntennaMetricsAndCountsOmittedTimingArcs)
{
  const auto header = R"lef(VERSION 5.3 ;
NAMESCASESENSITIVE ON ; BUSBITCHARS "[]" ; DIVIDERCHAR "/" ;
)lef";
  const auto cells = R"lef(
MACRO GATE
  PIN IN1 DIRECTION INPUT ; ANTENNASIZE 0.125 ; ANTENNAMETALAREA 0.5 LAYER M1 ; ANTENNAMETALLENGTH 2.25 LAYER M2 ; END IN1
  PIN IN2 DIRECTION INPUT ; END IN2
  PIN OUT DIRECTION OUTPUT ; END OUT
  TIMING
    FROMPIN IN1 ; TOPIN OUT ;
    FROMPIN IN2 ; TOPIN OUT ;
  END TIMING
END GATE
)lef";
  ChipSession session;
  auto& tech = session.technology();
  auto& library = session.library();
  LefTechImporter(tech).import(writeLef("tech.lef", kTechnology));
  LefLibraryImporter importer(tech, library);
  importer.import(writeLef("legacy.lef", cells, {}, header));
  ASSERT_EQ(importer.diagnostics().size(), 1u);
  EXPECT_EQ(importer.diagnostics().front().statement, "MACRO TIMING");
  EXPECT_EQ(importer.diagnostics().front().occurrence_count, 2u);
  const auto master = library.cellMasterStorage().findCellMaster("GATE");
  const auto term = library.masterTermStorage().findMasterTerm(master, "IN1");
  const AntennaService antennas(library);
  const auto* antenna = antennas.masterTermAntenna(term);
  ASSERT_NE(antenna, nullptr);
  ASSERT_EQ(antenna->values.size(), 1u);
  EXPECT_EQ(antenna->values.front().metric, AntennaMetric::kSize);
  EXPECT_EQ(antenna->values.front().value, 0.125);
  ASSERT_EQ(antenna->layer_values.size(), 2u);
  EXPECT_EQ(antenna->layer_values[0].metric, AntennaMetric::kMetalArea);
  EXPECT_EQ(antenna->layer_values[0].layer, "M1");
  EXPECT_EQ(antenna->layer_values[0].value, 0.5);
  EXPECT_EQ(antenna->layer_values[1].metric, AntennaMetric::kMetalLength);
  EXPECT_EQ(antenna->layer_values[1].layer, "M2");
  EXPECT_EQ(antenna->layer_values[1].value, 2.25);
}

TEST_F(LefCombinedImporterTest, MergesSplitPinAreasByMetricLayerAndOxideAndKeepsCarLimits)
{
  const auto cells = R"lef(
MACRO SPLIT
  PIN OUT DIRECTION OUTPUT TRISTATE ; USE DATA ; SHAPE RING ;
    ANTENNADIFFAREA 0.125 ; ANTENNAPARTIALMETALAREA 0.5 LAYER M1 ;
    ANTENNAPARTIALMETALSIDEAREA 0.375 LAYER M1 ; ANTENNAPARTIALCUTAREA 0.75 LAYER V1 ;
    ANTENNAMODEL OXIDE1 ; ANTENNAGATEAREA 0.25 ; ANTENNAMAXAREACAR 2 LAYER M1 ;
    PORT CLASS CORE ; LAYER M1 ; RECT 0 0 1 1 ; END
  END OUT
  PIN OUT DIRECTION OUTPUT TRISTATE ; USE SIGNAL ; SHAPE RING ;
    ANTENNADIFFAREA 0.25 ; ANTENNAPARTIALMETALAREA 0.125 LAYER M1 ;
    ANTENNAMODEL OXIDE1 ; ANTENNAGATEAREA 0.5 ; ANTENNAMAXAREACAR 3 LAYER M1 ;
    ANTENNAMAXSIDEAREACAR 4 LAYER M1 ; ANTENNAMAXCUTCAR 5 LAYER V1 ;
    ANTENNAMODEL OXIDE2 ; ANTENNAGATEAREA 0.25 LAYER M2 ;
    PORT LAYER M2 ; RECT 0 0 1 1 ; END
  END OUT
END SPLIT
)lef";
  ChipSession source;
  auto& tech = source.technology();
  LefCombinedImporter combined(tech, source.library());
  combined.import(writeLef("split.lef", kTechnology, cells));
  ASSERT_EQ(combined.diagnostics().size(), 1u);
  EXPECT_EQ(combined.diagnostics().front().statement, "MACRO duplicate PIN normalized");
  const auto path = writeLef("exported.lef", {});
  LefLibraryExporter::write(path, tech, source.library());
  LibraryStore restored(tech.techRegistry());
  LefLibraryImporter(tech, restored).import(path);
  const auto master = restored.cellMasterStorage().findCellMaster("SPLIT");
  const auto& terms = restored.masterTermStorage();
  ASSERT_EQ(terms.masterTerms(master).size(), 1u);
  const auto term = terms.findMasterTerm(master, "OUT");
  EXPECT_EQ(terms.masterTerm(term).ports.size(), 2u);
  EXPECT_EQ(terms.masterTerm(term).direction, LibraryMasterTermDirection::kOutputTriState);
  EXPECT_EQ(terms.masterTerm(term).use, LibraryMasterTermUse::kSignal);
  EXPECT_EQ(terms.masterTerm(term).shape, LibraryMasterTermShape::kRing);
  const AntennaService antennas(restored);
  const auto* pin = antennas.masterTermAntenna(term);
  ASSERT_NE(pin, nullptr);
  ASSERT_EQ(pin->values.size(), 1u);
  EXPECT_EQ(pin->values.front().value, 0.375);
  ASSERT_EQ(pin->layer_values.size(), 3u);
  const auto partial = std::ranges::find(pin->layer_values, AntennaMetric::kPartialMetalArea, &AntennaLayerValue::metric);
  ASSERT_NE(partial, pin->layer_values.end());
  EXPECT_EQ(partial->value, 0.625);
  const auto* first = antennas.masterTermAntennaModel(term, "OXIDE1");
  ASSERT_NE(first, nullptr);
  ASSERT_EQ(first->values.size(), 1u);
  EXPECT_EQ(first->values.front().value, 0.75);
  ASSERT_EQ(first->layer_values.size(), 3u);
  const auto limit = std::ranges::find(first->layer_values, AntennaMetric::kMaxAreaCar, &AntennaLayerValue::metric);
  ASSERT_NE(limit, first->layer_values.end());
  EXPECT_EQ(limit->value, 3);
  const auto* second = antennas.masterTermAntennaModel(term, "OXIDE2");
  ASSERT_NE(second, nullptr);
  ASSERT_EQ(second->layer_values.size(), 1u);
  EXPECT_EQ(second->layer_values.front().layer, "M2");
  EXPECT_EQ(second->layer_values.front().value, 0.25);
}

TEST_F(LefCombinedImporterTest, AccumulatesUnqualifiedPinAntennaAreasAndPreservesOxideDeclaration)
{
  constexpr std::string_view cells = R"lef(
MACRO ANTENNA_CELL
  PIN A
    DIRECTION INPUT ;
    ANTENNAPARTIALMETALAREA 0.125 ;
    ANTENNAPARTIALMETALAREA 0.5 LAYER M1 ;
    ANTENNAPARTIALMETALAREA 0.25 ;
    ANTENNAPARTIALMETALAREA 0.125 LAYER M1 ;
    ANTENNAMODEL OXIDE1 ;
  END A
END ANTENNA_CELL
)lef";
  ChipSession session;
  auto& tech = session.technology();
  auto& library = session.library();
  LefTechImporter(tech).import(writeLef("tech.lef", kTechnology));
  LefLibraryImporter importer(tech, library);
  importer.import(writeLef("pin-antenna.lef", cells));
  EXPECT_TRUE(importer.diagnostics().empty());
  const auto exported = writeLef("pin-antenna-exported.lef", {});
  LefLibraryExporter::write(exported, tech, library);
  LibraryStore restored(tech.techRegistry());
  LefLibraryImporter(tech, restored).import(exported);

  for (const auto* store : {&library, &restored}) {
    const auto master = store->cellMasterStorage().findCellMaster("ANTENNA_CELL");
    ASSERT_TRUE(master);
    const auto term = store->masterTermStorage().findMasterTerm(master, "A");
    ASSERT_TRUE(term);
    const AntennaService antennas(*store);
    const auto* antenna = antennas.masterTermAntenna(term);
    ASSERT_NE(antenna, nullptr);
    ASSERT_EQ(antenna->values.size(), 1u);
    EXPECT_EQ(antenna->values.front().metric, AntennaMetric::kPartialMetalArea);
    EXPECT_DOUBLE_EQ(antenna->values.front().value, 0.375);
    ASSERT_EQ(antenna->layer_values.size(), 1u);
    EXPECT_EQ(antenna->layer_values.front().metric, AntennaMetric::kPartialMetalArea);
    EXPECT_EQ(antenna->layer_values.front().layer, "M1");
    EXPECT_DOUBLE_EQ(antenna->layer_values.front().value, 0.625);
    ASSERT_EQ(antenna->models.size(), 1u);
    const auto& model = antenna->models.front();
    EXPECT_EQ(model.oxide, "OXIDE1");
    EXPECT_TRUE(model.values.empty());
    EXPECT_TRUE(model.layer_values.empty());
  }
}

TEST_F(LefCombinedImporterTest, ExportsSupportedMasterSubclassesInCanonicalNameOrder)
{
  constexpr std::string_view classes[]{"COVER", "COVER BUMP", "RING", "BLOCK", "BLOCK BLACKBOX", "BLOCK SOFT", "PAD", "PAD INPUT",
                                       "PAD OUTPUT", "PAD INOUT", "PAD POWER", "PAD SPACER", "PAD AREAIO", "CORE", "CORE FEEDTHRU",
                                       "CORE TIEHIGH", "CORE TIELOW", "CORE SPACER", "CORE ANTENNACELL", "CORE WELLTAP", "ENDCAP PRE",
                                       "ENDCAP POST", "ENDCAP TOPLEFT", "ENDCAP TOPRIGHT", "ENDCAP BOTTOMLEFT", "ENDCAP BOTTOMRIGHT"};
  std::ostringstream input;
  for (size_t index = std::size(classes); index > 0; --index) {
    input << "MACRO CELL" << index + 10 << " CLASS " << classes[index - 1] << " ; END CELL" << index + 10 << '\n';
  }
  ChipSession session;
  LefCombinedImporter(session.technology(), session.library()).import(writeLef("types.lef", kTechnology, input.str()));
  std::ostringstream output;
  LefLibraryExporter::write(output, session.technology(), session.library());
  const auto text = output.str();
  size_t position = 0;
  for (size_t index = 0; index < std::size(classes); ++index) {
    const auto expected = "MACRO CELL" + std::to_string(index + 11) + "\n  CLASS " + std::string(classes[index]) + " ;";
    position = text.find(expected, position);
    ASSERT_NE(position, std::string::npos) << expected;
  }
}

TEST_F(LefCombinedImporterTest, RejectsUnrepresentableSiteFillerAndEmptyPort)
{
  ChipSession session;
  auto& tech = session.technology();
  auto& library = session.library();
  LefTechImporter(tech).import(writeLef("tech.lef", kTechnology));
  std::ostringstream output;
  auto& sites = library.siteStorage();
  const auto site = sites.createSite({.name = "extension", .overlap = true});
  EXPECT_THROW(LefLibraryExporter::write(output, tech, library), std::logic_error);
  sites.updateSite(site, {.name = "extension", .width = 10});
  EXPECT_THROW(LefLibraryExporter::write(output, tech, library), std::logic_error);
  sites.updateSite(site, {.name = "extension"});
  auto& masters = library.cellMasterStorage();
  const auto master = masters.createCellMaster({.name = "cell", .core_filler = true});
  EXPECT_THROW(LefLibraryExporter::write(output, tech, library), std::logic_error);
  masters.updateCellMaster(master, {.name = "cell", .pad_filler = true});
  EXPECT_THROW(LefLibraryExporter::write(output, tech, library), std::logic_error);
  masters.updateCellMaster(master, {.name = "cell"});
  const auto term = library.masterTermStorage().createMasterTerm(master, {.name = "IO"});
  EXPECT_NO_THROW(LefLibraryExporter::write(output, tech, library));
  static_cast<void>(library.masterPortStorage().createMasterPort(term, {}));
  EXPECT_THROW(LefLibraryExporter::write(output, tech, library), std::logic_error);
}

TEST(LefLibraryExporterTest, EmitsCornerSiteBareEndcapAndPinAttributesInDeclarationOrder)
{
  ChipSession session;
  auto& tech = session.technology();
  auto& library = session.library();
  tech.globalStorage().setUnits({.flags = TechGlobalUnitsFlag::kHasDatabaseUnitsPerMicron, .database_units_per_micron = 1000});
  const auto site = library.siteStorage().createSite(
      {.name = "EDGE", .width = 1250, .height = 2000, .site_class = LibrarySiteClass::kCorner, .symmetry_r90 = true});
  const auto master = library.cellMasterStorage().createCellMaster({.name = "CAP", .type = LibraryCellMasterType::kEndcap, .site = site});
  using Direction = LibraryMasterTermDirection;
  using Use = LibraryMasterTermUse;
  using Shape = LibraryMasterTermShape;
  auto& terms = library.masterTermStorage();
  ASSERT_TRUE(terms.createMasterTerm(master, {.name = "VDD", .direction = Direction::kInOut, .use = Use::kPower, .shape = Shape::kAbutment}));
  ASSERT_TRUE(terms.createMasterTerm(master, {.name = "VSS", .direction = Direction::kInOut, .use = Use::kGround, .shape = Shape::kRing}));
  ASSERT_TRUE(terms.createMasterTerm(master, {.name = "CK", .direction = Direction::kInput, .use = Use::kClock}));
  ASSERT_TRUE(terms.createMasterTerm(master, {.name = "CONST", .direction = Direction::kOutput, .use = Use::kTieOff}));
  ASSERT_TRUE(terms.createMasterTerm(master, {.name = "TEST", .direction = Direction::kFeedThru, .use = Use::kScan, .shape = Shape::kFeedThru}));
  ASSERT_TRUE(terms.createMasterTerm(master, {.name = "RST", .use = Use::kReset}));
  ASSERT_TRUE(terms.createMasterTerm(master, {.name = "DATA", .direction = Direction::kOutputTriState, .use = Use::kSignal}));
  ASSERT_TRUE(terms.createMasterTerm(master, {.name = "REF", .use = Use::kAnalog}));
  ASSERT_TRUE(terms.createMasterTerm(master, {.name = "NC"}));
  std::ostringstream output;
  LefLibraryExporter::write(output, tech, library);
  EXPECT_EQ(output.str(), R"lef(VERSION 5.8 ;
BUSBITCHARS "[]" ;
DIVIDERCHAR "/" ;
UNITS DATABASE MICRONS 1000 ; END UNITS

SITE EDGE
  CLASS CORNER ;
  SYMMETRY R90 ;
  SIZE 1.25 BY 2 ;
END EDGE

MACRO CAP
  CLASS ENDCAP ;
  SITE EDGE ;
  PIN VDD
    DIRECTION INOUT ;
    USE POWER ;
    SHAPE ABUTMENT ;
  END VDD
  PIN VSS
    DIRECTION INOUT ;
    USE GROUND ;
    SHAPE RING ;
  END VSS
  PIN CK
    DIRECTION INPUT ;
    USE CLOCK ;
  END CK
  PIN CONST
    DIRECTION OUTPUT ;
    USE TIEOFF ;
  END CONST
  PIN TEST
    DIRECTION FEEDTHRU ;
    USE SCAN ;
    SHAPE FEEDTHRU ;
  END TEST
  PIN RST
    USE RESET ;
  END RST
  PIN DATA
    DIRECTION OUTPUT TRISTATE ;
    USE SIGNAL ;
  END DATA
  PIN REF
    USE ANALOG ;
  END REF
  PIN NC
  END NC
END CAP

END LIBRARY
)lef");
}

TEST(LefLibraryExporterTest, RejectsLayerOnlyAntennaMetricAndWritesLegacyPinMetricsAfterCorrection)
{
  ChipSession session;
  auto& tech = session.technology();
  auto& library = session.library();
  tech.globalStorage().setUnits({.flags = TechGlobalUnitsFlag::kHasDatabaseUnitsPerMicron, .database_units_per_micron = 1000});
  ASSERT_TRUE(tech.createRoutingLayer({.name = "M1"}));
  const auto master = library.cellMasterStorage().createCellMaster({.name = "BUF"});
  const auto pin = library.masterTermStorage().createMasterTerm(master, {.name = "IN"});
  AntennaService antennas(library);
  antennas.setMasterTermAntenna(pin, {.values = {{.metric = AntennaMetric::kAreaRatio, .value = 2}}});
  std::ostringstream rejected;
  EXPECT_THROW(LefLibraryExporter::write(rejected, tech, library), std::invalid_argument);
  EXPECT_EQ(rejected.str().find("END LIBRARY"), std::string::npos);
  antennas.setMasterTermAntenna(pin, {.values = {{.metric = AntennaMetric::kSize, .value = 0.125}},
                                     .layer_values = {{.metric = AntennaMetric::kMetalArea, .layer = "M1", .value = 0.25},
                                                      {.metric = AntennaMetric::kMetalLength, .value = 3.5}},
                                     .models = {{.values = {{.metric = AntennaMetric::kGateArea, .value = 0.5}}}}});
  std::ostringstream output;
  LefLibraryExporter::write(output, tech, library);
  EXPECT_TRUE(output.view().ends_with(R"lef(MACRO BUF
  PIN IN
    ANTENNASIZE 0.125 ;
    ANTENNAMETALAREA 0.25 LAYER M1 ;
    ANTENNAMETALLENGTH 3.5 ;
    ANTENNAGATEAREA 0.5 ;
  END IN
END BUF

END LIBRARY
)lef")) << output.str();
}

TEST(LefLibraryExporterTest, RejectsRestoredZeroScaleAndTruncatedPortPolygonBeforeSuccessfulRetry)
{
  ChipSession session;
  auto& tech = session.technology();
  auto& library = session.library();
  tech.techRegistry().registry().emplace<TechGlobalUnits>(
      tech.techRootId().entity(), TechGlobalUnits{.flags = TechGlobalUnitsFlag::kHasDatabaseUnitsPerMicron, .database_units_per_micron = 0});
  std::ostringstream invalid_scale;
  EXPECT_THROW(LefLibraryExporter::write(invalid_scale, tech, library), std::logic_error);
  EXPECT_TRUE(invalid_scale.str().empty());
  tech.globalStorage().setUnits({.flags = TechGlobalUnitsFlag::kHasDatabaseUnitsPerMicron, .database_units_per_micron = 1000});
  const auto metal = tech.createRoutingLayer({.name = "M1"});
  const auto master = library.cellMasterStorage().createCellMaster({.name = "INV"});
  const auto pin = library.masterTermStorage().createMasterTerm(master, {.name = "Y"});
  LibraryMasterPort port{.port_class = LibraryMasterPortClass::kBump};
  auto& clause = port.layer_clauses.emplace_back();
  clause.layer = TechLayerId{metal.entity()};
  clause.geometry.polygons.push_back({.points = {{0, 0}, {200, 0}, {200, 100}}});
  const auto id = library.masterPortStorage().createMasterPort(pin, port);
  auto& restored = library.libraryRegistry().registry().get<LibraryMasterPort>(id.entity());
  restored.layer_clauses.front().geometry.polygons.front().points.pop_back();
  std::ostringstream truncated;
  EXPECT_THROW(LefLibraryExporter::write(truncated, tech, library), std::logic_error);
  EXPECT_EQ(truncated.str().find("POLYGON"), std::string::npos);
  library.masterPortStorage().updateMasterPort(id, port);
  std::ostringstream output;
  LefLibraryExporter::write(output, tech, library);
  EXPECT_NE(output.str().find("    PORT\n      CLASS BUMP ;\n      LAYER M1 ;\n        POLYGON 0 0 0.2 0 0.2 0.1 ;\n    END\n"),
            std::string::npos) << output.str();
}

TEST_F(LefCombinedImporterTest, Ics55V2EquivalenceAndTiming)
{
  const auto& root = test::kIcsRoot;
  if (root.empty()) {
    GTEST_SKIP() << "set ECCDB_ICS55_V2_ROOT to the ICS55 v2 PDK";
  }
  const auto technology = root / "prtech/techLEF/N551P6M_ecos.lef";
  ASSERT_TRUE(fs::is_regular_file(technology)) << technology;

  std::vector<fs::path> files{technology};
  for (const std::string_view variant : {"SVT", "LVT", "HVT"}) {
    const auto directory = root / "IP/STD_cell" / ("ICsprout55_SC9T_BASIC_" + std::string(variant)) / "lef";
    ASSERT_TRUE(fs::is_directory(directory)) << directory;
    std::vector<fs::path> variant_files;
    for (const auto& entry : fs::directory_iterator(directory)) {
      if (entry.is_regular_file() && entry.path().extension() == ".lef") {
        variant_files.push_back(entry.path());
      }
    }
    ASSERT_FALSE(variant_files.empty()) << directory;
    std::sort(variant_files.begin(), variant_files.end());
    files.insert(files.end(), variant_files.begin(), variant_files.end());
  }

  constexpr size_t kTrials = 5;
  std::array<int64_t, kTrials> one_pass{};
  std::array<int64_t, kTrials> two_pass{};
  const auto time = [](auto&& import) {
    const auto start = Clock::now();
    import();
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
  };

  for (size_t trial = 0; trial < kTrials; ++trial) {
    ChipSession combined;
    ChipSession separate;
    LefCombinedImporter combined_importer(combined.technology(), combined.library());
    LefLibraryImporter library_importer(separate.technology(), separate.library());
    const auto run_one_pass = [&] { one_pass[trial] = time([&] { combined_importer.import(files); }); };
    const auto run_two_pass = [&] {
      two_pass[trial] = time([&] {
        LefTechImporter(separate.technology()).import(files);
        library_importer.import(files);
      });
    };
    if (trial % 2 == 0) {
      run_one_pass();
      run_two_pass();
    } else {
      run_two_pass();
      run_one_pass();
    }
    if (trial == 0) {
      expectEquivalent(combined, separate, combined_importer.diagnostics(), library_importer.diagnostics());
      const auto masters = combined.library().cellMasterStorage().cellMasters().size();
      std::cout << "ICS55 v2 byte-identical technology and library archives from " << files.size() << " LEFs, "
                << combined.technology().layerSequence().size() << " process layers, " << combined.library().siteStorage().sites().size()
                << " sites and " << masters << " macros\n";
      EXPECT_GE(masters, 2157u);
    }
  }

  std::sort(one_pass.begin(), one_pass.end());
  std::sort(two_pass.begin(), two_pass.end());
  const auto one = one_pass[kTrials / 2];
  const auto two = two_pass[kTrials / 2];
  const double speedup = static_cast<double>(two) / static_cast<double>(one);
  std::cout << "ICS55 v2 median wall clock (" << kTrials << " trials) 1-pass=" << one << " ns, 2-pass=" << two
            << " ns, speedup=" << std::fixed << std::setprecision(6) << speedup
            << "x, time reduction=" << (1.0 - static_cast<double>(one) / static_cast<double>(two)) * 100.0 << "%\n";
}

}  // namespace
}  // namespace eccdb
