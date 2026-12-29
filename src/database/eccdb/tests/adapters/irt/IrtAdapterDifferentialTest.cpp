// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include <gtest/gtest.h>
#include <gtest/gtest-spi.h>
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>

#include <any>
#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <regex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#include "DataManager.hpp"
#include "Database.hpp"
#include "DRCDesignSource.hpp"
#include "DRCInterface.hpp"
#include "IdrcWrappedDatabaseCompare.h"
#include "IrtWrappedDatabaseCompare.h"
#include "ExactEgr.hpp"
#include "FastEgr.hpp"
#include "adapters/irt/NativeExactEgr.h"
#include "adapters/irt/NativeExactEgrDetail.h"
#include "adapters/irt/NativeFastEgr.h"
#include "ViaMaster.hpp"
#include "adapters/idrc/DRCInterfaceEccdb.h"
#include "adapters/irt/RTInterfaceEccdb.h"
#include "Logger.hpp"
#include "RTInterface.hpp"
#include "../../../service/context/DatabaseContext.h"
#include "design/DesignStore.h"
#include "def/DefDesignExporter.h"
#include "def/DefDesignImporter.h"
#include "lef/LefLibraryImporter.h"
#include "lef/LefTechImporter.h"
#include "library/LibraryStore.h"
#include "StructuredDesignSemanticDiffer.h"
#include "tech/TechStore.h"

namespace irt {
namespace {

std::filesystem::path envPath(const char* name)
{
  if (const char* value = std::getenv(name); value != nullptr && value[0] != '\0') {
    return value;
  }
  return {};
}

int32_t routingThreadNumber()
{
  constexpr int32_t kDefaultThreadNumber = 1;
  const char* value = std::getenv("ECCDB_RT_THREAD_NUMBER");
  if (value == nullptr || value[0] == '\0') {
    return kDefaultThreadNumber;
  }

  const std::string text(value);
  std::size_t consumed = 0;
  const int parsed = std::stoi(text, &consumed);
  if (consumed != text.size() || parsed <= 0) {
    throw std::invalid_argument("ECCDB_RT_THREAD_NUMBER must be a positive integer");
  }
  return parsed;
}

std::filesystem::path ispd18Source()
{
  return envPath("ECCDB_ISPD18_ROOT");
}

std::filesystem::path ispd19Source()
{
  return envPath("ECCDB_ISPD19_ROOT");
}

struct Ispd18Case
{
  std::string name;
};

enum class IspdCorpus
{
  k2018,
  k2019
};

struct IspdRoutedWritebackCase
{
  std::string parameter_name;
  std::string design_name;
  IspdCorpus corpus = IspdCorpus::k2018;
  uint32_t component_count = 0;
  uint32_t component_limit = 100000;
};

void PrintTo(const IspdRoutedWritebackCase& test_case, std::ostream* output)
{
  *output << test_case.parameter_name << " (" << test_case.design_name << ", components=" << test_case.component_count << ')';
}

class TemporaryWorkspace
{
 public:
  TemporaryWorkspace()
  {
    _directory = std::filesystem::path(testing::TempDir()) / ("irt-adapter-diff-" + std::to_string(getpid()));
    std::filesystem::remove_all(_directory);
    std::filesystem::create_directories(_directory);
  }

  ~TemporaryWorkspace()
  {
    if (std::getenv("ECCDB_KEEP_TEMP") != nullptr) {
      std::cerr << "preserving temporary workspace: " << _directory << '\n';
      return;
    }
    std::error_code error;
    std::filesystem::remove_all(_directory, error);
  }

  [[nodiscard]] std::filesystem::path path(std::string_view name) const { return _directory / name; }

 private:
  std::filesystem::path _directory;
};

constexpr std::string_view kGeneratedViaLef = R"LEF(VERSION 5.8 ;
BUSBITCHARS "[]" ;
DIVIDERCHAR "/" ;
UNITS
  DATABASE MICRONS 1000 ;
END UNITS
MANUFACTURINGGRID 0.001 ;

LAYER M1
  TYPE ROUTING ;
  DIRECTION HORIZONTAL ;
  PITCH 0.20 ;
  WIDTH 0.10 ;
  MINWIDTH 0.10 ;
  AREA 0.01 ;
  SPACING 0.10 ;
END M1
LAYER V1
  TYPE CUT ;
  SPACING 0.10 ;
END V1
LAYER M2
  TYPE ROUTING ;
  DIRECTION VERTICAL ;
  PITCH 0.20 ;
  WIDTH 0.10 ;
  MINWIDTH 0.10 ;
  AREA 0.01 ;
  SPACING 0.10 ;
END M2

VIA VIA12 DEFAULT
  LAYER M1 ;
    RECT -0.08 -0.08 0.08 0.08 ;
  LAYER V1 ;
    RECT -0.04 -0.04 0.04 0.04 ;
  LAYER M2 ;
    RECT -0.08 -0.08 0.08 0.08 ;
END VIA12

VIARULE GEN12 GENERATE
  LAYER M1 ;
    ENCLOSURE 0.03 0.04 ;
  LAYER V1 ;
    RECT -0.05 -0.06 0.05 0.06 ;
    SPACING 0.02 BY 0.03 ;
  LAYER M2 ;
    ENCLOSURE 0.05 0.06 ;
END GEN12

SITE CORE
  CLASS CORE ;
  SYMMETRY X Y ;
  SIZE 0.20 BY 0.40 ;
END CORE
END LIBRARY
)LEF";

constexpr std::string_view kGeneratedViaDef = R"DEF(VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN generated_via_wrap ;
UNITS DISTANCE MICRONS 1000 ;

DIEAREA ( 0 0 ) ( 2000 2000 ) ;
ROW ROW0 CORE 0 0 N DO 10 BY 1 STEP 200 0 ;
TRACKS Y 100 DO 10 STEP 200 LAYER M1 ;
TRACKS X 100 DO 10 STEP 200 LAYER M2 ;

VIAS 1 ;
- GENERATED12
  + VIARULE GEN12
  + CUTSIZE 100 120
  + LAYERS M1 V1 M2
  + CUTSPACING 20 30
  + ENCLOSURE 30 40 50 60
  + ROWCOL 2 3
  ;
END VIAS

COMPONENTS 0 ;
END COMPONENTS
PINS 0 ;
END PINS
SPECIALNETS 1 ;
- VDD
  + USE POWER
  + ROUTED M1 0 + SHAPE STRIPE ( 1000 1000 ) GENERATED12
  ;
END SPECIALNETS
NETS 0 ;
END NETS
END DESIGN
)DEF";

constexpr std::string_view kWritebackDef = R"DEF(VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN irt_writeback ;
UNITS DISTANCE MICRONS 1000 ;

DIEAREA ( 0 0 ) ( 2000 2000 ) ;
ROW ROW0 CORE 0 0 N DO 10 BY 1 STEP 200 0 ;
TRACKS Y 100 DO 10 STEP 200 LAYER M1 ;
TRACKS X 100 DO 10 STEP 200 LAYER M2 ;
GCELLGRID X 0 DO 11 STEP 200 ;
GCELLGRID Y 0 DO 11 STEP 200 ;

COMPONENTS 0 ;
END COMPONENTS
PINS 4 ;
- A + NET a_net + DIRECTION INPUT + USE SIGNAL
  + PORT
    + LAYER M1 ( -50 -50 ) ( 50 50 )
    + PLACED ( 200 200 ) N
  ;
- B + NET a_net + DIRECTION OUTPUT + USE SIGNAL
  + PORT
    + LAYER M2 ( -50 -50 ) ( 50 50 )
    + PLACED ( 800 800 ) N
  ;
- Y + NET z_net + DIRECTION INPUT + USE SIGNAL
  + PORT
    + LAYER M2 ( -50 -50 ) ( 50 50 )
    + PLACED ( 1200 400 ) N
  ;
- Z + NET z_net + DIRECTION OUTPUT + USE SIGNAL
  + PORT
    + LAYER M2 ( -50 -50 ) ( 50 50 )
    + PLACED ( 1200 1400 ) N
  ;
END PINS
SPECIALNETS 1 ;
- VDD
  + USE POWER
  + ROUTED M1 100 ( 1000 1000 ) VIA12
  ;
END SPECIALNETS
NETS 2 ;
- z_net ( PIN Y ) ( PIN Z )
  + USE SIGNAL
  + ROUTED M1 ( 1200 400 ) ( 1400 400 )
  ;
- a_net ( PIN A ) ( PIN B )
  + USE SIGNAL
  + ROUTED M1 ( 200 200 ) ( 400 200 )
  ;
END NETS
END DESIGN
)DEF";

std::string writebackDefWithDesignVia()
{
  auto text = std::string{kWritebackDef};
  constexpr std::string_view components = "COMPONENTS 0 ;";
  const auto position = text.find(components);
  if (position == std::string::npos) {
    throw std::runtime_error("missing COMPONENTS section in writeback DEF fixture");
  }
  text.insert(position, R"DEF(VIAS 1 ;
- DESIGN12
  + RECT M1 ( -80 -80 ) ( 80 80 )
  + RECT V1 ( -40 -40 ) ( 40 40 )
  + RECT M2 ( -80 -80 ) ( 80 80 )
  ;
END VIAS

)DEF");
  return text;
}

std::string readText(const std::filesystem::path& path)
{
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    throw std::runtime_error("cannot read file: " + path.string());
  }
  std::ostringstream contents;
  contents << input.rdbuf();
  return contents.str();
}

void writeText(const std::filesystem::path& path, std::string_view contents)
{
  std::ofstream output(path, std::ios::binary | std::ios::trunc);
  if (!output) {
    throw std::runtime_error("cannot write file: " + path.string());
  }
  output << contents;
  if (!output) {
    throw std::runtime_error("cannot flush file: " + path.string());
  }
}

template <typename Callback>
std::string replaceAll(const std::string& text, const std::regex& pattern, Callback callback)
{
  std::string result;
  std::sregex_iterator begin(text.begin(), text.end(), pattern);
  std::sregex_iterator end;
  std::size_t last = 0;
  for (auto it = begin; it != end; ++it) {
    result.append(text, last, static_cast<std::size_t>(it->position()) - last);
    result += callback(*it);
    last = static_cast<std::size_t>(it->position() + it->length());
  }
  result.append(text, last, std::string::npos);
  return result;
}

