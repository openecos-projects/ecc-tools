// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include <gtest/gtest.h>
#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "DRCInterface.hpp"
#include "DRCDesignSource.hpp"
#include "IdrcWrappedDatabaseCompare.h"
#include "adapters/idrc/DRCInterfaceEccdb.h"
#include "DataManager.hpp"
#include "Database.hpp"
#include "Logger.hpp"
#include "context/DatabaseContext.h"
#include "design/DesignStore.h"
#include "design/routing/component/RoutingComponents.h"
#include "def/DefDesignImporter.h"
#include "lef/LefLibraryImporter.h"
#include "lef/LefTechImporter.h"
#include "library/LibraryStore.h"
#include "tech/TechStore.h"

namespace idrc {
namespace {

std::filesystem::path envPath(const char* name)
{
  if (const char* value = std::getenv(name); value != nullptr && value[0] != '\0') {
    return value;
  }
  return {};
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

constexpr std::string_view kShapeFixtureLef = R"LEF(VERSION 5.8 ;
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

MACRO OBS_CELL
  CLASS CORE ;
  ORIGIN 0 0 ;
  SIZE 0.20 BY 0.20 ;
  SYMMETRY X Y ;
  OBS
    LAYER M1 ;
      RECT 0 0 0.20 0.20 ;
  END
END OBS_CELL
END LIBRARY
)LEF";

constexpr std::string_view kShapeFixtureDef = R"DEF(VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN idrc_shape_fixture ;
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

COMPONENTS 2 ;
- placed_obs OBS_CELL + PLACED ( 200 400 ) N ;
- unplaced_obs OBS_CELL + UNPLACED ;
END COMPONENTS
PINS 0 ;
END PINS
SPECIALNETS 1 ;
- VDD
  + USE POWER
  + ROUTED M1 0 + SHAPE STRIPE ( 1000 1000 ) GENERATED12
  ;
END SPECIALNETS
BLOCKAGES 1 ;
- LAYER M2
  RECT ( 1400 1400 ) ( 1600 1600 ) ;
END BLOCKAGES
NETS 2 ;
- z_sig
  + ROUTED M1 ( 100 100 ) ( 500 100 ) VIA12
  ;
- a_sig
  + ROUTED M1 ( 100 300 ) ( 500 300 )
  ;
END NETS
END DESIGN
)DEF";

// A boundary route is intentionally centered on y=0.  DEF describes the
// centerline, so its physical M1 geometry extends to y=-50 and must not be
// clipped by the iDRC input projection.  The VIA12 at the second endpoint
// also verifies that an overlapping negative-coordinate via is retained.
constexpr std::string_view kBoundaryWireFixtureDef = R"DEF(VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN idrc_boundary_wire_fixture ;
UNITS DISTANCE MICRONS 1000 ;

DIEAREA ( 0 0 ) ( 1000 1000 ) ;
PINS 2 ;
- boundary_io
  + NET boundary
  + DIRECTION INPUT
  + USE SIGNAL
  + PORT
    + LAYER M1 ( -50 -50 ) ( 50 50 )
    + PLACED ( 250 50 ) N
  ;
- boundary_peer
  + NET boundary
  + DIRECTION OUTPUT
  + USE SIGNAL
  + PORT
    + LAYER M1 ( -25 -25 ) ( 25 25 )
    + PLACED ( 750 750 ) N
  ;
END PINS
NETS 1 ;
- boundary
  ( PIN boundary_io )
  ( PIN boundary_peer )
  + ROUTED M1 ( 250 0 ) ( 500 0 ) VIA12
  ;
END NETS
END DESIGN
)DEF";

constexpr std::string_view kFlushProjectionFixtureDef = R"DEF(VERSION 5.8 ;
DESIGN idrc_flush_projection_fixture ;
UNITS DISTANCE MICRONS 1000 ;

DIEAREA ( 0 0 ) ( 1000 1000 ) ;
NETS 3 ;
- boundary_plain
  + ROUTED M1 ( 250 0 ) ( 500 0 )
  ;
- boundary_reversed_flush
  + ROUTED M1 ( 500 100 0 ) ( 250 100 )
  ;
- boundary_reversed_vertical_flush
  + ROUTED M1 ( 100 500 0 ) ( 100 250 )
  ;
END NETS
END DESIGN
)DEF";

