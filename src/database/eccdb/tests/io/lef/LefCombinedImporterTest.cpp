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
#include <stdexcept>
#include <string_view>
#include <vector>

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

  fs::path writeLef(const char* name, std::string_view body, std::string_view following = {})
  {
    const auto path = _directory / name;
    std::ofstream output(path);
    output << kHeader << body << following << kEnd;
    output.close();
    if (!output) {
      throw std::runtime_error("could not write " + path.string());
    }
    return path;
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

TEST_F(LefCombinedImporterTest, Ics55V2EquivalenceAndTiming)
{
  const fs::path root = "/tmp/ics55_v2_pdk_root";
  const auto technology = root / "prtech/techLEF/N551P6M_ecos.lef";
  if (!fs::exists(technology)) {
    GTEST_SKIP() << "ICS55 v2 technology LEF is unavailable";
  }

  std::vector<fs::path> files{technology};
  for (const std::string_view variant : {"SVT", "LVT", "HVT"}) {
    const auto directory = root / "IP/STD_cell" / ("ICsprout55_SC9T_BASIC_" + std::string(variant)) / "lef";
    if (!fs::exists(directory)) {
      GTEST_SKIP() << "ICS55 v2 cell LEF directory is unavailable: " << directory;
    }
    std::vector<fs::path> variant_files;
    for (const auto& entry : fs::directory_iterator(directory)) {
      if (entry.is_regular_file() && entry.path().extension() == ".lef") {
        variant_files.push_back(entry.path());
      }
    }
    if (variant_files.empty()) {
      GTEST_SKIP() << "ICS55 v2 cell LEFs are unavailable in " << directory;
    }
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