void writeOriginShiftedDef(const std::filesystem::path& input, const std::filesystem::path& output)
{
  const std::string text = readText(input);
  static const std::regex diearea_re(R"(DIEAREA\s*\(\s*(-?\d+)\s+(-?\d+)\s*\)\s*\(\s*(-?\d+)\s+(-?\d+)\s*\))");
  std::smatch match;
  if (!std::regex_search(text, match, diearea_re)) {
    writeText(output, text);
    return;
  }

  const int32_t origin_x = std::stoi(match[1].str());
  const int32_t origin_y = std::stoi(match[2].str());
  if (origin_x == 0 && origin_y == 0) {
    writeText(output, text);
    return;
  }

  static const std::regex pair_re(R"(\(\s*(-?\d+)\s+(-?\d+)\s*\))");
  std::string shifted = replaceAll(text, pair_re, [origin_x, origin_y](const std::smatch& found) {
    const int32_t x = std::stoi(found[1].str()) - origin_x;
    const int32_t y = std::stoi(found[2].str()) - origin_y;
    return "( " + std::to_string(x) + " " + std::to_string(y) + " )";
  });

  static const std::regex row_re(R"((ROW\s+\S+\s+\S+\s+)(-?\d+)(\s+)(-?\d+))");
  shifted = replaceAll(shifted, row_re, [origin_x, origin_y](const std::smatch& found) {
    return found[1].str() + std::to_string(std::stoi(found[2].str()) - origin_x) + found[3].str()
           + std::to_string(std::stoi(found[4].str()) - origin_y);
  });

  static const std::regex track_re(R"((TRACKS\s+)([XY])(\s+)(-?\d+))");
  shifted = replaceAll(shifted, track_re, [origin_x, origin_y](const std::smatch& found) {
    const int32_t origin = found[2] == "X" ? origin_x : origin_y;
    return found[1].str() + found[2].str() + found[3].str() + std::to_string(std::stoi(found[4].str()) - origin);
  });

  static const std::regex gcell_re(R"((GCELLGRID\s+)([XY])(\s+)(-?\d+))");
  shifted = replaceAll(shifted, gcell_re, [origin_x, origin_y](const std::smatch& found) {
    const int32_t origin = found[2] == "X" ? origin_x : origin_y;
    return found[1].str() + found[2].str() + found[3].str() + std::to_string(std::stoi(found[4].str()) - origin);
  });

  writeText(output, shifted);
}

void writeUniformRoutingGridLef(const std::filesystem::path& input, const std::filesystem::path& output, std::string_view pitch,
                                std::string_view offset)
{
  const std::string text = readText(input);
  const std::string pitch_text{pitch};
  const std::string offset_text{offset};
  static const std::regex pitch_pair_re(R"((\bPITCH\s+)([0-9.]+)(\s+)([0-9.]+)(\s*;))");
  static const std::regex pitch_scalar_re(R"((\bPITCH\s+)([0-9.]+)(\s*;))");
  static const std::regex offset_re(R"(\n[ \t]*OFFSET\s+[0-9.]+(?:\s+[0-9.]+)?\s*;)");
  if (!std::regex_search(text, pitch_pair_re) && !std::regex_search(text, pitch_scalar_re)) {
    throw std::runtime_error("missing routing PITCH in " + input.string());
  }
  auto normalized = std::regex_replace(text, offset_re, "");
  normalized = replaceAll(normalized, pitch_pair_re, [&pitch_text, &offset_text](const std::smatch& found) {
    return found[1].str() + pitch_text + found[3].str() + pitch_text + found[5].str() + "\n  OFFSET " + offset_text + ' '
           + offset_text + " ;";
  });
  normalized = replaceAll(normalized, pitch_scalar_re, [&pitch_text, &offset_text](const std::smatch& found) {
    return found[1].str() + pitch_text + found[3].str() + "\n  OFFSET " + offset_text + " ;";
  });
  writeText(output, normalized);
}

std::pair<std::filesystem::path, std::filesystem::path> ispd18LefDef(const std::filesystem::path& root, const Ispd18Case& test_case)
{
  const auto lef = root / test_case.name / (test_case.name + ".input.lef");
  const auto def = root / test_case.name / (test_case.name + ".input.def");
  if (!std::filesystem::exists(lef) || !std::filesystem::exists(def)) {
    throw std::runtime_error("missing ISPD18 lef/def for " + test_case.name);
  }
  return {lef, def};
}

std::pair<std::filesystem::path, std::filesystem::path> ispd19LefDef(const std::filesystem::path& root, std::string_view case_name)
{
  const auto directory = root / case_name;
  const auto lef = directory / (std::string(case_name) + ".input.lef");
  const auto def = directory / (std::string(case_name) + ".input.def");
  if (!std::filesystem::exists(lef) || !std::filesystem::exists(def)) {
    throw std::runtime_error("missing ISPD19 lef/def for " + std::string(case_name));
  }
  return {lef, def};
}

class EccdbDesignFixture
{
 public:
  EccdbDesignFixture(const std::filesystem::path& lef, const std::filesystem::path& def)
      : library(technology.techRegistry()), design(technology.techRegistry(), library.libraryRegistry())
  {
    eccdb::LefTechImporter(technology).import(lef);
    eccdb::LefLibraryImporter(technology, library).import(lef);
    eccdb::DefDesignImporter(design).import(def);
  }

  eccdb::TechStore technology;
  eccdb::LibraryStore library;
  eccdb::DesignStore design;
};

struct RtSessionCleanup
{
  ~RtSessionCleanup()
  {
    RTI.abortRT();
    eccdb::adapters::bindRtSource(RTI, nullptr);
  }
};

int32_t rtNetIndex(std::string_view name)
{
  auto& nets = RTDM.getDatabase().get_net_list();
  for (int32_t index = 0; index < static_cast<int32_t>(nets.size()); ++index) {
    if (nets[static_cast<std::size_t>(index)].get_net_name() == name) {
      return index;
    }
  }
  throw std::runtime_error("missing RT net: " + std::string{name});
}

int32_t rtRoutingLayerIndex(std::string_view name)
{
  auto& layers = RTDM.getDatabase().get_routing_layer_list();
  for (int32_t index = 0; index < static_cast<int32_t>(layers.size()); ++index) {
    if (layers[static_cast<std::size_t>(index)].get_layer_name() == name) {
      return index;
    }
  }
  throw std::runtime_error("missing RT routing layer: " + std::string{name});
}

void injectWritebackResults(bool include_z_net = true)
{
  const int32_t a_net = rtNetIndex("a_net");
  const int32_t m1 = rtRoutingLayerIndex("M1");
  const int32_t m2 = rtRoutingLayerIndex("M2");

  auto& detailed_results = RTDM.getDatabase().get_net_detailed_result_map();
  if (include_z_net) {
    const int32_t z_net = rtNetIndex("z_net");
    detailed_results[z_net].emplace_back(LayerCoord{1200, 400, m2}, LayerCoord{1200, 1400, m2});
  }
  detailed_results[a_net].emplace_back(LayerCoord{800, 200, m1}, LayerCoord{800, 200, m2});
  detailed_results[a_net].emplace_back(LayerCoord{200, 200, m1}, LayerCoord{800, 200, m1});

  auto& patch = RTDM.getDatabase().get_net_detailed_patch_map()[a_net].emplace_back();
  patch.set_layer_idx(m2);
  patch.set_real_rect(PlanarRect{750, 150, 850, 250});
}

void runInjectedWriteback(const std::filesystem::path& temp_directory, eccdb::DesignStore* design = nullptr,
                          eccdb::TechStore* technology = nullptr, eccdb::LibraryStore* library = nullptr,
                          eccdb::DatabaseContext* context = nullptr, bool include_z_net = true, bool commit = true)
{
  Logger::initInst();
  if (context != nullptr) {
    eccdb::adapters::bindRtSource(RTI, context);
  } else {
    eccdb::adapters::bindRtSource(RTI, design, technology, library);
  }
  std::map<std::string, std::any> config{{"-temp_directory_path", temp_directory.string()},
                                         {"-thread_number", 1},
                                         {"-output_inter_result", 0},
                                         {"-enable_notification", 0},
                                         {"-enable_timing", 0}};
  RTI.initRT(config);
  injectWritebackResults(include_z_net);
  if (commit) {
    RTI.destroyRT();
  } else {
    RTI.abortRT();
  }
  eccdb::adapters::bindRtSource(RTI, static_cast<eccdb::DatabaseContext*>(nullptr));
}

void expectWritebackSemanticsEqual(const eccdb::DesignStore& expected, const eccdb::DesignStore& actual,
                                   bool compare_vias = true)
{
  const auto expected_snapshot = eccdb::test::makeDesignSemanticSnapshot(expected);
  const auto actual_snapshot = eccdb::test::makeDesignSemanticSnapshot(actual);
  EXPECT_EQ(expected_snapshot.component_counts, actual_snapshot.component_counts);
  EXPECT_EQ(expected_snapshot.global, actual_snapshot.global);
  EXPECT_EQ(expected_snapshot.track_grids, actual_snapshot.track_grids);
  EXPECT_EQ(expected_snapshot.gcell_grids, actual_snapshot.gcell_grids);
  EXPECT_EQ(expected_snapshot.instances, actual_snapshot.instances);
  EXPECT_EQ(expected_snapshot.instance_pins, actual_snapshot.instance_pins);
  EXPECT_EQ(expected_snapshot.io_pins, actual_snapshot.io_pins);
  if (compare_vias) {
    EXPECT_EQ(expected_snapshot.vias, actual_snapshot.vias);
  }
  EXPECT_EQ(expected_snapshot.non_default_rules, actual_snapshot.non_default_rules);
  EXPECT_EQ(expected_snapshot.nets, actual_snapshot.nets);
  EXPECT_EQ(expected_snapshot.regions, actual_snapshot.regions);
  EXPECT_EQ(expected_snapshot.groups, actual_snapshot.groups);
  EXPECT_EQ(expected_snapshot.blockages, actual_snapshot.blockages);
  EXPECT_EQ(expected_snapshot.fills, actual_snapshot.fills);
  eccdb::test::expectStructuredNetSemantics(expected, actual);
}

using DrcShapeKey = std::tuple<std::string, int32_t, bool, int32_t, int32_t, int32_t, int32_t>;

std::vector<std::string> eccdbNetNames(const eccdb::DesignStore& design)
{
  std::vector<std::string> names;
  for (const auto net : design.netlistStorage().regularNets()) {
    names.push_back(design.netlistStorage().net(net).name);
  }
  for (const auto net : design.netlistStorage().specialNets()) {
    names.push_back(design.netlistStorage().net(net).name);
  }
  return names;
}

std::vector<DrcShapeKey> canonicalDrcShapes(const std::vector<ids::Shape>& shapes, const std::vector<std::string>& net_names)
{
  std::vector<DrcShapeKey> result;
  result.reserve(shapes.size());
  for (const auto& shape : shapes) {
    const auto net_index = static_cast<size_t>(shape.net_idx);
    result.emplace_back(shape.net_idx >= 0 && net_index < net_names.size() ? net_names[net_index] : "<invalid>", shape.layer_idx,
                        shape.is_routing, shape.ll_x, shape.ll_y, shape.ur_x, shape.ur_y);
  }
  std::sort(result.begin(), result.end());
  return result;
}

std::vector<ids::Shape> nativeDrcResultShapes(eccdb::DesignStore& design, eccdb::TechStore& technology,
                                               eccdb::LibraryStore& library)
{
  const auto source = eccdb::adapters::makeDrcSource(design, technology, library);
  source->beginRun();
  auto shapes = source->resultShapes();
  source->endRun();
  return shapes;
}

std::vector<eccdb::test::structured::CanonicalNet> canonicalSpecialNets(const eccdb::DesignStore& design)
{
  std::vector<eccdb::test::structured::CanonicalNet> result;
  for (const auto net : design.netlistStorage().specialNets()) {
    result.push_back(eccdb::test::structured::canonicalNet(design, net));
  }
  std::sort(result.begin(), result.end(), [](const auto& lhs, const auto& rhs) { return lhs.name < rhs.name; });
  return result;
}