class TemporaryWorkspace
{
 public:
  TemporaryWorkspace()
  {
    _directory = std::filesystem::path(testing::TempDir()) / ("idrc-adapter-diff-" + std::to_string(getpid()));
    std::filesystem::remove_all(_directory);
    std::filesystem::create_directories(_directory);
  }

  ~TemporaryWorkspace()
  {
    std::error_code error;
    std::filesystem::remove_all(_directory, error);
  }

  [[nodiscard]] std::filesystem::path path(std::string_view name) const { return _directory / name; }

 private:
  std::filesystem::path _directory;
};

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

struct NativeEnvironmentShapes
{
  std::vector<ids::Shape> shapes;
  std::set<size_t> obstacle_indices;
};

NativeEnvironmentShapes nativeEnvironmentShapeBatch(eccdb::DesignStore& design, eccdb::TechStore& technology,
                                                     eccdb::LibraryStore& library)
{
  const auto source = eccdb::adapters::makeDrcSource(design, technology, library);
  source->beginRun();
  NativeEnvironmentShapes batch;
  batch.shapes = source->environmentShapes(&batch.obstacle_indices);
  source->endRun();
  return batch;
}

std::vector<ids::Shape> nativeEnvironmentShapes(eccdb::DesignStore& design, eccdb::TechStore& technology,
                                                 eccdb::LibraryStore& library)
{
  return nativeEnvironmentShapeBatch(design, technology, library).shapes;
}

std::vector<ids::Shape> nativeResultShapes(eccdb::DesignStore& design, eccdb::TechStore& technology,
                                            eccdb::LibraryStore& library)
{
  const auto source = eccdb::adapters::makeDrcSource(design, technology, library);
  source->beginRun();
  auto shapes = source->resultShapes();
  source->endRun();
  return shapes;
}

using NetNames = std::vector<std::string>;

NetNames eccdbNetNames(const eccdb::DesignStore& design)
{
  NetNames names;
  for (const auto net : design.netlistStorage().regularNets()) {
    names.push_back(design.netlistStorage().net(net).name);
  }
  for (const auto net : design.netlistStorage().specialNets()) {
    names.push_back(design.netlistStorage().net(net).name);
  }
  return names;
}

struct ShapeKey
{
  std::string net_name;
  int32_t layer_idx = -1;
  bool is_routing = false;
  int32_t ll_x = 0;
  int32_t ll_y = 0;
  int32_t ur_x = 0;
  int32_t ur_y = 0;

  [[nodiscard]] auto tuple() const
  {
    return std::make_tuple(net_name, layer_idx, is_routing, ll_x, ll_y, ur_x, ur_y);
  }

  [[nodiscard]] bool operator<(const ShapeKey& other) const { return tuple() < other.tuple(); }
  [[nodiscard]] bool operator==(const ShapeKey& other) const { return tuple() == other.tuple(); }
};

std::vector<ShapeKey> canonicalShapes(const std::vector<ids::Shape>& shapes, const NetNames& net_names)
{
  std::vector<ShapeKey> keys;
  keys.reserve(shapes.size());
  for (const auto& shape : shapes) {
    const auto net_index = static_cast<size_t>(shape.net_idx);
    keys.push_back(ShapeKey{.net_name = shape.net_idx >= 0 && net_index < net_names.size() ? net_names[net_index] : "<invalid>",
                            .layer_idx = shape.layer_idx,
                            .is_routing = shape.is_routing,
                            .ll_x = shape.ll_x,
                            .ll_y = shape.ll_y,
                            .ur_x = shape.ur_x,
                            .ur_y = shape.ur_y});
  }
  std::sort(keys.begin(), keys.end());
  return keys;
}

std::string shapeToString(const ShapeKey& shape)
{
  std::ostringstream out;
  out << "net=" << shape.net_name << " layer=" << shape.layer_idx << " routing=" << (shape.is_routing ? "true" : "false") << " rect=("
      << shape.ll_x << ',' << shape.ll_y << ',' << shape.ur_x << ',' << shape.ur_y << ')';
  return out.str();
}

void expectShapeListsEqual(std::string_view tag, const std::vector<ids::Shape>& left, const NetNames& left_names,
                           const std::vector<ids::Shape>& right, const NetNames& right_names)
{
  const auto left_keys = canonicalShapes(left, left_names);
  const auto right_keys = canonicalShapes(right, right_names);
  ASSERT_EQ(left_keys.size(), right_keys.size()) << tag;
  for (size_t index = 0; index < left_keys.size(); ++index) {
    ASSERT_EQ(left_keys[index], right_keys[index]) << tag << " first_diff=" << index << " left=" << shapeToString(left_keys[index])
                                                  << " right=" << shapeToString(right_keys[index]);
  }
}