using RoutedSegmentKey = std::tuple<std::string, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t>;
using RoutedPatchKey = std::tuple<std::string, int32_t, int32_t, int32_t, int32_t, int32_t>;
using RoutedViolationKey = std::tuple<int32_t, int32_t, int32_t, int32_t, int32_t, int32_t, bool, int32_t, std::vector<std::string>>;

struct RoutedSnapshot
{
  // Real and grid bounds, keyed by net name rather than source-specific index.
  std::map<std::string, std::array<int32_t, 8>> net_bounding_boxes;
  std::vector<RoutedSegmentKey> segments;
  std::vector<RoutedPatchKey> patches;
  std::vector<RoutedViolationKey> violations;
  std::map<int32_t, int64_t> routing_wire_length_dbu;
  std::map<int32_t, int32_t> cut_via_count;
  std::map<int32_t, int32_t> routing_patch_count;
  int64_t total_wire_length_dbu = 0;
  int32_t total_via_count = 0;
  int32_t total_patch_count = 0;
  int32_t within_net_violation_count = 0;
  int32_t among_net_violation_count = 0;
};

std::map<std::string, std::any> buildOnlyConfig(const std::filesystem::path& temp_directory);

RoutedSnapshot captureRoutedSnapshot()
{
  RoutedSnapshot snapshot;
  auto& database = RTDM.getDatabase();
  auto& die = database.get_die();
  auto& nets = database.get_net_list();
  for (auto& net : nets) {
    auto& bbox = net.get_bounding_box();
    snapshot.net_bounding_boxes.emplace(net.get_net_name(), std::array<int32_t, 8>{
        bbox.get_real_ll_x(), bbox.get_real_ll_y(), bbox.get_real_ur_x(), bbox.get_real_ur_y(),
        bbox.get_grid_ll_x(), bbox.get_grid_ll_y(), bbox.get_grid_ur_x(), bbox.get_grid_ur_y()});
  }
  auto netName = [&nets](int32_t net_idx) {
    if (net_idx >= 0 && net_idx < static_cast<int32_t>(nets.size())) {
      return nets[net_idx].get_net_name();
    }
    return std::string{"#"} + std::to_string(net_idx);
  };

  for (const auto& [net_idx, segment_set] : RTDM.getNetDetailedResultMap(die)) {
    for (const auto* segment : segment_set) {
      auto first = std::tuple{segment->get_first().get_x(), segment->get_first().get_y(), segment->get_first().get_layer_idx()};
      auto second = std::tuple{segment->get_second().get_x(), segment->get_second().get_y(), segment->get_second().get_layer_idx()};
      if (second < first) {
        std::swap(first, second);
      }
      snapshot.segments.emplace_back(netName(net_idx), std::get<0>(first), std::get<1>(first), std::get<2>(first), std::get<0>(second),
                                     std::get<1>(second), std::get<2>(second));
    }
  }
  for (const auto& [net_idx, patch_set] : RTDM.getNetDetailedPatchMap(die)) {
    for (const auto* patch : patch_set) {
      snapshot.patches.emplace_back(netName(net_idx), patch->get_layer_idx(), patch->get_real_ll_x(), patch->get_real_ll_y(),
                                    patch->get_real_ur_x(), patch->get_real_ur_y());
    }
  }
  for (const auto& violation : RTDM.getViolationList(die)) {
    const auto& shape = violation.get_violation_shape();
    std::vector<std::string> violation_nets;
    for (const int32_t net_idx : violation.get_violation_net_set()) {
      violation_nets.push_back(netName(net_idx));
    }
    std::sort(violation_nets.begin(), violation_nets.end());
    snapshot.violations.emplace_back(static_cast<int32_t>(violation.get_violation_type()), shape.get_layer_idx(), shape.get_real_ll_x(),
                                     shape.get_real_ll_y(), shape.get_real_ur_x(), shape.get_real_ur_y(), violation.get_is_routing(),
                                     violation.get_required_size(), std::move(violation_nets));
  }
  std::sort(snapshot.segments.begin(), snapshot.segments.end());
  std::sort(snapshot.patches.begin(), snapshot.patches.end());
  std::sort(snapshot.violations.begin(), snapshot.violations.end());

  // Summary wire lengths are accumulated as floating-point microns, so equal
  // geometry visited in a different net order can differ in the last bits.
  // Recompute the canonical comparison value directly from integer DBU
  // segment coordinates instead.
  for (const auto& routing_layer : database.get_routing_layer_list()) {
    snapshot.routing_wire_length_dbu[routing_layer.get_layer_idx()] = 0;
  }
  for (const auto& [net, x1, y1, layer1, x2, y2, layer2] : snapshot.segments) {
    if (layer1 != layer2) {
      continue;
    }
    const int64_t length = std::abs(static_cast<int64_t>(x2) - x1) + std::abs(static_cast<int64_t>(y2) - y1);
    snapshot.routing_wire_length_dbu[layer1] += length;
    snapshot.total_wire_length_dbu += length;
  }

  const auto& summary = database.get_summary().vr_summary;
  snapshot.cut_via_count = summary.cut_via_num_map;
  snapshot.routing_patch_count = summary.routing_patch_num_map;
  snapshot.total_via_count = summary.total_via_num;
  snapshot.total_patch_count = summary.total_patch_num;
  snapshot.within_net_violation_count = summary.within_net_total_violation_num;
  snapshot.among_net_violation_count = summary.among_net_total_violation_num;
  return snapshot;
}

RoutedSnapshot runEccdbRoutingOnce(const std::filesystem::path& lef, const std::filesystem::path& def,
                                  const std::filesystem::path& temp_directory)
{
  eccdb::TechStore tech;
  eccdb::LefTechImporter(tech).import(lef);
  auto library = std::make_unique<eccdb::LibraryStore>(tech.techRegistry());
  eccdb::LefLibraryImporter(tech, *library).import(lef);
  auto design = std::make_unique<eccdb::DesignStore>(tech.techRegistry(), library->libraryRegistry());
  eccdb::DefDesignImporter(*design).import(def);

  eccdb::adapters::bindRtSource(RTI, design.get(), &tech, library.get());
  std::map<std::string, std::any> config{{"-temp_directory_path", temp_directory.string()},
                                         {"-thread_number", routingThreadNumber()},
                                         {"-output_inter_result", 0},
                                         {"-enable_notification", 0},
                                         {"-enable_timing", 0}};
  RTI.initRT(config);
  RTI.runRT();
  RoutedSnapshot snapshot = captureRoutedSnapshot();
  RTI.destroyRT();
  eccdb::adapters::bindRtSource(RTI, nullptr, nullptr, nullptr);
  return snapshot;
}

void expectRoutedSnapshotsEqual(const RoutedSnapshot& expected, const RoutedSnapshot& actual)
{
  EXPECT_EQ(expected.net_bounding_boxes, actual.net_bounding_boxes);
  EXPECT_EQ(expected.segments, actual.segments);
  EXPECT_EQ(expected.patches, actual.patches);
  EXPECT_EQ(expected.violations, actual.violations);
  EXPECT_EQ(expected.routing_wire_length_dbu, actual.routing_wire_length_dbu);
  EXPECT_EQ(expected.cut_via_count, actual.cut_via_count);
  EXPECT_EQ(expected.routing_patch_count, actual.routing_patch_count);
  EXPECT_EQ(expected.total_wire_length_dbu, actual.total_wire_length_dbu);
  EXPECT_EQ(expected.total_via_count, actual.total_via_count);
  EXPECT_EQ(expected.total_patch_count, actual.total_patch_count);
  EXPECT_EQ(expected.within_net_violation_count, actual.within_net_violation_count);
  EXPECT_EQ(expected.among_net_violation_count, actual.among_net_violation_count);
}

RoutedSnapshot runEccdbRoutingAndWriteback(EccdbDesignFixture& fixture, const std::filesystem::path& temp_directory)
{
  eccdb::adapters::bindRtSource(RTI, &fixture.design, &fixture.technology, &fixture.library);
  RTI.initRT(buildOnlyConfig(temp_directory));
  RTI.runRT();
  RoutedSnapshot snapshot = captureRoutedSnapshot();
  RTI.destroyRT();
  eccdb::adapters::bindRtSource(RTI, nullptr, nullptr, nullptr);
  return snapshot;
}

using BuiltRectKey = std::tuple<int32_t, int32_t, int32_t, int32_t, int32_t>;
using BuiltViaKey = std::pair<std::string, int32_t>;

struct BuiltOrderSnapshot
{
  std::vector<std::vector<BuiltViaKey>> vias;
  std::vector<std::string> nets;
  std::vector<std::vector<std::string>> pins;
  std::vector<BuiltRectKey> routing_obstacles;
  std::vector<BuiltRectKey> cut_obstacles;
};

BuiltRectKey builtRectKey(const EXTLayerRect& rect)
{
  return {rect.get_layer_idx(), rect.get_real_ll_x(), rect.get_real_ll_y(), rect.get_real_ur_x(), rect.get_real_ur_y()};
}

BuiltOrderSnapshot captureBuiltOrder()
{
  BuiltOrderSnapshot snapshot;
  auto& database = RTDM.getDatabase();

  for (auto& layer_vias : database.get_layer_via_master_list()) {
    auto& vias = snapshot.vias.emplace_back();
    for (auto& via : layer_vias) {
      vias.emplace_back(via.get_via_name(), via.get_via_master_idx().get_via_idx());
    }
  }
  for (auto& net : database.get_net_list()) {
    snapshot.nets.push_back(net.get_net_name());
    auto& pins = snapshot.pins.emplace_back();
    for (auto& pin : net.get_pin_list()) {
      pins.push_back(pin.get_pin_name());
    }
  }
  for (auto& obstacle : database.get_routing_obstacle_list()) {
    snapshot.routing_obstacles.push_back(builtRectKey(obstacle));
  }
  for (auto& obstacle : database.get_cut_obstacle_list()) {
    snapshot.cut_obstacles.push_back(builtRectKey(obstacle));
  }
  return snapshot;
}

void expectBuiltOrderEquivalent(const BuiltOrderSnapshot& left, const BuiltOrderSnapshot& right)
{
  std::ostringstream out;
  auto compareSize = [&out](std::string_view tag, size_t left_size, size_t right_size) {
    if (left_size != right_size) {
      out << tag << " size " << left_size << " vs " << right_size << '\n';
    }
  };
  auto compareRectList = [&out, &compareSize](std::string_view tag, const std::vector<BuiltRectKey>& left_list,
                                               const std::vector<BuiltRectKey>& right_list) {
    compareSize(tag, left_list.size(), right_list.size());
    const size_t count = std::min(left_list.size(), right_list.size());
    for (size_t i = 0; i < count; ++i) {
      if (left_list[i] != right_list[i]) {
        out << tag << " first_diff=" << i << " left=" << std::get<0>(left_list[i]) << ',' << std::get<1>(left_list[i]) << ','
            << std::get<2>(left_list[i]) << ',' << std::get<3>(left_list[i]) << ',' << std::get<4>(left_list[i]) << " right="
            << std::get<0>(right_list[i]) << ',' << std::get<1>(right_list[i]) << ',' << std::get<2>(right_list[i]) << ','
            << std::get<3>(right_list[i]) << ',' << std::get<4>(right_list[i]) << '\n';
        break;
      }
    }
  };

  compareSize("via_layer_count", left.vias.size(), right.vias.size());
  for (size_t layer = 0; layer < std::min(left.vias.size(), right.vias.size()); ++layer) {
    compareSize("via[" + std::to_string(layer) + "]", left.vias[layer].size(), right.vias[layer].size());
    const size_t count = std::min(left.vias[layer].size(), right.vias[layer].size());
    for (size_t index = 0; index < count; ++index) {
      if (left.vias[layer][index] != right.vias[layer][index]) {
        out << "via[" << layer << "][" << index << "] left=" << left.vias[layer][index].first << "#" << left.vias[layer][index].second
            << " right=" << right.vias[layer][index].first << "#" << right.vias[layer][index].second << '\n';
        break;
      }
    }
  }

  compareSize("net", left.nets.size(), right.nets.size());
  size_t net_order_mismatch_count = 0;
  for (size_t index = 0; index < std::min(left.nets.size(), right.nets.size()); ++index) {
    if (left.nets[index] != right.nets[index]) {
      if (net_order_mismatch_count == 0) {
        out << "net[" << index << "] left=" << left.nets[index] << " right=" << right.nets[index] << '\n';
      }
      ++net_order_mismatch_count;
    }
  }
  out << "net_order_mismatch_count=" << net_order_mismatch_count << '\n';

  std::map<std::string, const std::vector<std::string>*> left_pins_by_net;
  std::map<std::string, const std::vector<std::string>*> right_pins_by_net;
  for (size_t index = 0; index < left.nets.size() && index < left.pins.size(); ++index) {
    left_pins_by_net[left.nets[index]] = &left.pins[index];
  }
  for (size_t index = 0; index < right.nets.size() && index < right.pins.size(); ++index) {
    right_pins_by_net[right.nets[index]] = &right.pins[index];
  }
  size_t pin_order_mismatch_count = 0;
  for (const auto& [net_name, left_pins] : left_pins_by_net) {
    const auto right_it = right_pins_by_net.find(net_name);
    if (right_it == right_pins_by_net.end()) {
      continue;
    }
    const auto& right_pins = *right_it->second;
    if (*left_pins == right_pins) {
      continue;
    }
    if (pin_order_mismatch_count == 0) {
      out << "pin_order net=" << net_name << " left_size=" << left_pins->size() << " right_size=" << right_pins.size();
      const size_t count = std::min(left_pins->size(), right_pins.size());
      for (size_t index = 0; index < count; ++index) {
        if ((*left_pins)[index] != right_pins[index]) {
          out << " first_diff=" << index << " left=" << (*left_pins)[index] << " right=" << right_pins[index];
          break;
        }
      }
      out << '\n';
    }
    ++pin_order_mismatch_count;
  }
  out << "pin_order_mismatch_count=" << pin_order_mismatch_count << '\n';

  compareRectList("routing_obstacle", left.routing_obstacles, right.routing_obstacles);
  compareRectList("cut_obstacle", left.cut_obstacles, right.cut_obstacles);
  auto sorted_routing_left = left.routing_obstacles;
  auto sorted_routing_right = right.routing_obstacles;
  auto sorted_cut_left = left.cut_obstacles;
  auto sorted_cut_right = right.cut_obstacles;
  std::sort(sorted_routing_left.begin(), sorted_routing_left.end());
  std::sort(sorted_routing_right.begin(), sorted_routing_right.end());
  std::sort(sorted_cut_left.begin(), sorted_cut_left.end());
  std::sort(sorted_cut_right.begin(), sorted_cut_right.end());
  // Obstacle enumeration order depends on the backend. Compare the sorted
  // geometry while retaining the first order difference in the diagnostic.
  EXPECT_EQ(net_order_mismatch_count, 0u);
  EXPECT_EQ(pin_order_mismatch_count, 0u);
  EXPECT_EQ(left.nets.size(), right.nets.size());
  EXPECT_EQ(sorted_routing_left, sorted_routing_right);
  EXPECT_EQ(sorted_cut_left, sorted_cut_right);
  std::cout << "[BUILD_ORDER_DIAGNOSTIC]\n" << out.str();
}

std::map<std::string, std::any> buildOnlyConfig(const std::filesystem::path& temp_directory)
{
  return {{"-temp_directory_path", temp_directory.string()},
          {"-thread_number", routingThreadNumber()},
          {"-output_inter_result", 0},
          {"-enable_notification", 0},
          {"-enable_timing", 0}};
}

BuiltOrderSnapshot runEccdbBuildOnce(const std::filesystem::path& lef, const std::filesystem::path& def,
                                    const std::filesystem::path& temp_directory)
{
  eccdb::TechStore tech;
  eccdb::LefTechImporter(tech).import(lef);
  auto library = std::make_unique<eccdb::LibraryStore>(tech.techRegistry());
  eccdb::LefLibraryImporter(tech, *library).import(lef);
  auto design = std::make_unique<eccdb::DesignStore>(tech.techRegistry(), library->libraryRegistry());
  eccdb::DefDesignImporter(*design).import(def);

  eccdb::adapters::bindRtSource(RTI, design.get(), &tech, library.get());
  RTI.initRT(buildOnlyConfig(temp_directory));
  BuiltOrderSnapshot snapshot = captureBuiltOrder();
  RTI.abortRT();
  eccdb::adapters::bindRtSource(RTI, nullptr, nullptr, nullptr);
  return snapshot;
}

void writeRoutedSnapshot(const std::filesystem::path& path, const RoutedSnapshot& snapshot)
{
  std::ostringstream output;
  for (const auto& [net, bounds] : snapshot.net_bounding_boxes) {
    output << "net_bbox\t" << net;
    for (const auto coordinate : bounds) {
      output << '\t' << coordinate;
    }
    output << '\n';
  }
  for (const auto& [net, x1, y1, layer1, x2, y2, layer2] : snapshot.segments) {
    output << "segment\t" << net << '\t' << x1 << '\t' << y1 << '\t' << layer1 << '\t' << x2 << '\t' << y2 << '\t' << layer2 << '\n';
  }
  for (const auto& [net, layer, ll_x, ll_y, ur_x, ur_y] : snapshot.patches) {
    output << "patch\t" << net << '\t' << layer << '\t' << ll_x << '\t' << ll_y << '\t' << ur_x << '\t' << ur_y << '\n';
  }
  for (const auto& [type, layer, ll_x, ll_y, ur_x, ur_y, routing, required, nets] : snapshot.violations) {
    output << "violation\t" << type << '\t' << layer << '\t' << ll_x << '\t' << ll_y << '\t' << ur_x << '\t' << ur_y << '\t'
           << routing << '\t' << required;
    for (const std::string& net : nets) {
      output << '\t' << net;
    }
    output << '\n';
  }
  for (const auto& [layer, length] : snapshot.routing_wire_length_dbu) {
    output << "wire_length_dbu\t" << layer << '\t' << length << '\n';
  }
  for (const auto& [layer, count] : snapshot.cut_via_count) {
    output << "via_count\t" << layer << '\t' << count << '\n';
  }
  for (const auto& [layer, count] : snapshot.routing_patch_count) {
    output << "patch_count\t" << layer << '\t' << count << '\n';
  }
  output << "total_dbu\t" << snapshot.total_wire_length_dbu << '\t' << snapshot.total_via_count << '\t' << snapshot.total_patch_count << '\t'
         << snapshot.within_net_violation_count << '\t' << snapshot.among_net_violation_count << '\n';
  writeText(path, output.str());
}

std::vector<std::string> splitTabFields(const std::string& line)
{
  std::vector<std::string> fields;
  std::istringstream input(line);
  for (std::string field; std::getline(input, field, '\t');) {
    fields.push_back(std::move(field));
  }
  return fields;
}

RoutedSnapshot readRoutedSnapshot(const std::filesystem::path& path)
{
  std::ifstream input(path);
  if (!input) {
    throw std::runtime_error("failed to read routed snapshot: " + path.string());
  }

  RoutedSnapshot snapshot;
  for (std::string line; std::getline(input, line);) {
    const auto fields = splitTabFields(line);
    if (fields.empty()) {
      continue;
    }
    auto requireSize = [&fields, &path](std::size_t minimum) {
      if (fields.size() < minimum) {
        throw std::runtime_error("malformed routed snapshot record in " + path.string());
      }
    };
    if (fields[0] == "net_bbox") {
      requireSize(10);
      std::array<int32_t, 8> bounds;
      for (size_t i = 0; i < bounds.size(); ++i) {
        bounds[i] = std::stoi(fields[i + 2]);
      }
      snapshot.net_bounding_boxes.emplace(fields[1], bounds);
    } else if (fields[0] == "segment") {
      requireSize(8);
      snapshot.segments.emplace_back(fields[1], std::stoi(fields[2]), std::stoi(fields[3]), std::stoi(fields[4]), std::stoi(fields[5]),
                                     std::stoi(fields[6]), std::stoi(fields[7]));
    } else if (fields[0] == "patch") {
      requireSize(7);
      snapshot.patches.emplace_back(fields[1], std::stoi(fields[2]), std::stoi(fields[3]), std::stoi(fields[4]), std::stoi(fields[5]),
                                    std::stoi(fields[6]));
    } else if (fields[0] == "violation") {
      requireSize(9);
      std::vector<std::string> nets(fields.begin() + 9, fields.end());
      snapshot.violations.emplace_back(std::stoi(fields[1]), std::stoi(fields[2]), std::stoi(fields[3]), std::stoi(fields[4]),
                                       std::stoi(fields[5]), std::stoi(fields[6]), std::stoi(fields[7]) != 0, std::stoi(fields[8]),
                                       std::move(nets));
    } else if (fields[0] == "wire_length_dbu") {
      requireSize(3);
      snapshot.routing_wire_length_dbu[std::stoi(fields[1])] = std::stoll(fields[2]);
    } else if (fields[0] == "via_count") {
      requireSize(3);
      snapshot.cut_via_count[std::stoi(fields[1])] = std::stoi(fields[2]);
    } else if (fields[0] == "patch_count") {
      requireSize(3);
      snapshot.routing_patch_count[std::stoi(fields[1])] = std::stoi(fields[2]);
    } else if (fields[0] == "total_dbu") {
      requireSize(6);
      snapshot.total_wire_length_dbu = std::stoll(fields[1]);
      snapshot.total_via_count = std::stoi(fields[2]);
      snapshot.total_patch_count = std::stoi(fields[3]);
      snapshot.within_net_violation_count = std::stoi(fields[4]);
      snapshot.among_net_violation_count = std::stoi(fields[5]);
    } else {
      throw std::runtime_error("unknown routed snapshot record '" + fields[0] + "' in " + path.string());
    }
  }
  return snapshot;
}

}  // namespace