struct ViolationKey
{
  std::string violation_type;
  int32_t layer_idx = -1;
  bool is_routing = false;
  int32_t ll_x = 0;
  int32_t ll_y = 0;
  int32_t ur_x = 0;
  int32_t ur_y = 0;
  std::vector<std::string> net_names;
  int32_t required_size = 0;

  [[nodiscard]] auto tuple() const
  {
    return std::make_tuple(violation_type, layer_idx, is_routing, ll_x, ll_y, ur_x, ur_y, net_names, required_size);
  }

  [[nodiscard]] bool operator<(const ViolationKey& other) const { return tuple() < other.tuple(); }
  [[nodiscard]] bool operator==(const ViolationKey& other) const { return tuple() == other.tuple(); }
};

std::vector<ViolationKey> canonicalViolations(const std::vector<ids::Violation>& violations, const NetNames& net_names)
{
  std::vector<ViolationKey> keys;
  keys.reserve(violations.size());
  for (const auto& violation : violations) {
    std::vector<std::string> violation_net_names;
    violation_net_names.reserve(violation.violation_net_set.size());
    for (const auto net_idx : violation.violation_net_set) {
      if (net_idx < 0) {
        violation_net_names.emplace_back("<invalid>");
      } else {
        const auto index = static_cast<size_t>(net_idx);
        violation_net_names.emplace_back(index < net_names.size() ? net_names[index] : "<invalid>");
      }
    }
    std::sort(violation_net_names.begin(), violation_net_names.end());
    keys.push_back(ViolationKey{.violation_type = violation.violation_type,
                                .layer_idx = violation.layer_idx,
                                .is_routing = violation.is_routing,
                                .ll_x = violation.ll_x,
                                .ll_y = violation.ll_y,
                                .ur_x = violation.ur_x,
                                .ur_y = violation.ur_y,
                                .net_names = std::move(violation_net_names),
                                .required_size = violation.required_size});
  }
  std::sort(keys.begin(), keys.end());
  return keys;
}

std::string violationToString(const ViolationKey& violation)
{
  std::ostringstream out;
  out << "type=" << violation.violation_type << " layer=" << violation.layer_idx << " routing=" << (violation.is_routing ? "true" : "false")
      << " rect=(" << violation.ll_x << ',' << violation.ll_y << ',' << violation.ur_x << ',' << violation.ur_y << ") nets={";
  for (size_t index = 0; index < violation.net_names.size(); ++index) {
    if (index != 0) {
      out << ',';
    }
    out << violation.net_names[index];
  }
  out << "} required=" << violation.required_size;
  return out.str();
}

void expectViolationListsEqual(std::string_view tag, const std::vector<ids::Violation>& left, const NetNames& left_names,
                               const std::vector<ids::Violation>& right, const NetNames& right_names)
{
  const auto left_keys = canonicalViolations(left, left_names);
  const auto right_keys = canonicalViolations(right, right_names);
  std::ostringstream details;
  if (left_keys.size() != right_keys.size()) {
    details << tag << "\nleft:";
    for (const auto& violation : left_keys) {
      details << "\n  " << violationToString(violation);
    }
    details << "\nright:";
    for (const auto& violation : right_keys) {
      details << "\n  " << violationToString(violation);
    }
  }
  ASSERT_EQ(left_keys.size(), right_keys.size()) << details.str();
  for (size_t index = 0; index < left_keys.size(); ++index) {
    ASSERT_EQ(left_keys[index], right_keys[index]) << tag << " first_diff=" << index << " left=" << violationToString(left_keys[index])
                                                  << " right=" << violationToString(right_keys[index]);
  }
}

}  // namespace