TEST(SelfCheck, RoutedBoundingBoxesSurviveSnapshotAndDetectDifferences)
{
  TemporaryWorkspace workspace;
  RoutedSnapshot expected;
  expected.net_bounding_boxes["signal"] = {-10, -20, 30, 40, 1, 2, 3, 4};
  const auto path = workspace.path("bounds.snapshot");
  writeRoutedSnapshot(path, expected);
  auto actual = readRoutedSnapshot(path);
  expectRoutedSnapshotsEqual(expected, actual);
  actual.net_bounding_boxes.at("signal")[0] += 1;
  EXPECT_NONFATAL_FAILURE(expectRoutedSnapshotsEqual(expected, actual), "net_bounding_boxes");
  actual = expected;
  actual.net_bounding_boxes.at("signal")[4] += 1;
  EXPECT_NONFATAL_FAILURE(expectRoutedSnapshotsEqual(expected, actual), "net_bounding_boxes");
}

TEST(EarlyRouteCongestion, ExportsNativeGridWithoutCsv)
{
  TemporaryWorkspace workspace;
  const auto lef = workspace.path("egr.lef");
  const auto def = workspace.path("egr.def");
  const auto output = workspace.path("egr-output");
  writeText(lef, kGeneratedViaLef);
  auto design_text = std::string{kWritebackDef};
  const auto expand = [&](std::string_view before, std::string_view after) {
    design_text.replace(design_text.find(before), before.size(), after);
  };
  expand("( 2000 2000 )", "( 12000 12000 )");
  expand("DO 10 BY", "DO 60 BY");
  expand("TRACKS Y 100 DO 10", "TRACKS Y 100 DO 60");
  expand("TRACKS X 100 DO 10", "TRACKS X 100 DO 60");
  expand("( 800 800 )", "( 8800 8800 )");
  expand("( 1200 1400 )", "( 9200 9400 )");
  writeText(def, design_text);
  EccdbDesignFixture fixture(lef, def);
  eccdb::DatabaseContext context(fixture.technology, fixture.library, fixture.design);

  eccdb::adapters::bindRtSource(RTI, &context);
  std::map<std::string, std::any> config{{"-temp_directory_path", output.string()},
                                        {"-thread_number", 1},
                                        {"-output_inter_result", 0},
                                        {"-enable_notification", 0},
                                        {"-enable_timing", 0}};
  RTI.initRT(config);
  EXPECT_TRUE(RTI.exportEarlyRouteCongestionGrid().supply.empty());
  RTI.runERT({{"-stage", std::string{"egr2D"}}, {"-resolve_congestion", std::string{"low"}}});
  const auto grid = RTI.exportEarlyRouteCongestionGrid();
  RTI.abortRT();
  eccdb::adapters::bindRtSource(RTI, static_cast<eccdb::DatabaseContext*>(nullptr));
  ASSERT_GT(grid.gcell_x, 0);
  ASSERT_GT(grid.gcell_y, 0);
  EXPECT_EQ(grid.die_bounds, (std::array<int32_t, 4>{0, 0, 12000, 12000}));
  EXPECT_EQ(grid.x_boundaries.size(), static_cast<size_t>(grid.gcell_x) + 1);
  EXPECT_EQ(grid.y_boundaries.size(), static_cast<size_t>(grid.gcell_y) + 1);
  const auto cells = static_cast<size_t>(grid.gcell_x) * grid.gcell_y;
  ASSERT_EQ(grid.supply.size(), cells);
  ASSERT_EQ(grid.demand.size(), cells);
  ASSERT_EQ(grid.overflow.size(), cells);
  EXPECT_GT(*std::max_element(grid.supply.begin(), grid.supply.end()), 0);
  EXPECT_GT(*std::max_element(grid.demand.begin(), grid.demand.end()), 0);
  for (size_t i = 0; i < cells; ++i) {
    EXPECT_GE(grid.overflow[i], 0);
    EXPECT_LE(grid.overflow[i], grid.demand[i]);
  }
  for (const auto& entry : std::filesystem::recursive_directory_iterator(output)) {
    EXPECT_NE(entry.path().extension(), ".csv");
  }
}

TEST(Routing, NativeExactEgrKeepsRoutedWireOutOfPartialPreroute)
{
  TemporaryWorkspace workspace;
  const auto lef = workspace.path("mixed.lef");
  const auto def = workspace.path("mixed.def");
  writeText(lef, kGeneratedViaLef);
  std::string text{kWritebackDef};
  const std::string original = "+ ROUTED M1 ( 200 200 ) ( 400 200 )";
  text.replace(text.find(original), original.size(),
               "+ FIXED M1 ( 200 200 ) ( 400 200 ) VIA12\n  + ROUTED M1 ( 600 600 ) ( 800 800 ) VIA12");
  writeText(def, text);
  EccdbDesignFixture fixture(lef, def);
  eccdb::DatabaseContext context(fixture.technology, fixture.library, fixture.design);
  ExactEgrConfig config;
  config.skip_bottom_layer = false;
  config.respect_routed_wires = true;

  // Full extraction preserves mixed solutions as a whole. Exercise the metal
  // reader with a partial net so both wire statuses reach the same collector.
  const eccdb::PhysicalDesignService physical(context);
  eccdb::adapters::egr_detail::ExactReader reader{physical, config};
  reader.readFloorplan();
  const auto id = fixture.design.netlistStorage().findRegularNet("a_net");
  ExactEgrNetSpec partial;
  reader.readMetal(id, ExactEgrObstacleClass::kPreroute, !config.respect_routed_wires, &partial);
  EXPECT_FALSE(partial.has_unsupported_fixed_geometry);
  ASSERT_EQ(partial.fixed_metal_rects.size(), 1u);
  EXPECT_EQ(partial.fixed_metal_rects.front().yl, 150);
  ASSERT_EQ(partial.fixed_vias.size(), 1u);
  EXPECT_EQ(partial.fixed_vias.front().x_dbu, 400);
  EXPECT_TRUE(std::ranges::any_of(reader.spec.static_obstacles, [](const auto& obstacle) {
    return obstacle.obs_class == ExactEgrObstacleClass::kPreroute && obstacle.layer == 0 && obstacle.xl <= 600 && obstacle.xh >= 800;
  }));
  EXPECT_TRUE(std::ranges::any_of(reader.spec.static_obstacles, [](const auto& obstacle) {
    return obstacle.obs_class == ExactEgrObstacleClass::kPreroute && obstacle.layer == 1 && obstacle.xl == 720 && obstacle.yl == 720;
  }));
}

TEST(Routing, NativeExactAndFastEgr)
{
  TemporaryWorkspace workspace;
  const auto lef = workspace.path("native.lef");
  const auto def = workspace.path("native.def");
  writeText(lef, kGeneratedViaLef);
  std::string text{kWritebackDef};
  const std::string original = "+ ROUTED M1 ( 200 200 ) ( 400 200 )";
  text.replace(text.find(original), original.size(), "+ FIXED M1 ( 200 200 ) ( 400 200 ) VIA12");
  writeText(def, text);
  EccdbDesignFixture fixture(lef, def);
  eccdb::DatabaseContext context(fixture.technology, fixture.library, fixture.design);
  const auto revision = context.revision();
  ExactEgrConfig config;
  config.num_threads = 1;
  config.skip_bottom_layer = false;
  const auto spec = eccdb::adapters::extractExactEgrSpec(context, config);
  EXPECT_EQ(spec.row_height, 400);
  ASSERT_EQ(spec.layers.size(), 2u);
  ASSERT_EQ(spec.layers[0].track_grids.size(), 1u);
  EXPECT_TRUE(spec.layers[0].track_grids[0].horizontal);
  EXPECT_EQ(spec.layers[0].track_grids[0].count, 10);
  EXPECT_EQ(spec.layers[0].track_grids[0].start, 100);
  ASSERT_EQ(spec.nets.size(), 2u);
  const auto partial = std::ranges::find(spec.nets, "a_net", &ExactEgrNetSpec::name);
  ASSERT_NE(partial, spec.nets.end());
  EXPECT_TRUE(partial->has_fixed_preroute);
  EXPECT_FALSE(partial->is_fixed_routed);
  ASSERT_EQ(partial->fixed_vias.size(), 1u);
  EXPECT_EQ(partial->fixed_vias.front().bottom_box.xl, 320);
  ASSERT_EQ(partial->pins.size(), 2u);
  const auto driver = std::ranges::find(partial->pins, true, &ExactEgrPinSpec::is_driver);
  ASSERT_NE(driver, partial->pins.end());
  EXPECT_EQ(driver->name, "A");
  EXPECT_FALSE(driver->shapes.empty());
  auto session = ExactEgrSession::fromSpec(spec, config);
  const auto summary = session->buildInitial();
  EXPECT_EQ(summary.total_nets, 2);
  EXPECT_TRUE(session->verifyUsageZeroDrift());
  EXPECT_EQ(session->totalOverflowTracks(), session->queryCongestion().total_overflow_tracks);

  FastEgrInitConfig fast_config;
  fast_config.num_threads = 1;
  fast_config.grid_spec.nx = fast_config.grid_spec.ny = 2;
  const auto fast = eccdb::adapters::makeFastEgr(context, fast_config);
  EXPECT_EQ(fast->get_bottom_layer_pitch(), 200);
  EXPECT_EQ(fast->get_active_h_layers(), 1);
  EXPECT_EQ(fast->get_active_v_layers(), 1);
  EXPECT_EQ(context.revision(), revision);
}

TEST(Routing, FiniteTracksAndCheckpointFingerprint)
{
  TemporaryWorkspace workspace;
  const auto lef = workspace.path("tracks.lef");
  const auto def = workspace.path("tracks.def");
  writeText(lef, kGeneratedViaLef);
  std::string text{kWritebackDef};
  const std::string original = "TRACKS Y 100 DO 10 STEP 200 LAYER M1 ;";
  text.replace(text.find(original), original.size(), "TRACKS Y -200 DO 5 STEP 200 LAYER M1 ;\nTRACKS Y 1300 DO 1 STEP 200 LAYER M1 ;");
  writeText(def, text);
  EccdbDesignFixture fixture(lef, def);
  eccdb::DatabaseContext context(fixture.technology, fixture.library, fixture.design);
  eccdb::adapters::bindRtSource(RTI, &context);
  const RtSessionCleanup cleanup;
  RTI.initRT(buildOnlyConfig(workspace.path("run")));
  auto& db = RTDM.getDatabase();
  auto& axis = db.get_routing_layer_list().at(rtRoutingLayerIndex("M1")).get_track_axis();
  EXPECT_EQ(axis.get_y_scale_list(), (std::vector<int32_t>{200, 400, 600, 1300}));
  EXPECT_FALSE(axis.get_x_scale_list().empty());
  const auto& via = db.get_layer_via_master_list().front().front();
  EXPECT_TRUE(via.fitsInDie({80, 1920}));
  EXPECT_FALSE(via.fitsInDie({79, 1920}));

  auto& pin = db.get_net_list().front().get_pin_list().front();
  pin.get_access_point().set_landing_tier(PALandingTier::kCutInPin);
  pin.set_pa_conflict_risk(true);
  pin.set_conflict_candidate_access_point_list({pin.get_access_point()});
  const auto dir = workspace.path("run");
  const auto stage = RTInterface::CheckpointStage::kPA;
  RTI.saveStageCheckpoint(dir, stage, db, RTDM.getConfig());
  pin.set_pa_conflict_risk(false);
  pin.set_conflict_candidate_access_point_list({});
  RTI.loadStageCheckpoint(dir, stage, db, RTDM.getConfig());
  EXPECT_TRUE(pin.get_pa_conflict_risk());
  ASSERT_EQ(pin.get_conflict_candidate_access_point_list().size(), 1u);
  EXPECT_EQ(pin.get_conflict_candidate_access_point_list().front().get_landing_tier(), PALandingTier::kCutInPin);
  auto& runs = axis.get_y_grid_list();
  std::reverse(runs.begin(), runs.end());
  EXPECT_NO_THROW(RTI.loadStageCheckpoint(dir, stage, db, RTDM.getConfig()));
  runs.front().set_start_line(1350);
  EXPECT_THROW(RTI.loadStageCheckpoint(dir, stage, db, RTDM.getConfig()), std::runtime_error);

  const auto& floorplan = fixture.design.floorplanStorage();
  const auto original_ids = floorplan.trackGrids();
  RTI.outputTrackGrid();
  for (auto id : original_ids)
    EXPECT_TRUE(floorplan.contains(id));
  EXPECT_EQ(floorplan.trackGrids().size(), original_ids.size() + 2);
  const auto revision = context.revision();
  RTI.outputTrackGrid();
  EXPECT_EQ(context.revision(), revision);
}