TEST(Shapes, BoundaryWireKeepsNegativeEnvelopeAndViaFootprint)
{
  TemporaryWorkspace workspace;
  const auto lef = workspace.path("boundary-wire.lef");
  const auto def = workspace.path("boundary-wire.def");
  writeText(lef, kShapeFixtureLef);
  writeText(def, kBoundaryWireFixtureDef);

  eccdb::TechStore tech;
  eccdb::LefTechImporter(tech).import(lef);
  eccdb::LibraryStore library{tech.techRegistry()};
  eccdb::LefLibraryImporter(tech, library).import(lef);
  eccdb::DesignStore design{tech.techRegistry(), library.libraryRegistry()};
  eccdb::DefDesignImporter(design).import(def);
  const auto eccdb_env = nativeEnvironmentShapes(design, tech, library);
  const auto eccdb_result = nativeResultShapes(design, tech, library);

  const auto eccdb_names = eccdbNetNames(design);
  const auto env_keys = canonicalShapes(eccdb_env, eccdb_names);
  const auto result_keys = canonicalShapes(eccdb_result, eccdb_names);
  const auto has_env = [&](const ShapeKey& expected) {
    return std::find(env_keys.begin(), env_keys.end(), expected) != env_keys.end();
  };
  const auto has_result = [&](const ShapeKey& expected) {
    return std::find(result_keys.begin(), result_keys.end(), expected) != result_keys.end();
  };

  EXPECT_TRUE(has_env(ShapeKey{.net_name = "boundary", .layer_idx = 0, .is_routing = true,
                                .ll_x = 200, .ll_y = 0, .ur_x = 300, .ur_y = 100}))
      << "the DEF IO-port local rectangle must be translated by its PORT placement";
  EXPECT_TRUE(has_result(ShapeKey{.net_name = "boundary", .layer_idx = 0, .is_routing = true,
                                   .ll_x = 200, .ll_y = -50, .ur_x = 550, .ur_y = 50}))
      << "a y=0 centerline must retain its negative half-width envelope";
  EXPECT_TRUE(has_result(ShapeKey{.net_name = "boundary", .layer_idx = 0, .is_routing = true,
                                   .ll_x = 420, .ll_y = -80, .ur_x = 580, .ur_y = 80}))
      << "the lower routing footprint of VIA12 must retain negative coordinates";
  EXPECT_TRUE(has_result(ShapeKey{.net_name = "boundary", .layer_idx = 1, .is_routing = true,
                                   .ll_x = 420, .ll_y = -80, .ur_x = 580, .ur_y = 80}))
      << "the upper routing footprint of VIA12 must retain negative coordinates";

}

TEST(IdrcRouteRules, ProjectsNetAndPathSpacingOntoViaMetalOnly)
{
  TemporaryWorkspace workspace;
  const auto lef = workspace.path("ndr.lef");
  const auto def = workspace.path("ndr.def");
  std::string tech_text{kShapeFixtureLef};
  tech_text.insert(tech_text.find("SITE CORE"), R"LEF(NONDEFAULTRULE LEF_NDR
  LAYER M1 WIDTH 0.10 ; SPACING 0.25 ; END M1
END LEF_NDR
)LEF");
  writeText(lef, tech_text);
  writeText(def, R"DEF(VERSION 5.8 ;
DESIGN ndr ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 2000 2000 ) ;
NONDEFAULTRULES 1 ;
- WIDE + HARDSPACING + LAYER M1 WIDTH 100 SPACING 180 + LAYER M2 WIDTH 100 SPACING 220 ;
END NONDEFAULTRULES
NETS 1 ;
- clk + NONDEFAULTRULE WIDE
  + ROUTED M1 ( 100 100 ) ( 500 100 ) VIA12
    NEW M1 TAPER ( 100 500 ) ( 500 500 )
    NEW M1 TAPERRULE LEF_NDR ( 100 900 ) ( 500 900 ) ;
END NETS
END DESIGN
)DEF");
  eccdb::TechStore tech;
  eccdb::LefTechImporter(tech).import(lef);
  eccdb::LibraryStore library{tech.techRegistry()};
  eccdb::LefLibraryImporter(tech, library).import(lef);
  eccdb::DesignStore design{tech.techRegistry(), library.libraryRegistry()};
  eccdb::DefDesignImporter(design).import(def);

  const auto shapes = nativeResultShapes(design, tech, library);
  ASSERT_EQ(shapes.size(), 6U);
  int cuts = 0, lower = 0, upper = 0, taper = 0, override_rule = 0;
  for (const auto& shape : shapes) {
    EXPECT_EQ(shape.source_type, ids::Shape::SourceType::kRegularWire);
    if (!shape.is_routing) {
      ++cuts;
      EXPECT_EQ(shape.ndr_spacing, 0);
      EXPECT_FALSE(shape.hard_spacing);
    } else if (shape.ll_y == 450) {
      ++taper;
      EXPECT_EQ(shape.ndr_spacing, 0);
      EXPECT_FALSE(shape.hard_spacing);
    } else if (shape.ll_y == 850) {
      ++override_rule;
      EXPECT_EQ(shape.ndr_spacing, 250);
      EXPECT_FALSE(shape.hard_spacing);
    } else {
      shape.layer_idx == 0 ? ++lower : ++upper;
      EXPECT_EQ(shape.ndr_spacing, shape.layer_idx == 0 ? 180 : 220);
      EXPECT_TRUE(shape.hard_spacing);
    }
  }
  EXPECT_EQ(std::make_tuple(cuts, lower, upper, taper, override_rule), std::make_tuple(1, 2, 1, 1, 1));
}

TEST(NetIndex, EccdbRunSnapshotTracksShapeOrdinalsAndRefreshesAfterStructuralChanges)
{
  TemporaryWorkspace workspace;
  const auto lef = workspace.path("net-index-fixture.lef");
  const auto def = workspace.path("net-index-fixture.def");
  writeText(lef, kShapeFixtureLef);
  writeText(def, kShapeFixtureDef);

  eccdb::TechStore tech;
  eccdb::LefTechImporter(tech).import(lef);
  eccdb::LibraryStore library{tech.techRegistry()};
  eccdb::LefLibraryImporter(tech, library).import(lef);
  eccdb::DesignStore design{tech.techRegistry(), library.libraryRegistry()};
  eccdb::DefDesignImporter(design).import(def);

  auto& netlist = design.netlistStorage();
  const auto retired_regular = netlist.createNet(eccdb::DesignNet{.name = "retired_regular"});
  const auto retired_special = netlist.createSpecialNet(eccdb::DesignNet{.name = "retired_special"});

  const auto init = [&](std::string_view directory) {
    std::map<std::string, std::any> config;
    config.emplace("-temp_directory_path", workspace.path(directory).string());
    config.emplace("-thread_number", 1);
    DRCI.initDRC(std::move(config), true);
  };
  const auto expect_snapshot = [&]() {
    const auto regular = netlist.regularNets();
    const auto special = netlist.specialNets();
    const auto names = eccdbNetNames(design);
    EXPECT_EQ(names.size(), regular.size() + special.size());
    for (size_t index = 0; index < regular.size(); ++index) {
      EXPECT_EQ(DRCI.getNetName(static_cast<int32_t>(index)), netlist.net(regular[index]).name);
    }
    for (size_t index = 0; index < special.size(); ++index) {
      EXPECT_EQ(DRCI.getNetName(static_cast<int32_t>(regular.size() + index)), netlist.net(special[index]).name);
    }
    EXPECT_EQ(DRCI.getNetName(-1), "obs");
    EXPECT_EQ(DRCI.getNetName(-2), "<invalid_eccdb_net:-2>");
    EXPECT_EQ(DRCI.getNetName(static_cast<int32_t>(names.size())),
              "<invalid_eccdb_net:" + std::to_string(names.size()) + ">");
    return names;
  };

  Logger::initInst();
  const auto source = eccdb::adapters::makeDrcSource(design, tech, library);
  DRCI.setDesignSource(source);
  init("net-index-initial");
  const auto initial_names = expect_snapshot();
  const auto initial_shapes = source->resultShapes();
  ASSERT_FALSE(initial_shapes.empty());
  const auto shape_name = [&](int32_t ll_x, int32_t ll_y, int32_t ur_x, int32_t ur_y) {
    const auto shape = std::find_if(initial_shapes.begin(), initial_shapes.end(), [&](const ids::Shape& candidate) {
      return candidate.ll_x == ll_x && candidate.ll_y == ll_y && candidate.ur_x == ur_x && candidate.ur_y == ur_y;
    });
    EXPECT_NE(shape, initial_shapes.end());
    return shape == initial_shapes.end() ? std::string{} : DRCI.getNetName(shape->net_idx);
  };
  EXPECT_EQ(shape_name(50, 50, 550, 150), "z_sig");
  EXPECT_EQ(shape_name(50, 250, 550, 350), "a_sig");
  DRCI.destroyDRC();

  // Change the object set, rather than merely renaming an old entry.  The
  // second run has one additional regular net and one additional special net.
  ASSERT_TRUE(netlist.destroyNet(retired_regular));
  ASSERT_TRUE(netlist.destroyNet(retired_special));
  static_cast<void>(netlist.createNet(eccdb::DesignNet{.name = "late_regular_0"}));
  static_cast<void>(netlist.createNet(eccdb::DesignNet{.name = "late_regular_1"}));
  const auto late_special_0 = netlist.createSpecialNet(eccdb::DesignNet{.name = "late_special_0"});
  static_cast<void>(netlist.createSpecialNet(eccdb::DesignNet{.name = "late_special_1"}));
  const auto m2 = eccdb::TechRoutingLayerId{tech.findLayer("M2").entity()};
  static_cast<void>(design.routingStorage().appendNetShape(
      late_special_0, eccdb::DesignNetRectangle{.layer = m2, .rectangle = {1700, 300, 1800, 400}}));

  init("net-index-refreshed");
  const auto refreshed_names = expect_snapshot();
  EXPECT_GT(refreshed_names.size(), initial_names.size());
  EXPECT_EQ(std::find(refreshed_names.begin(), refreshed_names.end(), "retired_regular"), refreshed_names.end());
  EXPECT_EQ(std::find(refreshed_names.begin(), refreshed_names.end(), "retired_special"), refreshed_names.end());
  EXPECT_NE(std::find(refreshed_names.begin(), refreshed_names.end(), "late_regular_0"), refreshed_names.end());
  EXPECT_NE(std::find(refreshed_names.begin(), refreshed_names.end(), "late_regular_1"), refreshed_names.end());
  EXPECT_NE(std::find(refreshed_names.begin(), refreshed_names.end(), "late_special_0"), refreshed_names.end());
  EXPECT_NE(std::find(refreshed_names.begin(), refreshed_names.end(), "late_special_1"), refreshed_names.end());

  const auto refreshed_shapes = source->resultShapes();
  const auto late_shape = std::find_if(refreshed_shapes.begin(), refreshed_shapes.end(), [](const ids::Shape& candidate) {
    return candidate.ll_x == 1700 && candidate.ll_y == 300 && candidate.ur_x == 1800 && candidate.ur_y == 400;
  });
  ASSERT_NE(late_shape, refreshed_shapes.end());
  EXPECT_EQ(DRCI.getNetName(late_shape->net_idx), "late_special_0");
  DRCI.destroyDRC();

  // Once the run ends, the public lookup intentionally returns to the live
  // source; this also proves destroy cleared the stale run table.
  const auto live_names = eccdbNetNames(design);
  ASSERT_FALSE(live_names.empty());
  EXPECT_EQ(DRCI.getNetName(static_cast<int32_t>(live_names.size() - 1)), live_names.back());
  DRCI.setDesignSource(nullptr);
}