TEST(Wrap, NativeEccdbPreservesNetDeclarationOrder)
{
  TemporaryWorkspace workspace;
  const auto lef = workspace.path("order.lef");
  const auto def = workspace.path("order.def");
  writeText(lef, kGeneratedViaLef);
  writeText(def, kWritebackDef);
  EccdbDesignFixture fixture(lef, def);
  eccdb::DatabaseContext context(fixture.technology, fixture.library, fixture.design);
  Logger::initInst();
  eccdb::adapters::bindRtSource(RTI, &context);
  const RtSessionCleanup cleanup;
  RTI.initRT(buildOnlyConfig(workspace.path("eccdb-run")));

  EXPECT_EQ(rtNetIndex("z_net"), 0);
  EXPECT_EQ(rtNetIndex("a_net"), 1);
}

TEST(Writeback, NativeEccdbPreservesSegmentViaAndPatchOrder)
{
  TemporaryWorkspace workspace;
  const auto lef = workspace.path("design-via-writeback.lef");
  const auto input_def = workspace.path("design-via-writeback.def");
  writeText(lef, kGeneratedViaLef);
  writeText(input_def, writebackDefWithDesignVia());

  EccdbDesignFixture actual(lef, input_def);
  EccdbDesignFixture repeated(lef, input_def);
  EccdbDesignFixture reordered(lef, input_def);
  auto& routing = actual.design.routingStorage();
  const auto design_via = routing.findVia("DESIGN12");
  ASSERT_TRUE(design_via);

  const auto run = [&](EccdbDesignFixture& fixture, bool reverse_order) {
    eccdb::DatabaseContext context(fixture.technology, fixture.library, fixture.design);
    Logger::initInst();
    eccdb::adapters::bindRtSource(RTI, &context);
    const RtSessionCleanup cleanup;
    RTI.initRT(buildOnlyConfig(workspace.path("eccdb-run")));
    injectWritebackResults();

    const int32_t a_net = rtNetIndex("a_net");
    const int32_t m1 = rtRoutingLayerIndex("M1");
    const int32_t m2 = rtRoutingLayerIndex("M2");
    auto& database = RTDM.getDatabase();
    auto& via_masters = database.get_layer_via_master_list().at(m1);
    ASSERT_FALSE(via_masters.empty());
    auto alternate_via = via_masters.front();
    via_masters.front().set_via_name("DESIGN12");
    const auto via_idx = static_cast<int32_t>(via_masters.size());
    alternate_via.set_via_name("VIA12");
    via_masters.push_back(alternate_via);
    alternate_via.set_via_name("unused_missing_via");
    via_masters.push_back(alternate_via);

    auto& segments = database.get_net_detailed_result_map().at(a_net);
    segments.emplace_back(LayerCoord{600, 200, m1}, LayerCoord{600, 200, m2});
    segments.emplace_back(LayerCoord{700, 200, m1}, LayerCoord{700, 200, m2})
        .set_via_master_idx(ViaMasterIdx{m1, via_idx});
    segments.emplace_back(LayerCoord{200, 400, m1}, LayerCoord{800, 400, m1});
    auto& patches = database.get_net_detailed_patch_map().at(a_net);
    auto& patch = patches.emplace_back();
    patch.set_layer_idx(m2);
    patch.set_real_rect(PlanarRect{550, 150, 650, 250});
    if (reverse_order) {
      std::reverse(segments.begin(), segments.end());
      std::reverse(patches.begin(), patches.end());
    }

    const auto revision = context.revision();
    EXPECT_NO_THROW(RTI.outputNetList());
    EXPECT_EQ(context.revision(), revision + 1u);
  };
  ASSERT_NO_FATAL_FAILURE(run(actual, false));
  ASSERT_NO_FATAL_FAILURE(run(repeated, false));
  ASSERT_NO_FATAL_FAILURE(run(reordered, true));
  expectWritebackSemanticsEqual(actual.design, repeated.design);
  EXPECT_EQ(eccdb::DefDesignExporter(actual.design).exportText(), eccdb::DefDesignExporter(repeated.design).exportText());
  const auto geometry = [](EccdbDesignFixture& fixture) {
    return canonicalDrcShapes(nativeDrcResultShapes(fixture.design, fixture.technology, fixture.library), eccdbNetNames(fixture.design));
  };
  EXPECT_EQ(geometry(actual), geometry(reordered));

  // The injected paths are identified by starting X coordinates within each
  // result vector. Patches follow the wire segments and vias in both runs.
  const auto path_order = [](const eccdb::DesignStore& design) {
    std::vector<int32_t> result;
    const auto net = design.netlistStorage().findRegularNet("a_net");
    const auto& routes = design.routingStorage();
    for (const auto wire : routes.wires(net)) {
      routes.forEachShape(wire, [&](auto, const eccdb::DesignRouteShape& shape, const auto*) {
        if (const auto* via = std::get_if<eccdb::DesignRouteVia>(&shape.geometry))
          result.push_back(via->origin.position.x);
        else if (const auto* segment = std::get_if<eccdb::DesignRouteSegment>(&shape.geometry))
          result.push_back(segment->begin.position.x);
        else
          result.push_back(std::get<eccdb::DesignRoutePatch>(shape.geometry).anchor.position.x);
      });
    }
    return result;
  };
  EXPECT_EQ(path_order(actual.design), (std::vector<int32_t>{800, 200, 600, 700, 200, 750, 550}));
  EXPECT_EQ(path_order(reordered.design), (std::vector<int32_t>{200, 700, 600, 200, 800, 550, 750}));

  const auto routed_net = actual.design.netlistStorage().findRegularNet("a_net");
  ASSERT_TRUE(routed_net);
  std::size_t design_via_count = 0u;
  std::size_t tech_via_count = 0u;
  for (const auto wire : routing.wires(routed_net)) {
    routing.forEachShape(wire, [&](eccdb::DesignRouteShapeId, const eccdb::DesignRouteShape& shape,
                                   const eccdb::DesignRouteShapeAttributes*) {
      const auto* route_via = std::get_if<eccdb::DesignRouteVia>(&shape.geometry);
      if (route_via == nullptr) {
        return;
      }
      if (route_via->origin.position.x == 700) {
        ++tech_via_count;
        EXPECT_EQ(route_via->via.tech_via, actual.technology.viaMasterStorage().findViaMaster("VIA12"));
      } else {
        ++design_via_count;
        EXPECT_EQ(route_via->via.design_via, design_via);
      }
    });
  }
  EXPECT_EQ(tech_via_count, 1u);
  EXPECT_EQ(design_via_count, 2u);
}

TEST(Writeback, InvalidLaterNetLeavesAllPublishedRoutesIntact)
{
  TemporaryWorkspace workspace;
  const auto lef = workspace.path("writeback.lef");
  const auto input_def = workspace.path("writeback.def");
  writeText(lef, kGeneratedViaLef);
  writeText(input_def, kWritebackDef);
  EccdbDesignFixture actual(lef, input_def);
  eccdb::DatabaseContext context(actual.technology, actual.library, actual.design);
  Logger::initInst();
  eccdb::adapters::bindRtSource(RTI, &context);
  const RtSessionCleanup cleanup;
  RTI.initRT(buildOnlyConfig(workspace.path("eccdb-run")));
  injectWritebackResults();

  const auto revision = context.revision();
  const auto initial_epoch = actual.design.routingStorage().geometryEpoch();
  const auto before = eccdb::DefDesignExporter(actual.design).exportText();
  const auto expectRollback = [&](const std::string& message) {
    try {
      RTI.outputNetList();
      ADD_FAILURE() << "writeback accepted invalid results";
    } catch (const std::exception& error) {
      EXPECT_EQ(error.what(), message);
    }
    EXPECT_EQ(context.revision(), revision);
    EXPECT_EQ(actual.design.routingStorage().geometryEpoch(), initial_epoch);
    EXPECT_EQ(eccdb::DefDesignExporter(actual.design).exportText(), before);
  };

  auto& database = RTDM.getDatabase();
  const auto z_net = rtNetIndex("z_net");
  database.get_net_list().at(z_net).set_net_name("a_net");
  expectRollback("duplicate Net in routed results");
  database.get_net_list().at(z_net).set_net_name("z_net");

  auto& segments = database.get_net_detailed_result_map().at(z_net);
  const auto missing_layer = static_cast<int32_t>(database.get_routing_layer_list().size());
  segments.emplace_back(LayerCoord{1200, 400, missing_layer}, LayerCoord{1200, 1400, missing_layer});
  expectRollback("iRT output routing layer index is out of range: " + std::to_string(missing_layer));
  RoutingLayer invalid_layer;
  invalid_layer.set_layer_name("missing_layer");
  database.get_routing_layer_list().push_back(std::move(invalid_layer));
  expectRollback("iRT output cannot resolve routing layer: missing_layer");
  segments.pop_back();

  const auto m1 = rtRoutingLayerIndex("M1");
  auto& via_masters = database.get_layer_via_master_list().at(m1);
  ASSERT_FALSE(via_masters.empty());
  const auto via_idx = static_cast<int32_t>(via_masters.size());
  auto invalid_via = via_masters.front();
  invalid_via.set_via_name("missing_via");
  via_masters.push_back(std::move(invalid_via));
  segments.emplace_back(LayerCoord{1200, 400, m1}, LayerCoord{1200, 400, rtRoutingLayerIndex("M2")})
      .set_via_master_idx(ViaMasterIdx{m1, via_idx});
  expectRollback("iRT output VIA must resolve exactly once in EccDB: missing_via");
  segments.back().set_via_master_idx(ViaMasterIdx{m1, via_idx + 1});
  expectRollback("iRT output invalid explicit via master for layer " + std::to_string(m1));
  segments.back().set_via_master_idx(ViaMasterIdx{m1 + 1, 0});
  expectRollback("iRT output invalid explicit via master for layer " + std::to_string(m1));

  segments.pop_back();
  EXPECT_NO_THROW(RTI.outputNetList());
  EXPECT_EQ(context.revision(), revision + 1u);
}