TEST(Source, DatabaseContextCanAttachAndDetachNativeSource)
{
  TemporaryWorkspace workspace;
  const auto lef = workspace.path("context-fixture.lef");
  const auto def = workspace.path("context-fixture.def");
  writeText(lef, kShapeFixtureLef);
  writeText(def, kShapeFixtureDef);

  eccdb::TechStore tech;
  eccdb::LefTechImporter(tech).import(lef);
  eccdb::LibraryStore library{tech.techRegistry()};
  eccdb::LefLibraryImporter(tech, library).import(lef);
  eccdb::DesignStore design{tech.techRegistry(), library.libraryRegistry()};
  eccdb::DefDesignImporter(design).import(def);

  Logger::initInst();
  eccdb::DatabaseContext context(tech, library, design);
  const auto run_bound_source = [&](std::string_view directory, std::string_view expected_design_name) {
    std::map<std::string, std::any> config;
    config.emplace("-temp_directory_path", workspace.path(directory).string());
    config.emplace("-thread_number", 1);
    DRCI.initDRC(std::move(config), true);
    EXPECT_EQ(DRCDM.getDatabase().get_design_name(), expected_design_name);
    DRCI.destroyDRC();
  };

  eccdb::adapters::bindDrcSource(DRCI, context);
  run_bound_source("context-reference", "idrc_shape_fixture");
  const auto from_reference = nativeResultShapes(design, tech, library);
  eccdb::adapters::bindDrcSource(DRCI, &context);
  run_bound_source("context-pointer", "idrc_shape_fixture");
  const auto from_pointer = nativeResultShapes(design, tech, library);
  eccdb::adapters::bindDrcSource(DRCI, nullptr);
  eccdb::adapters::bindDrcSource(DRCI, &context);
  run_bound_source("context-reattach", "idrc_shape_fixture");
  const auto after_reattach = nativeResultShapes(design, tech, library);
  eccdb::adapters::bindDrcSource(DRCI, nullptr);

  expectShapeListsEqual("context pointer", from_reference, eccdbNetNames(design), from_pointer, eccdbNetNames(design));
  expectShapeListsEqual("context reattach", from_reference, eccdbNetNames(design), after_reattach, eccdbNetNames(design));
}