TEST(Writeback, NativeEccdbPreservesUnreportedRegularNetAndBorrowsContext)
{
  TemporaryWorkspace workspace;
  const auto lef = workspace.path("preserve-unreported.lef");
  const auto input_def = workspace.path("preserve-unreported.def");
  writeText(lef, kGeneratedViaLef);
  writeText(input_def, kWritebackDef);

  EccdbDesignFixture actual(lef, input_def);
  const auto untouched = actual.design.netlistStorage().findRegularNet("z_net");
  ASSERT_TRUE(untouched);
  const auto before = eccdb::test::structured::canonicalNet(actual.design, untouched);
  eccdb::DatabaseContext context(actual.technology, actual.library, actual.design);
  const auto before_revision = context.revision();

  // Inject only a_net.  z_net already has a routed Wire in the input DEF and
  // must not be cleared merely because iRT reported no detailed result for it.
  runInjectedWriteback(workspace.path("eccdb-run"), &actual.design, &actual.technology, &actual.library, &context,
                       false);

  EXPECT_EQ(eccdb::test::structured::canonicalNet(actual.design, untouched), before);
  EXPECT_GT(context.revision(), before_revision);
}

TEST(Writeback, NativeEccdbAbortDoesNotPublishPartialResultsAndCanRestart)
{
  TemporaryWorkspace workspace;
  const auto lef = workspace.path("abort-writeback.lef");
  const auto input_def = workspace.path("abort-writeback.def");
  writeText(lef, kGeneratedViaLef);
  writeText(input_def, kWritebackDef);

  EccdbDesignFixture actual(lef, input_def);
  eccdb::DatabaseContext context(actual.technology, actual.library, actual.design);
  const auto before_revision = context.revision();
  const auto before_export = eccdb::DefDesignExporter(actual.design).exportText();

  runInjectedWriteback(workspace.path("eccdb-abort"), &actual.design, &actual.technology, &actual.library, &context,
                       true, false);

  EXPECT_EQ(context.revision(), before_revision);
  EXPECT_EQ(eccdb::DefDesignExporter(actual.design).exportText(), before_export);

  // The native runner detaches after abort. Reattach the same borrowed context
  // for a subsequent invocation and verify normal output is still possible.
  runInjectedWriteback(workspace.path("eccdb-after-abort"), &actual.design, &actual.technology, &actual.library, &context);
  EXPECT_GT(context.revision(), before_revision);
}

TEST(RunSnapshot, Ispd18Sample3EccdbOnce)
{
  const auto root = ispd18Source();
  if (root.empty()) {
    GTEST_SKIP() << "set ECCDB_ISPD18_ROOT to the extracted ISPD18 corpus";
  }
  TemporaryWorkspace workspace;
  const auto [original_lef, def] = ispd18LefDef(root, {"ispd18_sample3"});
  const auto compatible_lef = workspace.path("sample3-uniform-pitch.lef");
  writeUniformRoutingGridLef(original_lef, compatible_lef, "0.100000", "0.050000");
  const auto snapshot = runEccdbRoutingOnce(compatible_lef, def, workspace.path("run"));
  const auto output = envPath("ECCDB_RT_SNAPSHOT_OUT");
  if (output.empty()) {
    GTEST_FAIL() << "set ECCDB_RT_SNAPSHOT_OUT to the snapshot output path";
  }
  writeRoutedSnapshot(output, snapshot);
}

TEST(RunSnapshot, Ispd19Test2EccdbOnce)
{
  const auto root = ispd19Source();
  if (root.empty()) {
    GTEST_SKIP() << "set ECCDB_ISPD19_ROOT to the extracted ISPD19 corpus";
  }
  TemporaryWorkspace workspace;
  const auto [original_lef, def] = ispd19LefDef(root, "ispd19_test2");
  const auto compatible_lef = workspace.path("test2-uniform-pitch.lef");
  writeUniformRoutingGridLef(original_lef, compatible_lef, "0.100000", "0.050000");
  const auto snapshot = runEccdbRoutingOnce(compatible_lef, def, workspace.path("run"));
  const auto output = envPath("ECCDB_RT_SNAPSHOT_OUT");
  if (output.empty()) {
    GTEST_FAIL() << "set ECCDB_RT_SNAPSHOT_OUT to the snapshot output path";
  }
  writeRoutedSnapshot(output, snapshot);
}

TEST(ViaMasterOrdering, ComparatorKeepsNameOnlyTiesEquivalent)
{
  const auto make_via = [](std::string_view name, int32_t half_span) {
    ViaMaster via;
    via.set_via_name(std::string{name});
    via.set_below_enclosure(LayerRect{-half_span, -half_span, half_span, half_span, 0});
    via.set_below_direction(Direction::kHorizontal);
    via.set_above_enclosure(LayerRect{-half_span, -half_span, half_span, half_span, 1});
    via.set_above_direction(Direction::kVertical);
    return via;
  };

  ViaMaster via_z = make_via("VIA_Z", 80);
  ViaMaster via_a = make_via("VIA_A", 80);
  ViaMaster via_narrow = make_via("VIA_NARROW", 40);
  std::vector<Direction> routing_directions{Direction::kHorizontal, Direction::kVertical};
  CmpViaMaster compare;

  // The shared comparator keeps physical ties equivalent.  Naming is an
  // EccDB-adaptor input-order concern, not a router-wide priority.
  EXPECT_FALSE(compare(via_z, via_a, routing_directions));
  EXPECT_FALSE(compare(via_a, via_z, routing_directions));
  EXPECT_TRUE(compare(via_narrow, via_z, routing_directions));
  EXPECT_FALSE(compare(via_z, via_narrow, routing_directions));
}

TEST(Wrap, NativeEccdbSortsDefaultViaMaterializationWithoutChangingGeometry)
{
  using RectKey = std::array<int32_t, 4>;
  using ViaGeometryKey = std::tuple<RectKey, RectKey, std::vector<RectKey>>;

  const auto rect_key = [](const PlanarRect& rect) {
    return RectKey{rect.get_ll_x(), rect.get_ll_y(), rect.get_ur_x(), rect.get_ur_y()};
  };
  const auto first_layer_names = [](Database& database) {
    const auto& layer_vias = database.get_layer_via_master_list();
    if (layer_vias.empty()) {
      return std::vector<std::string>{};
    }
    std::vector<std::string> names;
    names.reserve(layer_vias.front().size());
    for (const ViaMaster& via : layer_vias.front()) {
      names.push_back(via.get_via_name());
    }
    return names;
  };
  const auto first_layer_geometries = [&rect_key](Database& database) {
    std::map<std::string, ViaGeometryKey> geometries;
    auto& layer_vias = database.get_layer_via_master_list();
    if (layer_vias.empty()) {
      return geometries;
    }
    for (ViaMaster& via : layer_vias.front()) {
      std::vector<RectKey> cuts;
      cuts.reserve(via.get_cut_shape_list().size());
      for (const PlanarRect& cut : via.get_cut_shape_list()) {
        cuts.push_back(rect_key(cut));
      }
      geometries.emplace(via.get_via_name(),
                         std::make_tuple(rect_key(via.get_below_enclosure()), rect_key(via.get_above_enclosure()), std::move(cuts)));
    }
    return geometries;
  };
  const auto lef_with_default_vias = [](std::string_view first_name, std::string_view second_name) {
    std::string lef_text{kGeneratedViaLef};
    constexpr std::string_view kInsertionPoint{"VIARULE GEN12 GENERATE"};
    const auto insertion = lef_text.find(kInsertionPoint);
    if (insertion == std::string::npos) {
      throw std::runtime_error("missing generated-via insertion point");
    }
    const auto make_via = [](std::string_view name) {
      return "VIA " + std::string{name} + " DEFAULT\n"
             "  LAYER M1 ;\n"
             "    RECT -0.08 -0.08 0.08 0.08 ;\n"
             "  LAYER V1 ;\n"
             "    RECT -0.04 -0.04 0.04 0.04 ;\n"
             "  LAYER M2 ;\n"
             "    RECT -0.08 -0.08 0.08 0.08 ;\n"
             "END "
             + std::string{name} + "\n\n";
    };
    lef_text.insert(insertion, make_via(first_name) + make_via(second_name));
    return lef_text;
  };

  TemporaryWorkspace workspace;
  const std::array<std::array<std::string_view, 2>, 2> source_orders{
      std::array<std::string_view, 2>{"VIA_Z", "VIA_A"}, std::array<std::string_view, 2>{"VIA_A", "VIA_Z"}};
  const std::vector<std::string> expected_native_order{"VIA12", "VIA_A", "VIA_Z"};

  for (std::size_t index = 0; index < source_orders.size(); ++index) {
    const auto lef = workspace.path("default-via-order-" + std::to_string(index) + ".lef");
    const auto def = workspace.path("default-via-order-" + std::to_string(index) + ".def");
    writeText(lef, lef_with_default_vias(source_orders[index][0], source_orders[index][1]));
    writeText(def, kGeneratedViaDef);

    EccdbDesignFixture fixture(lef, def);
    Logger::initInst();
    eccdb::adapters::bindRtSource(RTI, &fixture.design, &fixture.technology, &fixture.library);
    DataManager::initInst();
    RTI.wrapDatabase();
    EXPECT_EQ(first_layer_names(RTDM.getDatabase()), expected_native_order);
    DataManager::destroyInst();
    eccdb::adapters::bindRtSource(RTI, nullptr, nullptr, nullptr);
  }
}