TEST(Source, PublicInitUsesNativeDatabaseWrapperWithoutIdb)
{
  TemporaryWorkspace workspace;
  const auto lef = workspace.path("native-init.lef");
  const auto def = workspace.path("native-init.def");
  writeText(lef, kShapeFixtureLef);
  writeText(def, kShapeFixtureDef);

  eccdb::TechStore tech;
  eccdb::LefTechImporter(tech).import(lef);
  eccdb::LibraryStore library{tech.techRegistry()};
  eccdb::LefLibraryImporter(tech, library).import(lef);
  eccdb::DesignStore design{tech.techRegistry(), library.libraryRegistry()};
  eccdb::DefDesignImporter(design).import(def);

  // Do not populate iDB.  This exercises initDRC's public native path, which
  // previously re-entered DataManager's unconditional iDB wrapper.
  Logger::initInst();
  const auto source = eccdb::adapters::makeDrcSource(design, tech, library);
  DRCI.setDesignSource(source);
  std::map<std::string, std::any> config;
  config.emplace("-temp_directory_path", workspace.path("native-init-drc").string());
  config.emplace("-thread_number", 1);
  DRCI.initDRC(std::move(config), true);

  auto& database = DRCDM.getDatabase();
  EXPECT_EQ(database.get_design_name(), "idrc_shape_fixture");
  EXPECT_EQ(database.get_micron_dbu(), 1000);
  EXPECT_EQ(database.get_routing_layer_list().size(), 2U);
  EXPECT_EQ(database.get_cut_layer_list().size(), 1U);
  EXPECT_FALSE(source->resultShapes().empty());

  DRCI.destroyDRC();
  DRCI.setDesignSource(nullptr);
}

TEST(Shapes, UsesViaExitLayerAndAllSegmentsForRegularWire)
{
  constexpr std::string_view def_text = R"DEF(VERSION 5.8 ;
DESIGN routed_shape ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 1000 1000 ) ;
NETS 1 ;
- signal + ROUTED M1 ( 100 100 ) ( 500 100 ) VIA12 RECT ( -20 -20 20 20 ) ( 500 700 ) ;
END NETS
END DESIGN
)DEF";

  TemporaryWorkspace workspace;
  const auto lef = workspace.path("layer-transition.lef");
  const auto def = workspace.path("layer-transition.def");
  writeText(lef, kShapeFixtureLef);
  writeText(def, def_text);

  eccdb::TechStore tech;
  eccdb::LefTechImporter(tech).import(lef);
  eccdb::LibraryStore library{tech.techRegistry()};
  eccdb::LefLibraryImporter(tech, library).import(lef);
  eccdb::DesignStore design{tech.techRegistry(), library.libraryRegistry()};
  eccdb::DefDesignImporter(design).import(def);

  Logger::initInst();
  const auto shapes = nativeResultShapes(design, tech, library);
  const auto keys = canonicalShapes(shapes, eccdbNetNames(design));
  const auto has_shape = [&](const ShapeKey& expected) {
    return std::find(keys.begin(), keys.end(), expected) != keys.end();
  };

  EXPECT_TRUE(has_shape(ShapeKey{.net_name = "signal", .layer_idx = 0, .is_routing = true,
                                 .ll_x = 50, .ll_y = 50, .ur_x = 550, .ur_y = 150}));
  EXPECT_TRUE(has_shape(ShapeKey{.net_name = "signal", .layer_idx = 1, .is_routing = true,
                                 .ll_x = 450, .ll_y = 50, .ur_x = 550, .ur_y = 750}))
      << "the segment after VIA12 belongs to M2";
  EXPECT_TRUE(has_shape(ShapeKey{.net_name = "signal", .layer_idx = 1, .is_routing = true,
                                 .ll_x = 480, .ll_y = 80, .ur_x = 520, .ur_y = 120}))
      << "the RECT after VIA12 belongs to M2";
}


}  // namespace idrc