TEST(Wrap, NativeEccdbProjectsMacroPlacementAndSpacingBeforeRoutingObsNormalization)
{
  TemporaryWorkspace workspace;
  const auto lef = workspace.path("macro-obs.lef");
  const auto def = workspace.path("macro-obs.def");
  std::string lef_text{kGeneratedViaLef};
  lef_text.insert(lef_text.find("END LIBRARY"), R"LEF(
MACRO RAM
  CLASS BLOCK ;
  ORIGIN 0 0 ;
  SIZE 0.8 BY 0.6 ;
  PIN A
    DIRECTION INPUT ;
    PORT
      LAYER M1 ;
        RECT 0.20 0.10 0.30 0.20 ;
    END
  END A
  OBS
    LAYER M1 SPACING 0.12 ;
      RECT 0.10 0.10 0.30 0.30 ;
      RECT 0.30 0.10 0.50 0.30 ;
    LAYER V1 SPACING 0.15 ;
      RECT 0.30 0.15 0.40 0.25 ;
    LAYER M1 SPACING 0.18 ;
      RECT 0.55 0.10 0.65 0.30 ;
    LAYER M2 ;
      RECT 0.10 0.40 0.30 0.50 ;
  END
END RAM
)LEF");
  std::string def_text{kGeneratedViaDef};
  constexpr std::string_view empty{"COMPONENTS 0 ;"};
  def_text.replace(def_text.find(empty), empty.size(), R"DEF(COMPONENTS 2 ;
- fixed RAM + FIXED ( 100 500 ) FS ;
- spare RAM + UNPLACED ;)DEF");
  writeText(lef, lef_text);
  writeText(def, def_text);
  EccdbDesignFixture fixture(lef, def);
  Logger::initInst();
  DataManager::initInst();
  struct Cleanup
  {
    ~Cleanup()
    {
      DataManager::destroyInst();
      eccdb::adapters::bindRtSource(RTI, nullptr, nullptr, nullptr);
    }
  } cleanup;
  eccdb::adapters::bindRtSource(RTI, &fixture.design, &fixture.technology, &fixture.library);
  RTI.wrapDatabase();
  auto& db = RTDM.getDatabase();
  ASSERT_EQ(db.get_macro_list().size(), 2u);
  for (auto& macro : db.get_macro_list()) {
    EXPECT_EQ(macro.get_is_placed(), macro.get_inst_name() == "fixed");
    if (macro.get_is_placed()) {
      EXPECT_EQ(macro.get_body_rect(), PlanarRect(100, 500, 900, 1100));
      EXPECT_EQ(macro.get_placement_body_rect(), macro.get_body_rect());
    }
  }
  ASSERT_EQ(db.get_macro_obs_list().size(), 1u);
  const auto& layers = db.get_macro_obs_list().front().obs_layer_list;
  ASSERT_EQ(layers.size(), 3u);
  EXPECT_TRUE(layers[0].is_routing);
  EXPECT_EQ(layers[0].layer_idx, 0);
  EXPECT_EQ(layers[0].min_spacing, 120);
  EXPECT_EQ(layers[0].bounding_box, PlanarRect(200, 800, 600, 1000));
  EXPECT_EQ(layers[0].obs_rect_list, (std::vector<PlanarRect>{{200, 800, 400, 1000}, {400, 800, 600, 1000}}));
  EXPECT_FALSE(layers[1].is_routing);
  EXPECT_EQ(layers[1].layer_idx, 0);
  EXPECT_EQ(layers[1].min_spacing, 150);
  EXPECT_EQ(layers[1].bounding_box, PlanarRect(400, 850, 500, 950));
  EXPECT_EQ(layers[2].min_spacing, 120);  // iRT uses the first SPACING on M1.
  EXPECT_EQ(layers[2].bounding_box, PlanarRect(650, 800, 750, 1000));

  const auto snapshot = captureBuiltOrder();
  const auto count = [&](BuiltRectKey box) { return std::ranges::count(snapshot.routing_obstacles, box); };
  EXPECT_EQ(count({0, 200, 800, 600, 1000}), 1);
  EXPECT_EQ(count({0, 200, 800, 400, 1000}), 0);
  EXPECT_EQ(count({0, 400, 800, 600, 1000}), 0);
  // Pin A is unconnected. It is a separate obstacle and does not cut the OBS.
  EXPECT_EQ(count({0, 300, 900, 400, 1000}), 1);
  EXPECT_EQ(std::ranges::count(snapshot.cut_obstacles, BuiltRectKey{0, 400, 850, 500, 950}), 1);
}

TEST(Wrap, NativeEccdbCombinesOwnerGeometryAndCompactSpecialWireObstacles)
{
  TemporaryWorkspace workspace;
  const auto lef = workspace.path("mixed-special-net.lef");
  const auto def = workspace.path("mixed-special-net.def");
  writeText(lef, kGeneratedViaLef);
  writeText(def, kGeneratedViaDef);
  EccdbDesignFixture fixture(lef, def);
  auto& routing = fixture.design.routingStorage();
  const auto net = fixture.design.netlistStorage().findSpecialNet("VDD");
  const auto m1 = eccdb::TechRoutingLayerId{fixture.technology.findLayer("M1").entity()};
  const auto m2 = eccdb::TechRoutingLayerId{fixture.technology.findLayer("M2").entity()};
  const std::vector<eccdb::Point> points{{100, 100}, {300, 100}, {300, 200}, {200, 200}, {200, 400}, {100, 400}};
  static_cast<void>(routing.appendNetShape(net, eccdb::DesignNetRectangle{
      .layer = m1, .rectangle = {100, 500, 300, 520}, .route_status = eccdb::DesignWireStatus::kFixed}));
  static_cast<void>(routing.appendNetShape(net, eccdb::DesignNetPolygon{.layer = m2, .points = points}));
  static_cast<void>(routing.appendNetShape(net, eccdb::DesignNetVia{
      .tech_via = fixture.technology.viaMasterStorage().findViaMaster("VIA12"),
      .origins = {{300, 600}, {600, 700}}, .orientation = eccdb::DesignOrientation::kW}));
  Logger::initInst();
  DataManager::initInst();
  struct Cleanup
  {
    ~Cleanup()
    {
      DataManager::destroyInst();
      eccdb::adapters::bindRtSource(RTI, nullptr, nullptr, nullptr);
    }
  } cleanup;
  eccdb::adapters::bindRtSource(RTI, &fixture.design, &fixture.technology, &fixture.library);
  RTI.wrapDatabase();
  const auto snapshot = captureBuiltOrder();
  const auto has = [](const auto& values, BuiltRectKey expected) {
    return std::find(values.begin(), values.end(), expected) != values.end();
  };
  EXPECT_TRUE(has(snapshot.routing_obstacles, {0, 100, 500, 300, 520}));
  EXPECT_TRUE(has(snapshot.routing_obstacles, {0, 220, 520, 380, 680}));
  EXPECT_TRUE(has(snapshot.routing_obstacles, {1, 520, 620, 680, 780}));
  EXPECT_TRUE(has(snapshot.cut_obstacles, {0, 260, 560, 340, 640}));
  EXPECT_TRUE(has(snapshot.cut_obstacles, {0, 560, 660, 640, 740}));
  // The original compact Wire's generated VIA remains present too.
  EXPECT_TRUE(std::ranges::any_of(snapshot.routing_obstacles, [](const auto& box) {
    return std::get<1>(box) < 1000 && std::get<3>(box) > 1000 && std::get<2>(box) < 1000 && std::get<4>(box) > 1000;
  }));
  int64_t polygon_area = 0;
  bool fills_notch = false;
  for (const auto& [layer, ll_x, ll_y, ur_x, ur_y] : snapshot.routing_obstacles) {
    if (layer != 1 || ll_x < 100 || ur_x > 300 || ll_y < 100 || ur_y > 400) continue;
    polygon_area += int64_t{ur_x - ll_x} * (ur_y - ll_y);
    fills_notch |= ll_x < 250 && ur_x > 250 && ll_y < 300 && ur_y > 300;
  }
  EXPECT_EQ(polygon_area, 40000);
  EXPECT_FALSE(fills_notch);
  EXPECT_EQ(std::get<eccdb::DesignNetPolygon>(routing.netShapes(net)[1].shape).points, points);
  EXPECT_EQ(std::get<eccdb::DesignNetRectangle>(routing.netShapes(net).front().shape).route_status,
            eccdb::DesignWireStatus::kFixed);
}

TEST(Wrap, RepresentativeTechnologyFromConfiguredLefDef)
{
  const auto lef_list = envPath("ECCDB_TOOL_LEF_LIST");
  const auto def = envPath("ECCDB_TOOL_DEF");
  if (lef_list.empty() || def.empty()) GTEST_SKIP() << "set ECCDB_TOOL_LEF_LIST and ECCDB_TOOL_DEF for real technology projection";
  std::ifstream input(lef_list);
  ASSERT_TRUE(input);
  std::vector<std::filesystem::path> lefs;
  for (std::string path; std::getline(input, path);) {
    if (!path.empty() && path.back() == '\r') path.pop_back();
    if (!path.empty()) lefs.emplace_back(path);
  }
  ASSERT_GE(lefs.size(), 2U) << "list technology LEF first, followed by cell LEFs";
  using Clock = std::chrono::steady_clock;
  const auto start = Clock::now();
  eccdb::TechStore technology;
  eccdb::LefTechImporter(technology).import(lefs);
  eccdb::LibraryStore library{technology.techRegistry()};
  eccdb::LefLibraryImporter(technology, library).import(lefs);
  eccdb::DesignStore design{technology.techRegistry(), library.libraryRegistry()};
  eccdb::DefDesignImporter(design).import(def);
  const auto imported = Clock::now();
  const auto epoch = design.routingStorage().geometryEpoch();
  const auto drc = eccdb::adapters::makeDrcSource(design, technology, library);
  drc->beginRun();
  const auto environment = drc->environmentShapes(nullptr);
  const auto routed = drc->resultShapes();
  drc->endRun();
  EXPECT_FALSE(environment.empty());
  EXPECT_FALSE(routed.empty());
  const auto projected_drc = Clock::now();
  Logger::initInst();
  DataManager::initInst();
  struct Cleanup
  {
    ~Cleanup()
    {
      DataManager::destroyInst();
      eccdb::adapters::bindRtSource(RTI, nullptr, nullptr, nullptr);
    }
  } cleanup;
  eccdb::adapters::bindRtSource(RTI, &design, &technology, &library);
  RTI.wrapDatabase();
  auto& database = RTDM.getDatabase();
  EXPECT_FALSE(database.get_net_list().empty());
  EXPECT_FALSE(database.get_routing_obstacle_list().empty());
  EXPECT_FALSE(database.get_layer_via_master_list().empty());
  EXPECT_EQ(design.routingStorage().geometryEpoch(), epoch);
  const auto seconds = [](auto begin, auto end) { return std::chrono::duration<double>(end - begin).count(); };
  std::cout << "[REAL_TOOL_PROJECTION] def=" << def << " lef_count=" << lefs.size()
            << " instances=" << design.netlistStorage().instanceCount()
            << " nets=" << design.netlistStorage().netCount()
            << " wires=" << design.routingStorage().wireCount()
            << " shapes=" << design.routingStorage().routingStatistics().shapes.count
            << " drc_environment=" << environment.size() << " drc_routed=" << routed.size()
            << " rt_nets=" << database.get_net_list().size()
            << " rt_routing_obstacles=" << database.get_routing_obstacle_list().size()
            << " rt_cut_obstacles=" << database.get_cut_obstacle_list().size()
            << " import_s=" << seconds(start, imported)
            << " drc_s=" << seconds(imported, projected_drc)
            << " rt_s=" << seconds(projected_drc, Clock::now()) << '\n';
}

TEST(Wrap, NativeEccdbIncludesRoutingBlockage)
{
  TemporaryWorkspace workspace;
  const auto lef = workspace.path("routing-blockage.lef");
  const auto def = workspace.path("routing-blockage.def");
  writeText(lef, kGeneratedViaLef);
  auto def_text = std::string{kGeneratedViaDef};
  const auto end_design = def_text.rfind("END DESIGN\n");
  ASSERT_NE(end_design, std::string::npos);
  def_text.insert(end_design, "BLOCKAGES 1 ;\n- LAYER M1 RECT ( 1400 1400 ) ( 1600 1600 ) ;\nEND BLOCKAGES\n");
  writeText(def, def_text);

  EccdbDesignFixture fixture(lef, def);
  Logger::initInst();
  DataManager::initInst();
  eccdb::adapters::bindRtSource(RTI, &fixture.design, &fixture.technology, &fixture.library);
  RTI.wrapDatabase();
  EXPECT_EQ(RTDM.getDatabase().get_routing_obstacle_list().size(), 3u);
  DataManager::destroyInst();
  eccdb::adapters::bindRtSource(RTI, nullptr, nullptr, nullptr);
}


}  // namespace irt
