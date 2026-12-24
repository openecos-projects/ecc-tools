// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include <gtest/gtest.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "And2Fixture.h"
#include "DesignSemanticSnapshot.h"
#include "IspdFixture.h"
#include "StructuredDesignSemanticDiffer.h"
#include "design/DesignStore.h"
#include "def/DefDesignExporter.h"
#include "def/DefDesignImporter.h"
#include "lef/LefLibraryImporter.h"
#include "lef/LefTechImporter.h"
#include "library/LibraryStore.h"
#include "tech/TechStore.h"

namespace eccdb {
namespace {

std::filesystem::path openDbTclExecutable()
{
  if (const char* value = std::getenv("OPENDB_TCL"); value != nullptr && value[0] != '\0') {
    return value;
  }
#ifdef OPENDB_TCL_DEFAULT
  return OPENDB_TCL_DEFAULT;
#else
  return {};
#endif
}

std::filesystem::path openDbPythonExecutable()
{
  if (const char* value = std::getenv("OPENDB_PYTHON"); value != nullptr && value[0] != '\0') {
    return value;
  }
#ifdef OPENDB_PYTHON_DEFAULT
  return OPENDB_PYTHON_DEFAULT;
#else
  return {};
#endif
}

std::filesystem::path openDbPythonPath()
{
  if (const char* value = std::getenv("OPENDB_PYTHONPATH"); value != nullptr && value[0] != '\0') {
    return value;
  }
#ifdef OPENDB_PYTHONPATH_DEFAULT
  return OPENDB_PYTHONPATH_DEFAULT;
#else
  return {};
#endif
}

std::filesystem::path openRoadSource()
{
  if (const char* value = std::getenv("OPENROAD_SOURCE_DIR"); value != nullptr && value[0] != '\0') {
    return value;
  }
#ifdef OPENROAD_SOURCE_DEFAULT
  return OPENROAD_SOURCE_DEFAULT;
#else
  return {};
#endif
}

std::filesystem::path ispd18Source()
{
  if (const char* value = std::getenv("ECCDB_ISPD18_ROOT"); value != nullptr && value[0] != '\0') {
    return value;
  }
  return {};
}

std::filesystem::path ispd19Source()
{
  if (const char* value = std::getenv("ECCDB_ISPD19_ROOT"); value != nullptr && value[0] != '\0') {
    return value;
  }
  return {};
}

class TemporaryWorkspace
{
 public:
  TemporaryWorkspace()
  {
    auto pattern = (std::filesystem::path(testing::TempDir()) / "eccdb-opendb-diff-XXXXXX").string();
    if (!mkdtemp(pattern.data())) {
      throw std::runtime_error("cannot create OpenDB differential workspace: " + pattern);
    }
    _directory = pattern;
  }

  ~TemporaryWorkspace()
  {
    std::error_code error;
    std::filesystem::remove_all(_directory, error);
  }

  std::filesystem::path write(std::string_view name, std::string_view contents) const
  {
    const auto path = _directory / name;
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output) {
      throw std::runtime_error("cannot create differential-test input: " + path.string());
    }
    output << contents;
    if (!output) {
      throw std::runtime_error("cannot write differential-test input: " + path.string());
    }
    return path;
  }

  [[nodiscard]] std::filesystem::path path(std::string_view name) const { return _directory / name; }

 private:
  std::filesystem::path _directory;
};

std::string readText(const std::filesystem::path& path)
{
  std::ifstream input(path, std::ios::binary);
  std::ostringstream contents;
  contents << input.rdbuf();
  return contents.str();
}

int runOpenDb(const std::filesystem::path& executable, const std::filesystem::path& script,
              const std::vector<std::filesystem::path>& lefs, const std::filesystem::path& input_def,
              const std::filesystem::path& output_def, const std::filesystem::path& log,
              const std::filesystem::path& module_directory = {})
{
  if (lefs.empty()) {
    return 127;
  }
  std::vector<std::string> arguments{executable.string(), script.string()};
  auto next_lef = lefs.begin();
  if (module_directory.empty()) {
    arguments.push_back(next_lef->string());
    ++next_lef;
  }
  arguments.push_back(input_def.string());
  arguments.push_back(output_def.string());
  for (; next_lef != lefs.end(); ++next_lef) {
    arguments.push_back(next_lef->string());
  }
  std::vector<char*> argument_pointers;
  argument_pointers.reserve(arguments.size() + 1u);
  for (auto& argument : arguments) {
    argument_pointers.push_back(argument.data());
  }
  argument_pointers.push_back(nullptr);

  const pid_t child = fork();
  if (child < 0) {
    throw std::runtime_error("fork failed while starting OpenDB");
  }
  if (child == 0) {
    const auto log_file = std::fopen(log.c_str(), "w");
    if (log_file != nullptr) {
      dup2(fileno(log_file), STDOUT_FILENO);
      dup2(fileno(log_file), STDERR_FILENO);
    }
    if (!module_directory.empty()) {
      setenv("PYTHONPATH", module_directory.c_str(), 1);
    }
    execv(executable.c_str(), argument_pointers.data());
    _exit(127);
  }

  int status = 0;
  if (waitpid(child, &status, 0) != child) {
    throw std::runtime_error("waitpid failed while running OpenDB");
  }
  if (!WIFEXITED(status)) {
    return 128;
  }
  return WEXITSTATUS(status);
}

bool hasOpenDbRuntime()
{
  const auto python = openDbPythonExecutable();
  const auto module_directory = openDbPythonPath();
  if (!python.empty() && std::filesystem::is_regular_file(python) && std::filesystem::is_regular_file(module_directory / "odb.py")
      && std::filesystem::is_regular_file(module_directory / "_odb.so")) {
    return true;
  }
  const auto odbtcl = openDbTclExecutable();
  return !odbtcl.empty() && std::filesystem::is_regular_file(odbtcl);
}

int normalizeWithOpenDb(const std::vector<std::filesystem::path>& lefs, const std::filesystem::path& input_def,
                        const std::filesystem::path& output_def, const std::filesystem::path& log)
{
  const auto python = openDbPythonExecutable();
  const auto module_directory = openDbPythonPath();
  if (!python.empty() && std::filesystem::is_regular_file(python) && std::filesystem::is_regular_file(module_directory / "odb.py")
      && std::filesystem::is_regular_file(module_directory / "_odb.so")) {
    return runOpenDb(python, OPENDB_NORMALIZE_DEF_PYTHON_SCRIPT, lefs, input_def, output_def, log, module_directory);
  }

  const auto odbtcl = openDbTclExecutable();
  if (!odbtcl.empty() && std::filesystem::is_regular_file(odbtcl) && !lefs.empty()) {
    return runOpenDb(odbtcl, OPENDB_NORMALIZE_DEF_SCRIPT, lefs, input_def, output_def, log);
  }
  return 127;
}

int runSi2Reader(const std::filesystem::path& executable, const std::vector<std::string>& arguments,
                 const std::filesystem::path& output, const std::filesystem::path& log)
{
  const pid_t child = fork();
  if (child < 0) {
    throw std::runtime_error("fork failed while starting Si2 reader/writer");
  }
  if (child == 0) {
    const auto output_file = std::fopen(output.c_str(), "w");
    const auto log_file = std::fopen(log.c_str(), "w");
    if (output_file == nullptr || log_file == nullptr) {
      _exit(126);
    }
    dup2(fileno(output_file), STDOUT_FILENO);
    dup2(fileno(log_file), STDERR_FILENO);

    std::vector<std::string> command{executable.string()};
    command.insert(command.end(), arguments.begin(), arguments.end());
    std::vector<char*> pointers;
    pointers.reserve(command.size() + 1u);
    for (auto& argument : command) {
      pointers.push_back(argument.data());
    }
    pointers.push_back(nullptr);
    execv(executable.c_str(), pointers.data());
    _exit(127);
  }

  int status = 0;
  if (waitpid(child, &status, 0) != child || !WIFEXITED(status)) {
    return 128;
  }
  return WEXITSTATUS(status);
}

std::size_t lineCount(std::string_view text)
{
  return static_cast<std::size_t>(std::count(text.begin(), text.end(), '\n')) + (!text.empty() && text.back() != '\n');
}

std::size_t linePrefixCount(std::string_view text, std::string_view prefix)
{
  std::size_t result = 0;
  std::size_t position = 0;
  while (position < text.size()) {
    const auto end = text.find('\n', position);
    const auto line = text.substr(position, end == std::string_view::npos ? text.size() - position : end - position);
    result += line.starts_with(prefix);
    if (end == std::string_view::npos) {
      break;
    }
    position = end + 1u;
  }
  return result;
}

void expectByteEqual(std::string_view expected, std::string_view actual, const std::filesystem::path& log)
{
  if (expected == actual) {
    return;
  }
  const auto common = std::mismatch(expected.begin(), expected.end(), actual.begin(), actual.end());
  const auto offset = static_cast<std::size_t>(std::distance(expected.begin(), common.first));
  ADD_FAILURE() << "Si2 normalized output differs from OpenROAD golden at byte " << offset << "; expected bytes=" << expected.size()
                << ", actual bytes=" << actual.size() << "\nreader diagnostics:\n" << readText(log);
}

struct CompleteSyntaxCorpus
{
  std::filesystem::path input;
  std::filesystem::path golden;
};

CompleteSyntaxCorpus completeSyntaxCorpus(std::string_view domain)
{
  const auto directory = std::filesystem::path(ECCDB_FIXTURE_ROOT) / "openroad/si2-5.8";
  const auto name = "complete.5.8." + std::string{domain};
  return {.input = directory / "input" / name, .golden = directory / "golden" / (name + ".au")};
}

void expectKeySection(std::string_view section, const std::vector<std::string>& expected, const std::vector<std::string>& actual)
{
  ASSERT_EQ(expected.size(), actual.size()) << section;
  for (std::size_t index = 0; index < expected.size(); ++index) {
    if (expected[index] != actual[index]) {
      ADD_FAILURE() << section << " differs at sorted item " << index << "\nexpected: " << expected[index]
                    << "\n  actual: " << actual[index];
      return;
    }
  }
}

void expectSemanticSnapshot(const test::DesignSemanticSnapshot& expected, const test::DesignSemanticSnapshot& actual)
{
  EXPECT_EQ(expected.component_counts, actual.component_counts);
  EXPECT_EQ(expected.global, actual.global) << "global";
  expectKeySection("rows", expected.rows, actual.rows);
  expectKeySection("track_grids", expected.track_grids, actual.track_grids);
  expectKeySection("gcell_grids", expected.gcell_grids, actual.gcell_grids);
  expectKeySection("instances", expected.instances, actual.instances);
  expectKeySection("instance_pins", expected.instance_pins, actual.instance_pins);
  expectKeySection("io_pins", expected.io_pins, actual.io_pins);
  expectKeySection("vias", expected.vias, actual.vias);
  expectKeySection("non_default_rules", expected.non_default_rules, actual.non_default_rules);
  expectKeySection("nets", expected.nets, actual.nets);
  expectKeySection("regions", expected.regions, actual.regions);
  expectKeySection("groups", expected.groups, actual.groups);
  expectKeySection("blockages", expected.blockages, actual.blockages);
  expectKeySection("fills", expected.fills, actual.fills);
}

void expectAllNetRoutingSemantics(const DesignStore& expected, const DesignStore& actual, bool ignore_unrepresented_wire_mask = false)
{
  for (const auto expected_id : expected.netlistStorage().nets()) {
    if (test::detail::isEmptyRegularAliasOfSpecialNet(expected, expected_id)) {
      continue;
    }
    const auto& expected_net = expected.netlistStorage().net(expected_id);
    const bool special = expected.netlistStorage().isSpecialNet(expected_id);
    const auto actual_id
        = special ? actual.netlistStorage().findSpecialNet(expected_net.name) : actual.netlistStorage().findRegularNet(expected_net.name);
    ASSERT_TRUE(actual_id) << (special ? "special:" : "regular:") << expected_net.name;

    const auto net_name = std::string(special ? "special:" : "regular:") + expected_net.name;
    const auto expected_wires = test::detail::wirePrimitiveKeys(expected, expected_id, ignore_unrepresented_wire_mask);
    const auto actual_wires = test::detail::wirePrimitiveKeys(actual, actual_id, ignore_unrepresented_wire_mask);
    if (expected_wires != actual_wires) {
      expectKeySection("wire primitives for " + net_name, expected_wires, actual_wires);
      return;
    }

    const auto expected_geometry = test::detail::netGeometryKeys(expected, expected_id);
    const auto actual_geometry = test::detail::netGeometryKeys(actual, actual_id);
    if (expected_geometry != actual_geometry) {
      expectKeySection("standalone geometry for " + net_name, expected_geometry, actual_geometry);
      return;
    }
  }
}

std::string netKey(const DesignStore& design, DesignNetId id)
{
  if (!id) {
    return {};
  }
  const auto& storage = design.netlistStorage();
  return std::string(storage.isSpecialNet(id) ? "special:" : "regular:") + storage.net(id).name;
}

std::vector<std::string> viaGeometryKeys(const DesignStore& design, const DesignVia& via)
{
  std::vector<std::string> result;
  for (const auto& rectangle : via.rectangles) {
    const auto& layer = design.techRegistry().registry().get<const TechLayerInfo>(rectangle.layer.entity());
    std::ostringstream key;
    key << "rect|" << layer.name << '|' << rectangle.mask << '|' << rectangle.rectangle.ll_x << ',' << rectangle.rectangle.ll_y << ','
        << rectangle.rectangle.ur_x << ',' << rectangle.rectangle.ur_y;
    result.push_back(key.str());
  }
  for (const auto& polygon : via.polygons) {
    const auto& layer = design.techRegistry().registry().get<const TechLayerInfo>(polygon.layer.entity());
    std::ostringstream key;
    key << "polygon|" << layer.name << '|' << polygon.mask;
    for (const auto point : polygon.points) {
      key << '|' << point.x << ',' << point.y;
    }
    result.push_back(key.str());
  }
  std::sort(result.begin(), result.end());
  return result;
}

std::string layerName(const DesignStore& design, TechRoutingLayerId layer)
{
  return design.techRegistry().registry().get<const TechLayerInfo>(layer.entity()).name;
}

std::string viaName(const DesignStore& design, const DesignWireVia& via)
{
  if (via.tech_via) {
    return design.techRegistry().registry().get<const TechViaMaster>(via.tech_via.entity()).name;
  }
  return design.routingStorage().via(via.design_via).name;
}

std::string pinViaName(const DesignStore& design, const DesignPinVia& via)
{
  if (via.tech_via) {
    return design.techRegistry().registry().get<const TechViaMaster>(via.tech_via.entity()).name;
  }
  return design.routingStorage().via(via.design_via).name;
}

std::vector<std::string> pinPortKeys(const DesignStore& design, const DesignBlockTerm& pin)
{
  std::vector<std::string> result;
  result.reserve(pin.pins.size());
  for (const auto id : pin.pins) {
    const auto& port = design.netlistStorage().blockPin(id);
    std::vector<std::string> primitives;
    for (const auto& rectangle : port.rectangles) {
      const auto& layer = design.techRegistry().registry().get<const TechLayerInfo>(rectangle.layer.entity());
      std::ostringstream key;
      key << "rect|" << layer.name << '|' << rectangle.rectangle.ll_x << ',' << rectangle.rectangle.ll_y << ',' << rectangle.rectangle.ur_x
          << ',' << rectangle.rectangle.ur_y << '|' << rectangle.flags << '|' << rectangle.mask << '|' << rectangle.spacing << '|'
          << rectangle.design_rule_width;
      primitives.push_back(key.str());
    }
    for (const auto& polygon : port.polygons) {
      const auto& layer = design.techRegistry().registry().get<const TechLayerInfo>(polygon.layer.entity());
      std::ostringstream key;
      key << "polygon|" << layer.name << '|' << polygon.flags << '|' << polygon.mask << '|' << polygon.spacing << '|'
          << polygon.design_rule_width;
      for (const auto point : polygon.points) {
        key << '|' << point.x << ',' << point.y;
      }
      primitives.push_back(key.str());
    }
    for (const auto& via : port.vias) {
      std::ostringstream key;
      key << "via|" << pinViaName(design, via) << '|' << via.origin.x << ',' << via.origin.y << '|' << via.flags << '|' << via.top_mask
          << ',' << via.cut_mask << ',' << via.bottom_mask;
      primitives.push_back(key.str());
    }
    std::sort(primitives.begin(), primitives.end());
    std::ostringstream port_key;
    const bool has_placement = (port.flags & DesignBlockPinFlag::kHasPlacement) != 0u;
    port_key << "placement|" << has_placement << '|' << static_cast<unsigned>(port.placement_status) << '|' << port.origin.x << ','
             << port.origin.y << '|' << static_cast<unsigned>(port.orientation);
    for (const auto& primitive : primitives) {
      port_key << "||" << primitive;
    }
    result.push_back(port_key.str());
  }
  std::sort(result.begin(), result.end());
  return result;
}

std::vector<std::string> wirePrimitives(const DesignStore& design, DesignNetId net)
{
  return test::detail::wirePrimitiveKeys(design, net);
}

std::vector<std::string> netGeometryPrimitives(const DesignStore& design, DesignNetId net)
{
  std::vector<std::string> result;
  for (const auto& record : design.routingStorage().netShapes(net)) {
    if (const auto* rectangle = std::get_if<DesignNetRectangle>(&record.shape)) {
      std::ostringstream key;
      key << "rect|" << static_cast<unsigned>(rectangle->route_status) << '|' << rectangle->shield_net << '|'
          << layerName(design, rectangle->layer) << '|' << rectangle->flags << '|' << rectangle->mask << '|'
          << rectangle->shape << '|' << rectangle->rectangle.ll_x << ',' << rectangle->rectangle.ll_y << ','
          << rectangle->rectangle.ur_x << ',' << rectangle->rectangle.ur_y;
      result.push_back(key.str());
    } else if (const auto* polygon = std::get_if<DesignNetPolygon>(&record.shape)) {
      std::ostringstream key;
      key << "polygon|" << static_cast<unsigned>(polygon->route_status) << '|' << polygon->shield_net << '|'
          << layerName(design, polygon->layer) << '|' << polygon->flags << '|' << polygon->mask << '|'
          << polygon->shape;
      for (const auto point : polygon->points) {
        key << '|' << point.x << ',' << point.y;
      }
      result.push_back(key.str());
    } else if (const auto* via = std::get_if<DesignNetVia>(&record.shape)) {
      const auto name = via->tech_via ? design.techRegistry().registry().get<const TechViaMaster>(via->tech_via.entity()).name
                                         : design.routingStorage().via(via->design_via).name;
      for (const auto origin : via->origins) {
      std::ostringstream key;
        key << "via|" << static_cast<unsigned>(via->route_status) << '|' << via->shield_net << '|' << name << '|'
            << static_cast<unsigned>(via->orientation) << '|' << via->flags << '|' << via->top_mask << ','
            << via->cut_mask << ',' << via->bottom_mask << '|' << via->shape << '|' << origin.x << ',' << origin.y;
        result.push_back(key.str());
      }
    }
  }
  std::sort(result.begin(), result.end());
  return result;
}

std::vector<std::string> netOptionKeys(const DesignStore& design, DesignNetId net)
{
  const auto* options = design.netlistStorage().netOptions(net);
  if (options == nullptr) {
    return {};
  }
  std::vector<std::string> result;
  std::ostringstream values;
  values << options->flags << '|' << options->original << '|' << static_cast<unsigned>(options->pattern) << '|'
         << options->estimated_capacitance << '|' << options->frequency << '|' << options->xtalk << '|' << options->style << '|'
         << options->voltage;
  result.push_back(values.str());
  for (const auto& spacing : options->spacing_rules) {
    std::ostringstream key;
    key << "spacing|" << layerName(design, spacing.layer) << '|' << spacing.spacing << '|' << spacing.flags << '|' << spacing.range_left
        << '|' << spacing.range_right;
    result.push_back(key.str());
  }
  std::sort(result.begin(), result.end());
  return result;
}

void expectNet(const DesignStore& expected, const DesignStore& actual, std::string_view name, bool special)
{
  const auto expected_id = special ? expected.netlistStorage().findSpecialNet(name) : expected.netlistStorage().findRegularNet(name);
  const auto actual_id = special ? actual.netlistStorage().findSpecialNet(name) : actual.netlistStorage().findRegularNet(name);
  ASSERT_TRUE(expected_id) << name;
  ASSERT_TRUE(actual_id) << name;

  const auto& lhs = expected.netlistStorage().net(expected_id);
  const auto& rhs = actual.netlistStorage().net(actual_id);
  EXPECT_EQ(lhs.name, rhs.name);
  EXPECT_EQ(lhs.use, rhs.use);
  EXPECT_EQ(lhs.source, rhs.source);
  EXPECT_EQ(lhs.flags, rhs.flags);
  EXPECT_EQ(lhs.weight, rhs.weight);

  auto pin_keys = [](const DesignStore& design, DesignNetId net) {
    std::vector<std::string> keys;
    for (const auto pin_id : design.netlistStorage().resolvedInstanceTerms(net)) {
      const auto& pin = design.netlistStorage().instanceTerm(pin_id);
      const auto& instance = design.netlistStorage().instance(pin.instance);
      const auto& term = design.libraryRegistry().registry().get<const LibraryMasterTerm>(pin.master_term.entity());
      keys.push_back(instance.name + '/' + term.name);
    }
    for (const auto pin_id : design.netlistStorage().blockTerms(net)) {
      keys.push_back("PIN/" + design.netlistStorage().blockTerm(pin_id).name);
    }
    std::sort(keys.begin(), keys.end());
    return keys;
  };
  EXPECT_EQ(pin_keys(expected, expected_id), pin_keys(actual, actual_id));
  EXPECT_EQ(netOptionKeys(expected, expected_id), netOptionKeys(actual, actual_id));

  const auto expected_wires = expected.routingStorage().wires(expected_id);
  const auto actual_wires = actual.routingStorage().wires(actual_id);
  ASSERT_EQ(expected_wires.size(), actual_wires.size());
  EXPECT_EQ(wirePrimitives(expected, expected_id), wirePrimitives(actual, actual_id));
  EXPECT_EQ(netGeometryPrimitives(expected, expected_id), netGeometryPrimitives(actual, actual_id));
}

void expectEquivalent(const DesignStore& expected, const DesignStore& actual)
{
  EXPECT_EQ(expected.globalStorage().info().name, actual.globalStorage().info().name);
  EXPECT_EQ(expected.globalStorage().info().database_units_per_micron, actual.globalStorage().info().database_units_per_micron);
  const auto expected_die_boundary = expected.globalStorage().dieBoundary();
  const auto actual_die_boundary = actual.globalStorage().dieBoundary();
  EXPECT_EQ((std::vector<Point>{expected_die_boundary.begin(), expected_die_boundary.end()}),
            (std::vector<Point>{actual_die_boundary.begin(), actual_die_boundary.end()}));

  ASSERT_EQ(expected.floorplanStorage().rowCount(), 1u);
  ASSERT_EQ(actual.floorplanStorage().rowCount(), 1u);
  const auto expected_row_id = expected.floorplanStorage().findRow("ROW0");
  const auto actual_row_id = actual.floorplanStorage().findRow("ROW0");
  ASSERT_TRUE(expected_row_id);
  ASSERT_TRUE(actual_row_id);
  const auto& expected_row = expected.floorplanStorage().row(expected_row_id);
  const auto& actual_row = actual.floorplanStorage().row(actual_row_id);
  EXPECT_EQ(expected_row.site, actual_row.site);
  EXPECT_EQ(expected_row.origin, actual_row.origin);
  EXPECT_EQ(expected_row.orientation, actual_row.orientation);
  EXPECT_EQ(expected_row.repeat_count_x, actual_row.repeat_count_x);
  EXPECT_EQ(expected_row.repeat_count_y, actual_row.repeat_count_y);
  EXPECT_EQ(expected_row.step_x, actual_row.step_x);
  EXPECT_EQ(expected_row.step_y, actual_row.step_y);

  ASSERT_EQ(expected.floorplanStorage().trackGridCount(), actual.floorplanStorage().trackGridCount());
  ASSERT_EQ(expected.floorplanStorage().trackGridCount(), 1u);
  const auto& expected_track = expected.floorplanStorage().trackGrid(expected.floorplanStorage().trackGrids().front());
  const auto& actual_track = actual.floorplanStorage().trackGrid(actual.floorplanStorage().trackGrids().front());
  EXPECT_EQ(expected_track.axis, actual_track.axis);
  EXPECT_EQ(expected_track.start, actual_track.start);
  EXPECT_EQ(expected_track.track_count, actual_track.track_count);
  EXPECT_EQ(expected_track.step, actual_track.step);
  EXPECT_EQ(expected_track.layers, actual_track.layers);

  ASSERT_EQ(expected.floorplanStorage().gcellGridCount(), actual.floorplanStorage().gcellGridCount());
  ASSERT_EQ(expected.floorplanStorage().gcellGridCount(), 1u);
  const auto& expected_gcell = expected.floorplanStorage().gcellGrid(expected.floorplanStorage().gcellGrids().front());
  const auto& actual_gcell = actual.floorplanStorage().gcellGrid(actual.floorplanStorage().gcellGrids().front());
  EXPECT_EQ(expected_gcell.axis, actual_gcell.axis);
  EXPECT_EQ(expected_gcell.start, actual_gcell.start);
  EXPECT_EQ(expected_gcell.line_count, actual_gcell.line_count);
  EXPECT_EQ(expected_gcell.step, actual_gcell.step);

  ASSERT_EQ(expected.netlistStorage().instanceCount(), actual.netlistStorage().instanceCount());
  for (const std::string_view name : {"u1", "u2"}) {
    const auto expected_id = expected.netlistStorage().findInstance(name);
    const auto actual_id = actual.netlistStorage().findInstance(name);
    ASSERT_TRUE(expected_id) << name;
    ASSERT_TRUE(actual_id) << name;
    const auto& lhs = expected.netlistStorage().instance(expected_id);
    const auto& rhs = actual.netlistStorage().instance(actual_id);
    EXPECT_EQ(lhs.master, rhs.master);
    EXPECT_EQ(lhs.origin, rhs.origin);
    EXPECT_EQ(lhs.orientation, rhs.orientation);
    EXPECT_EQ(lhs.placement_status, rhs.placement_status);
    EXPECT_EQ(lhs.source, rhs.source);
    EXPECT_EQ(lhs.flags, rhs.flags);
    EXPECT_EQ(lhs.weight, rhs.weight);
  }

  ASSERT_EQ(expected.netlistStorage().blockTermCount(), actual.netlistStorage().blockTermCount());
  const auto expected_pin_id = expected.netlistStorage().findBlockTerm("IN");
  const auto actual_pin_id = actual.netlistStorage().findBlockTerm("IN");
  ASSERT_TRUE(expected_pin_id);
  ASSERT_TRUE(actual_pin_id);
  const auto& expected_pin = expected.netlistStorage().blockTerm(expected_pin_id);
  const auto& actual_pin = actual.netlistStorage().blockTerm(actual_pin_id);
  EXPECT_EQ(netKey(expected, expected_pin.net), netKey(actual, actual_pin.net));
  EXPECT_EQ(expected_pin.direction, actual_pin.direction);
  EXPECT_EQ(expected_pin.use, actual_pin.use);
  EXPECT_EQ(pinPortKeys(expected, expected_pin), pinPortKeys(actual, actual_pin));

  EXPECT_EQ(expected.netlistStorage().netCount(), actual.netlistStorage().netCount());
  expectNet(expected, actual, "n1", false);
  expectNet(expected, actual, "VDD", true);

  ASSERT_EQ(expected.routingStorage().viaCount(), actual.routingStorage().viaCount());
  const auto expected_via_id = expected.routingStorage().findVia("LOCAL12");
  const auto actual_via_id = actual.routingStorage().findVia("LOCAL12");
  ASSERT_TRUE(expected_via_id);
  ASSERT_TRUE(actual_via_id);
  EXPECT_EQ(viaGeometryKeys(expected, expected.routingStorage().via(expected_via_id)),
            viaGeometryKeys(actual, actual.routingStorage().via(actual_via_id)));

  ASSERT_EQ(expected.constraintStorage().regionCount(), actual.constraintStorage().regionCount());
  const auto expected_region_id = expected.constraintStorage().findRegion("FENCE");
  const auto actual_region_id = actual.constraintStorage().findRegion("FENCE");
  ASSERT_TRUE(expected_region_id);
  ASSERT_TRUE(actual_region_id);
  EXPECT_EQ(expected.constraintStorage().region(expected_region_id).type, actual.constraintStorage().region(actual_region_id).type);
  EXPECT_EQ(expected.constraintStorage().region(expected_region_id).rectangles,
            actual.constraintStorage().region(actual_region_id).rectangles);

  ASSERT_EQ(expected.constraintStorage().groupCount(), actual.constraintStorage().groupCount());
  const auto expected_group_id = expected.constraintStorage().findGroup("logic");
  const auto actual_group_id = actual.constraintStorage().findGroup("logic");
  ASSERT_TRUE(expected_group_id);
  ASSERT_TRUE(actual_group_id);
  const auto& expected_group = expected.constraintStorage().group(expected_group_id);
  const auto& actual_group = actual.constraintStorage().group(actual_group_id);
  EXPECT_EQ(expected_group.flags, actual_group.flags);
  ASSERT_EQ(expected_group.instances.size(), actual_group.instances.size());
  EXPECT_EQ(expected.netlistStorage().instance(expected_group.instances.front()).name,
            actual.netlistStorage().instance(actual_group.instances.front()).name);

  ASSERT_EQ(expected.constraintStorage().blockageCount(), actual.constraintStorage().blockageCount());
  ASSERT_EQ(expected.constraintStorage().blockageCount(), 1u);
  const auto& expected_blockage = expected.constraintStorage().blockage(expected.constraintStorage().blockages().front());
  const auto& actual_blockage = actual.constraintStorage().blockage(actual.constraintStorage().blockages().front());
  EXPECT_EQ(expected_blockage.kind, actual_blockage.kind);
  EXPECT_EQ(expected_blockage.flags, actual_blockage.flags);
  EXPECT_EQ(expected_blockage.layer, actual_blockage.layer);
  EXPECT_EQ(expected_blockage.spacing, actual_blockage.spacing);
  EXPECT_EQ(expected_blockage.design_rule_width, actual_blockage.design_rule_width);
  EXPECT_EQ(expected_blockage.mask, actual_blockage.mask);
  EXPECT_EQ(expected_blockage.geometry.rects, actual_blockage.geometry.rects);
  EXPECT_EQ(expected_blockage.geometry.polygons, actual_blockage.geometry.polygons);
}

const auto kRoutedPair = std::filesystem::path(ECCDB_FIXTURE_ROOT) / "synthetic/routed-pair";
const auto kPairLef = kRoutedPair / "input/design.lef";
const auto kPairDef = kRoutedPair / "input/design.def";

TEST(OpenDbGoldenTest, RoutedPairMatchesFrozenSemantics)
{
  TechStore technology;
  ASSERT_NO_THROW(LefTechImporter(technology).import(kPairLef));
  LibraryStore library(technology.techRegistry());
  ASSERT_NO_THROW(LefLibraryImporter(technology, library).import(kPairLef));
  DesignStore source(technology.techRegistry(), library.libraryRegistry());
  DesignStore golden(technology.techRegistry(), library.libraryRegistry());
  ASSERT_NO_THROW(DefDesignImporter(source).import(kPairDef));
  ASSERT_NO_THROW(DefDesignImporter(golden).import(kRoutedPair / "golden/opendb.def"));
  expectEquivalent(golden, source);
  expectSemanticSnapshot(test::makeDesignSemanticSnapshot(golden), test::makeDesignSemanticSnapshot(source));
  test::expectStructuredNetSemantics(golden, source);
}

TEST(StructuredDesignSemanticDifferTest, DetectsRoutedWireCoordinateChange)
{
  TemporaryWorkspace workspace;

  std::string actual_text{readText(kPairDef)};
  const std::string original_endpoint = "LOCAL12 N ( 800 200 )";
  const std::string changed_endpoint = "LOCAL12 N ( 801 200 )";
  const auto endpoint = actual_text.find(original_endpoint);
  ASSERT_NE(endpoint, std::string::npos);
  actual_text.replace(endpoint, original_endpoint.size(), changed_endpoint);
  const auto actual_def = workspace.write("actual.def", actual_text);

  TechStore technology;
  ASSERT_NO_THROW(LefTechImporter(technology).import(kPairLef));
  LibraryStore library(technology.techRegistry());
  ASSERT_NO_THROW(LefLibraryImporter(technology, library).import(kPairLef));

  DesignStore expected(technology.techRegistry(), library.libraryRegistry());
  DesignStore actual(technology.techRegistry(), library.libraryRegistry());
  ASSERT_NO_THROW(DefDesignImporter(expected).import(kPairDef));
  ASSERT_NO_THROW(DefDesignImporter(actual).import(actual_def));

  const auto expected_id = expected.netlistStorage().findRegularNet("n1");
  const auto actual_id = actual.netlistStorage().findRegularNet("n1");
  ASSERT_TRUE(expected_id);
  ASSERT_TRUE(actual_id);

  const auto mismatch = test::compareNetPairs(expected, actual, {{.expected = expected_id, .actual = actual_id, .name = "n1"}});
  ASSERT_TRUE(mismatch.has_value());
  EXPECT_EQ(mismatch->name, "n1");
  EXPECT_NE(mismatch->section.find("wire.segments"), std::string::npos);
}

TEST(StructuredDesignSemanticDifferTest, ExplicitAndWildcardPgConnectionsCompareEqual)
{
  TemporaryWorkspace workspace;
  std::string wildcard_text{readText(kPairDef)};
  constexpr std::string_view explicit_pins = "( u1 Y )\n  ( u2 Y )";
  const auto endpoint = wildcard_text.find(explicit_pins);
  ASSERT_NE(endpoint, std::string::npos);
  wildcard_text.replace(endpoint, explicit_pins.size(), "( * Y )");
  const auto wildcard_def = workspace.write("wildcard.def", wildcard_text);

  TechStore technology;
  ASSERT_NO_THROW(LefTechImporter(technology).import(kPairLef));
  LibraryStore library(technology.techRegistry());
  ASSERT_NO_THROW(LefLibraryImporter(technology, library).import(kPairLef));
  DesignStore expected(technology.techRegistry(), library.libraryRegistry());
  DesignStore actual(technology.techRegistry(), library.libraryRegistry());
  ASSERT_NO_THROW(DefDesignImporter(expected).import(kPairDef));
  ASSERT_NO_THROW(DefDesignImporter(actual).import(wildcard_def));
  EXPECT_EQ(test::makeDesignSemanticSnapshot(expected), test::makeDesignSemanticSnapshot(actual));
  test::expectStructuredNetSemantics(expected, actual);
}

// OpenROAD's Si2 "complete" files are grammar corpora, not a consistent
// library/design pair: they intentionally contain dangling names, invalid
// table dimensions, and section-count mismatches. Compare the raw parser
// normalization with OpenROAD's golden output before any DB validation.
TEST(OpenRoadCompleteSyntaxDifferentialTest, Lef58MatchesOpenRoadGolden)
{
  const auto corpus = completeSyntaxCorpus("lef");
  ASSERT_TRUE(std::filesystem::is_regular_file(corpus.input)) << corpus.input;
  ASSERT_TRUE(std::filesystem::is_regular_file(corpus.golden)) << corpus.golden;

  const auto source = readText(corpus.input);
  EXPECT_EQ(source.size(), 51774u);
  EXPECT_EQ(lineCount(source), 1962u);
  EXPECT_EQ(linePrefixCount(source, "LAYER "), 25u);
  EXPECT_EQ(linePrefixCount(source, "MACRO "), 14u);
  EXPECT_EQ(linePrefixCount(source, "VIA "), 10u);
  EXPECT_EQ(linePrefixCount(source, "VIARULE "), 11u);
  EXPECT_EQ(linePrefixCount(source, "NONDEFAULTRULE "), 7u);
  EXPECT_EQ(linePrefixCount(source, "SITE "), 10u);
  EXPECT_EQ(linePrefixCount(source, "ARRAY "), 1u);
  EXPECT_EQ(linePrefixCount(source, "BEGINEXT "), 1u);

  TemporaryWorkspace workspace;
  const auto output = workspace.path("complete-lef.actual.au");
  const auto log = workspace.path("complete-lef.reader.log");
  const auto exit_code = runSi2Reader(SI2_LEFRW_EXECUTABLE, {"-65nm", "-lef58", corpus.input.string()}, output, log);
  ASSERT_EQ(exit_code, 0) << readText(log);
  expectByteEqual(readText(corpus.golden), readText(output), log);
}

TEST(OpenRoadCompleteSyntaxDifferentialTest, Def58MatchesOpenRoadGolden)
{
  const auto corpus = completeSyntaxCorpus("def");
  ASSERT_TRUE(std::filesystem::is_regular_file(corpus.input)) << corpus.input;
  ASSERT_TRUE(std::filesystem::is_regular_file(corpus.golden)) << corpus.golden;

  const auto source = readText(corpus.input);
  EXPECT_EQ(source.size(), 34796u);
  EXPECT_EQ(lineCount(source), 1007u);
  for (const auto section : {"COMPONENTS ", "PINS ", "PINPROPERTIES ", "NETS ", "SPECIALNETS ", "VIAS ", "REGIONS ",
                             "GROUPS ", "BLOCKAGES ", "SLOTS ", "FILLS ", "SCANCHAINS ", "STYLES ", "NONDEFAULTRULES "}) {
    EXPECT_EQ(linePrefixCount(source, section), 1u) << section;
  }

  TemporaryWorkspace workspace;
  const auto output = workspace.path("complete-def.actual.au");
  const auto log = workspace.path("complete-def.reader.log");
  const auto exit_code = runSi2Reader(SI2_DEFRW_EXECUTABLE, {corpus.input.string()}, output, log);
  ASSERT_EQ(exit_code, 0) << readText(log);
  expectByteEqual(readText(corpus.golden), readText(output), log);
}

TEST(OpenDbDesignDifferentialTest, OpenDbNormalizationPreservesRepresentedDesignSemantics)
{
  if (!hasOpenDbRuntime()) {
    GTEST_SKIP() << "configure the OpenDB Python module or set OPENDB_TCL";
  }

  TemporaryWorkspace workspace;
  const auto open_db_def = workspace.path("opendb.def");
  const auto open_db_log = workspace.path("opendb.log");

  TechStore technology;
  ASSERT_NO_THROW(LefTechImporter(technology).import(kPairLef));
  LibraryStore library(technology.techRegistry());
  ASSERT_NO_THROW(LefLibraryImporter(technology, library).import(kPairLef));

  DesignStore reference(technology.techRegistry(), library.libraryRegistry());
  DefDesignImporter reference_importer(reference);
  ASSERT_NO_THROW(reference_importer.import(kPairDef));
  EXPECT_TRUE(reference_importer.diagnostics().empty());

  const auto exit_code = normalizeWithOpenDb({kPairLef}, kPairDef, open_db_def, open_db_log);
  ASSERT_EQ(exit_code, 0) << readText(open_db_log);
  ASSERT_TRUE(std::filesystem::is_regular_file(open_db_def)) << readText(open_db_log);

  DesignStore normalized(technology.techRegistry(), library.libraryRegistry());
  DefDesignImporter normalized_importer(normalized);
  ASSERT_NO_THROW(normalized_importer.import(open_db_def)) << readText(open_db_log) << '\n' << readText(open_db_def);

  expectEquivalent(reference, normalized);

  const auto canonical = workspace.path("canonical.def");
  DefDesignExporter(normalized).write(canonical);
  DesignStore fixed_point(technology.techRegistry(), library.libraryRegistry());
  ASSERT_NO_THROW(DefDesignImporter(fixed_point).import(canonical));
  expectEquivalent(normalized, fixed_point);
  expectSemanticSnapshot(test::makeDesignSemanticSnapshot(normalized), test::makeDesignSemanticSnapshot(fixed_point));

  const auto canonical_open_db_def = workspace.path("canonical-opendb.def");
  const auto canonical_open_db_log = workspace.path("canonical-opendb.log");
  const auto canonical_exit_code = normalizeWithOpenDb({kPairLef}, canonical, canonical_open_db_def, canonical_open_db_log);
  ASSERT_EQ(canonical_exit_code, 0) << readText(canonical_open_db_log);
  ASSERT_TRUE(std::filesystem::is_regular_file(canonical_open_db_def)) << readText(canonical_open_db_log);

  DesignStore open_db_fixed_point(technology.techRegistry(), library.libraryRegistry());
  DefDesignImporter open_db_fixed_point_importer(open_db_fixed_point);
  ASSERT_NO_THROW(open_db_fixed_point_importer.import(canonical_open_db_def))
      << readText(canonical_open_db_log) << '\n'
      << readText(canonical_open_db_def);
  EXPECT_TRUE(open_db_fixed_point_importer.diagnostics().empty());
  expectEquivalent(normalized, open_db_fixed_point);
  expectSemanticSnapshot(test::makeDesignSemanticSnapshot(normalized), test::makeDesignSemanticSnapshot(open_db_fixed_point));
}

enum class OpenDbCorpusRoot
{
  kBundled,
  kOpenRoad,
  kIspd18,
  kIspd19
};

struct OpenDbCorpusCase
{
  struct Counts
  {
    std::size_t instances;
    std::size_t terminals;
    std::size_t blockages;
  };

  std::string name;
  std::filesystem::path lef;
  std::filesystem::path def;
  std::size_t minimum_wire_count = 0;
  std::size_t minimum_path_count = 0;
  std::size_t minimum_path_via_count = 0;
  std::size_t minimum_virtual_point_count = 0;
  bool large = false;
  OpenDbCorpusRoot root = OpenDbCorpusRoot::kOpenRoad;
  std::filesystem::path additional_lef;
  bool ignore_unrepresented_wire_mask = false;
  bool repair_zero_diearea = false;
  bool default_unspecified_pin_use_to_signal = false;
  std::optional<Counts> expected_counts;
};

struct RoutingCoverage
{
  std::size_t wire_count = 0;
  std::size_t path_count = 0;
  std::size_t point_count = 0;
  std::size_t path_via_count = 0;
  std::size_t path_rectangle_count = 0;
  std::size_t virtual_point_count = 0;
  std::size_t geometry_primitive_count = 0;

  bool operator==(const RoutingCoverage&) const = default;
};

RoutingCoverage routingCoverage(const DesignStore& design)
{
  RoutingCoverage result;
  for (const auto net : design.netlistStorage().nets()) {
    for (const auto wire_id : design.routingStorage().wires(net)) {
      ++result.wire_count;
      design.routingStorage().forEachShape(
          wire_id, [&](DesignRouteShapeId, const DesignRouteShape& shape, const DesignRouteShapeAttributes*) {
            ++result.path_count;
            std::visit(
                [&](const auto& geometry) {
                  using Geometry = std::remove_cvref_t<decltype(geometry)>;
                  if constexpr (std::is_same_v<Geometry, DesignRouteSegment>) {
                    result.point_count += 2u;
                    result.virtual_point_count +=
                        ((geometry.begin.flags & DesignWirePointFlag::kVirtual) != 0u)
                        + ((geometry.end.flags & DesignWirePointFlag::kVirtual) != 0u);
                  } else if constexpr (std::is_same_v<Geometry, DesignRouteVia>) {
                    ++result.point_count;
                    ++result.path_via_count;
                    result.virtual_point_count += (geometry.origin.flags & DesignWirePointFlag::kVirtual) != 0u;
                  } else if constexpr (std::is_same_v<Geometry, DesignRoutePatch>) {
                    ++result.point_count;
                    ++result.path_rectangle_count;
                    result.virtual_point_count += (geometry.anchor.flags & DesignWirePointFlag::kVirtual) != 0u;
                  } else {
                    ++result.point_count;
                    result.virtual_point_count += (geometry.point.flags & DesignWirePointFlag::kVirtual) != 0u;
                  }
                },
                shape.geometry);
          });
    }
    result.geometry_primitive_count += design.routingStorage().netShapes(net).size();
  }
  return result;
}

void expectRoutingCoverage(const OpenDbCorpusCase& test_case, const DesignStore& source, const DesignStore& normalized)
{
  const auto expected = routingCoverage(source);
  const auto actual = routingCoverage(normalized);
  EXPECT_GE(expected.wire_count, test_case.minimum_wire_count) << test_case.name;
  EXPECT_GE(expected.path_count, test_case.minimum_path_count) << test_case.name;
  EXPECT_GE(expected.path_via_count, test_case.minimum_path_via_count) << test_case.name;
  EXPECT_GE(expected.virtual_point_count, test_case.minimum_virtual_point_count) << test_case.name;
  EXPECT_EQ(expected.wire_count, actual.wire_count) << test_case.name;
  EXPECT_EQ(expected.path_count, actual.path_count) << test_case.name;
  EXPECT_EQ(expected.point_count, actual.point_count) << test_case.name;
  EXPECT_EQ(expected.path_via_count, actual.path_via_count) << test_case.name;
  EXPECT_EQ(expected.path_rectangle_count, actual.path_rectangle_count) << test_case.name;
  EXPECT_EQ(expected.virtual_point_count, actual.virtual_point_count) << test_case.name;
  EXPECT_EQ(expected.geometry_primitive_count, actual.geometry_primitive_count) << test_case.name;
  std::cout << "[OpenDB routing diff] " << test_case.name << ": wires=" << expected.wire_count << ", paths=" << expected.path_count
            << ", points=" << expected.point_count << ", vias=" << expected.path_via_count
            << ", path_rectangles=" << expected.path_rectangle_count << ", virtual_points=" << expected.virtual_point_count
            << ", geometry_primitives=" << expected.geometry_primitive_count << '\n';
}

void expectRepresentedSemantics(const OpenDbCorpusCase& test_case, const DesignStore& expected, const DesignStore& actual)
{
  expectRoutingCoverage(test_case, expected, actual);
  if (test_case.large) {
    expectSemanticSnapshot(test::makeDesignSemanticSnapshot(expected, false, test_case.default_unspecified_pin_use_to_signal),
                           test::makeDesignSemanticSnapshot(actual, false, test_case.default_unspecified_pin_use_to_signal));
    test::expectStructuredNetSemantics(expected, actual);
  } else {
    expectSemanticSnapshot(test::makeDesignSemanticSnapshot(expected, true, test_case.default_unspecified_pin_use_to_signal),
                           test::makeDesignSemanticSnapshot(actual, true, test_case.default_unspecified_pin_use_to_signal));
    expectAllNetRoutingSemantics(expected, actual, test_case.ignore_unrepresented_wire_mask);
  }
}

struct RoutedPrimitiveLocation
{
  std::string key;
  std::string location;
};

std::string routedShapeLocation(const DesignStore& design, const DesignRouteShape& shape, std::size_t wire_index,
                                std::size_t shape_index, std::string_view primitive)
{
  std::ostringstream result;
  result << primitive << " at wire[" << wire_index << "]/shape[" << shape_index << "] on " << layerName(design, shape.layer);
  return result.str();
}

std::vector<RoutedPrimitiveLocation> routedPrimitiveLocations(const DesignStore& design, DesignNetId net,
                                                              bool ignore_unrepresented_wire_mask)
{
  std::vector<RoutedPrimitiveLocation> result;
  const auto& routing = design.routingStorage();
  std::size_t wire_index = 0u;
  for (const auto wire_id : routing.wires(net)) {
    const auto& wire = routing.wire(wire_id);
    std::size_t shape_index = 0u;
    routing.forEachShape(
        wire_id, [&](DesignRouteShapeId, const DesignRouteShape& shape, const DesignRouteShapeAttributes* attributes) {
          test::detail::SemanticKey key;
          std::string_view primitive = "point";
          std::visit(
              [&](const auto& geometry) {
                using Geometry = std::remove_cvref_t<decltype(geometry)>;
                if constexpr (std::is_same_v<Geometry, DesignRouteSegment>) {
                  primitive = "segment";
                  auto first = geometry.begin;
                  auto second = geometry.end;
                  if (test::detail::pointLess(second.position, first.position)) std::swap(first, second);
                  key.text("segment");
                  test::detail::appendWireShapeSemantics(key, design, wire, shape, attributes, ignore_unrepresented_wire_mask);
                  key.point(first.position);
                  key.unsignedValue(first.flags);
                  key.signedValue(first.extension);
                  key.point(second.position);
                  key.unsignedValue(second.flags);
                  key.signedValue(second.extension);
                } else if constexpr (std::is_same_v<Geometry, DesignRouteVia>) {
                  primitive = "via";
                  key.text("via");
                  test::detail::appendWireSemantics(key, design, wire);
                  key.point(geometry.origin.position);
                  key.unsignedValue(geometry.origin.flags);
                  key.signedValue(geometry.origin.extension);
                  key.text(test::detail::viaName(design, geometry.via.tech_via, geometry.via.design_via));
                  key.unsignedValue(static_cast<uint8_t>(geometry.via.orientation));
                  key.unsignedValue(geometry.via.flags);
                  key.unsignedValue(geometry.via.top_mask);
                  key.unsignedValue(geometry.via.cut_mask);
                  key.unsignedValue(geometry.via.bottom_mask);
                  key.unsignedValue(geometry.via.rows);
                  key.unsignedValue(geometry.via.columns);
                  key.signedValue(geometry.via.step_x);
                  key.signedValue(geometry.via.step_y);
                } else if constexpr (std::is_same_v<Geometry, DesignRoutePatch>) {
                  primitive = "rectangle";
                  key.text("rectangle");
                  test::detail::appendWireShapeSemantics(key, design, wire, shape, attributes, ignore_unrepresented_wire_mask);
                  key.unsignedValue(geometry.anchor.flags);
                  key.signedValue(geometry.anchor.extension);
                  key.rectangle(geometry.rectangle);
                } else {
                  key.text("point");
                  test::detail::appendWireShapeSemantics(key, design, wire, shape, attributes, ignore_unrepresented_wire_mask);
                  key.point(geometry.point.position);
                  key.unsignedValue(geometry.point.flags);
                  key.signedValue(geometry.point.extension);
                }
              },
              shape.geometry);
          result.push_back({.key = key.str(),
                            .location = routedShapeLocation(design, shape, wire_index, shape_index++, primitive)});
        });
    ++wire_index;
  }
  std::sort(result.begin(), result.end(), [](const auto& lhs, const auto& rhs) {
    return lhs.key == rhs.key ? lhs.location < rhs.location : lhs.key < rhs.key;
  });
  return result;
}

void expectRoutedPrimitiveLocations(const DesignStore& expected, const DesignStore& actual,
                                    bool ignore_unrepresented_wire_mask)
{
  for (const auto expected_id : expected.netlistStorage().nets()) {
    if (test::detail::isEmptyRegularAliasOfSpecialNet(expected, expected_id)) {
      continue;
    }
    const auto& expected_net = expected.netlistStorage().net(expected_id);
    const bool special = expected.netlistStorage().isSpecialNet(expected_id);
    const auto actual_id
        = special ? actual.netlistStorage().findSpecialNet(expected_net.name) : actual.netlistStorage().findRegularNet(expected_net.name);
    if (!actual_id) {
      ADD_FAILURE() << "routed semantic mismatch at " << netKey(expected, expected_id) << ": net is missing from output";
      return;
    }

    const auto expected_locations = routedPrimitiveLocations(expected, expected_id, ignore_unrepresented_wire_mask);
    const auto actual_locations = routedPrimitiveLocations(actual, actual_id, ignore_unrepresented_wire_mask);
    std::size_t expected_index = 0u;
    std::size_t actual_index = 0u;
    while (expected_index < expected_locations.size() && actual_index < actual_locations.size()) {
      if (expected_locations[expected_index].key == actual_locations[actual_index].key) {
        ++expected_index;
        ++actual_index;
        continue;
      }
      if (expected_locations[expected_index].key < actual_locations[actual_index].key) {
        ADD_FAILURE() << "routed semantic mismatch at " << netKey(expected, expected_id) << ": missing expected "
                      << expected_locations[expected_index].location;
      } else {
        ADD_FAILURE() << "routed semantic mismatch at " << netKey(expected, expected_id) << ": unexpected output "
                      << actual_locations[actual_index].location;
      }
      return;
    }
    if (expected_index < expected_locations.size()) {
      ADD_FAILURE() << "routed semantic mismatch at " << netKey(expected, expected_id) << ": missing expected "
                    << expected_locations[expected_index].location;
      return;
    }
    if (actual_index < actual_locations.size()) {
      ADD_FAILURE() << "routed semantic mismatch at " << netKey(expected, expected_id) << ": unexpected output "
                    << actual_locations[actual_index].location;
      return;
    }
  }
}

TEST(OpenDbRoutedDefDifferentialTest, OptInRoutedDefMatchesOpenDbNormalizedRoundTrip)
{
  const char* routed_lef = std::getenv("ECCDB_ROUTED_LEF");
  const char* routed_def = std::getenv("ECCDB_ROUTED_DEF");
  const char* expected_def = std::getenv("ECCDB_ROUTED_EXPECTED_DEF");
  if (routed_lef == nullptr || routed_lef[0] == '\0' || routed_def == nullptr || routed_def[0] == '\0') {
    GTEST_SKIP() << "set ECCDB_ROUTED_LEF and ECCDB_ROUTED_DEF to run a routed DEF differential test";
  }
  if (!hasOpenDbRuntime()) {
    GTEST_SKIP() << "configure the OpenDB Python module or set OPENDB_TCL";
  }

  std::vector<std::filesystem::path> lefs{routed_lef};
  if (const char* extra_lefs = std::getenv("ECCDB_ROUTED_EXTRA_LEFS"); extra_lefs != nullptr && extra_lefs[0] != '\0') {
    std::string_view remaining{extra_lefs};
    while (!remaining.empty()) {
      const auto separator = remaining.find(':');
      const auto lef = remaining.substr(0u, separator);
      ASSERT_FALSE(lef.empty()) << "ECCDB_ROUTED_EXTRA_LEFS contains an empty path";
      lefs.emplace_back(std::string{lef});
      if (separator == std::string_view::npos) {
        break;
      }
      remaining.remove_prefix(separator + 1u);
    }
  }
  for (const auto& lef : lefs) {
    ASSERT_TRUE(std::filesystem::is_regular_file(lef)) << lef;
  }
  const auto input_def = std::filesystem::path{routed_def};
  ASSERT_TRUE(std::filesystem::is_regular_file(input_def)) << input_def;
  std::filesystem::path expected_input_def;
  if (expected_def != nullptr && expected_def[0] != '\0') {
    expected_input_def = expected_def;
    ASSERT_TRUE(std::filesystem::is_regular_file(expected_input_def)) << expected_input_def;
  }

  if (lefs.size() > 1u) {
    const auto python = openDbPythonExecutable();
    const auto module_directory = openDbPythonPath();
    if (python.empty() || !std::filesystem::is_regular_file(python) || !std::filesystem::is_regular_file(module_directory / "odb.py")
        || !std::filesystem::is_regular_file(module_directory / "_odb.so")) {
      GTEST_SKIP() << "ECCDB_ROUTED_EXTRA_LEFS requires the OpenDB Python module; the odbtcl fallback accepts one LEF";
    }
  }

  TemporaryWorkspace workspace;
  TechStore technology;
  ASSERT_NO_THROW(LefTechImporter(technology).import(lefs));
  LibraryStore library(technology.techRegistry());
  ASSERT_NO_THROW(LefLibraryImporter(technology, library).import(lefs));

  DesignStore source(technology.techRegistry(), library.libraryRegistry());
  DefDesignImporter source_importer(source);
  ASSERT_NO_THROW(source_importer.import(input_def)) << input_def;
  const auto source_coverage = routingCoverage(source);
  ASSERT_GT(source_coverage.wire_count, 0u) << input_def;
  ASSERT_GT(source_coverage.path_count, 0u) << input_def;
  ASSERT_GT(source_coverage.path_via_count, 0u) << input_def;

  const OpenDbCorpusCase routed_case{.name = "dynamic_routed_def",
                                     .minimum_wire_count = 1u,
                                     .minimum_path_count = 1u,
                                     .minimum_path_via_count = 1u};
  const auto source_open_db_def = workspace.path("source-opendb.def");
  const auto source_open_db_log = workspace.path("source-opendb.log");
  const auto source_exit_code = normalizeWithOpenDb(lefs, input_def, source_open_db_def, source_open_db_log);
  ASSERT_EQ(source_exit_code, 0) << readText(source_open_db_log);
  ASSERT_TRUE(std::filesystem::is_regular_file(source_open_db_def)) << readText(source_open_db_log);

  DesignStore source_open_db_normalized(technology.techRegistry(), library.libraryRegistry());
  DefDesignImporter source_open_db_importer(source_open_db_normalized);
  ASSERT_NO_THROW(source_open_db_importer.import(source_open_db_def)) << readText(source_open_db_log) << '\n' << readText(source_open_db_def);
  EXPECT_TRUE(source_open_db_importer.diagnostics().empty());
  {
    SCOPED_TRACE("OpenDB normalization of ECCDB_ROUTED_DEF");
    expectRoutingCoverage(routed_case, source, source_open_db_normalized);
  }

  const auto exported_def = workspace.path("eccdb-export.def");
  ASSERT_NO_THROW(DefDesignExporter(source).write(exported_def));
  const auto exported_open_db_def = workspace.path("eccdb-export-opendb.def");
  const auto exported_open_db_log = workspace.path("eccdb-export-opendb.log");
  const auto exported_exit_code = normalizeWithOpenDb(lefs, exported_def, exported_open_db_def, exported_open_db_log);
  ASSERT_EQ(exported_exit_code, 0) << readText(exported_open_db_log);
  ASSERT_TRUE(std::filesystem::is_regular_file(exported_open_db_def)) << readText(exported_open_db_log);

  DesignStore exported_open_db_normalized(technology.techRegistry(), library.libraryRegistry());
  DefDesignImporter exported_open_db_importer(exported_open_db_normalized);
  ASSERT_NO_THROW(exported_open_db_importer.import(exported_open_db_def))
      << readText(exported_open_db_log) << '\n'
      << readText(exported_open_db_def);
  EXPECT_TRUE(exported_open_db_importer.diagnostics().empty());
  if (expected_input_def.empty()) {
    SCOPED_TRACE("OpenDB-normalized ECCDB export compared with OpenDB-normalized ECCDB_ROUTED_DEF");
    expectRepresentedSemantics(routed_case, source_open_db_normalized, exported_open_db_normalized);
    expectRoutedPrimitiveLocations(source_open_db_normalized, exported_open_db_normalized,
                                   routed_case.ignore_unrepresented_wire_mask);
    return;
  }

  const auto expected_open_db_def = workspace.path("expected-opendb.def");
  const auto expected_open_db_log = workspace.path("expected-opendb.log");
  const auto expected_exit_code = normalizeWithOpenDb(lefs, expected_input_def, expected_open_db_def, expected_open_db_log);
  ASSERT_EQ(expected_exit_code, 0) << readText(expected_open_db_log);
  ASSERT_TRUE(std::filesystem::is_regular_file(expected_open_db_def)) << readText(expected_open_db_log);

  DesignStore expected_open_db_normalized(technology.techRegistry(), library.libraryRegistry());
  DefDesignImporter expected_open_db_importer(expected_open_db_normalized);
  ASSERT_NO_THROW(expected_open_db_importer.import(expected_open_db_def))
      << readText(expected_open_db_log) << '\n'
      << readText(expected_open_db_def);
  EXPECT_TRUE(expected_open_db_importer.diagnostics().empty());
  {
    SCOPED_TRACE("OpenDB-normalized ECCDB_ROUTED_EXPECTED_DEF compared with OpenDB-normalized ECCDB_ROUTED_DEF");
    expectRepresentedSemantics(routed_case, expected_open_db_normalized, source_open_db_normalized);
    expectRoutedPrimitiveLocations(expected_open_db_normalized, source_open_db_normalized,
                                   routed_case.ignore_unrepresented_wire_mask);
  }
  {
    SCOPED_TRACE("OpenDB-normalized ECCDB_ROUTED_EXPECTED_DEF compared with OpenDB-normalized ECCDB export");
    expectRepresentedSemantics(routed_case, expected_open_db_normalized, exported_open_db_normalized);
    expectRoutedPrimitiveLocations(expected_open_db_normalized, exported_open_db_normalized,
                                   routed_case.ignore_unrepresented_wire_mask);
  }
}

void PrintTo(const OpenDbCorpusCase& test_case, std::ostream* output)
{
  *output << test_case.name;
}

std::filesystem::path repairZeroDieArea(const OpenDbCorpusCase& test_case, const std::filesystem::path& source,
                                        const TemporaryWorkspace& workspace)
{
  constexpr std::string_view degenerate = "DIEAREA ( 0 0 ) ( 0 0 ) ;";
  constexpr std::string_view repaired = "DIEAREA ( 0 0 ) ( 1 1 ) ;";

  auto contents = readText(source);
  const auto position = contents.find(degenerate);
  if (position == std::string::npos || contents.find(degenerate, position + degenerate.size()) != std::string::npos) {
    throw std::runtime_error("expected exactly one degenerate DIEAREA in " + source.string());
  }
  contents.replace(position, degenerate.size(), repaired);
  return workspace.write(test_case.name + "-repaired.def", contents);
}

using CheckSource = std::function<void(const DesignStore&, const DefDesignImporter&)>;

void compareWithOpenDb(const OpenDbCorpusCase& test_case, const std::vector<std::filesystem::path>& lefs,
                       const std::filesystem::path& effective_input_def, const TemporaryWorkspace& workspace,
                       const CheckSource& check_source = {})
{
  const auto open_db_def = workspace.path(test_case.name + "-opendb.def");
  const auto open_db_log = workspace.path(test_case.name + "-opendb.log");

  TechStore technology;
  ASSERT_NO_THROW(LefTechImporter(technology).import(lefs));
  LibraryStore library(technology.techRegistry());
  ASSERT_NO_THROW(LefLibraryImporter(technology, library).import(lefs));

  DesignStore source(technology.techRegistry(), library.libraryRegistry());
  DefDesignImporter source_importer(source);
  ASSERT_NO_THROW(source_importer.import(effective_input_def)) << effective_input_def;
  if (check_source) {
    check_source(source, source_importer);
  }
  if (test_case.expected_counts) {
    const auto& counts = *test_case.expected_counts;
    EXPECT_EQ(source.netlistStorage().instanceCount(), counts.instances);
    EXPECT_EQ(source.netlistStorage().blockTermCount(), counts.terminals);
    EXPECT_EQ(source.constraintStorage().blockageCount(), counts.blockages);
  }

  const auto exit_code = normalizeWithOpenDb(lefs, effective_input_def, open_db_def, open_db_log);
  ASSERT_EQ(exit_code, 0) << readText(open_db_log);
  ASSERT_TRUE(std::filesystem::is_regular_file(open_db_def)) << readText(open_db_log);

  DesignStore open_db_normalized(technology.techRegistry(), library.libraryRegistry());
  DefDesignImporter normalized_importer(open_db_normalized);
  ASSERT_NO_THROW(normalized_importer.import(open_db_def)) << readText(open_db_log) << '\n' << readText(open_db_def);

  {
    SCOPED_TRACE("OpenDB normalization of the source DEF");
    expectRepresentedSemantics(test_case, source, open_db_normalized);
  }

  const auto exported_def = workspace.path(test_case.name + "-idb-export.def");
  ASSERT_NO_THROW(DefDesignExporter(source).write(exported_def));
  const auto exported_open_db_def = workspace.path(test_case.name + "-idb-export-opendb.def");
  const auto exported_open_db_log = workspace.path(test_case.name + "-idb-export-opendb.log");
  const auto exported_exit_code = normalizeWithOpenDb(lefs, exported_def, exported_open_db_def, exported_open_db_log);
  ASSERT_EQ(exported_exit_code, 0) << readText(exported_open_db_log);
  ASSERT_TRUE(std::filesystem::is_regular_file(exported_open_db_def)) << readText(exported_open_db_log);

  DesignStore exported_open_db_normalized(technology.techRegistry(), library.libraryRegistry());
  DefDesignImporter exported_normalized_importer(exported_open_db_normalized);
  ASSERT_NO_THROW(exported_normalized_importer.import(exported_open_db_def))
      << readText(exported_open_db_log) << '\n'
      << readText(exported_open_db_def);
  EXPECT_TRUE(exported_normalized_importer.diagnostics().empty());
  {
    SCOPED_TRACE("OpenDB normalization of the IDB canonical exporter output");
    expectRepresentedSemantics(test_case, source, exported_open_db_normalized);
  }
}

struct MiniTechCase
{
  struct Metal
  {
    std::string name;
    TechRoutingDirection direction;
    int width;
    int pitch;
  };

  std::string name;
  std::filesystem::path directory;
  int dbu;
  Metal lower;
  Metal upper;
  std::string cut;
  int spacing;
  std::string via;
  Rect cut_rect;
  Point turn;

  OpenDbCorpusCase corpus() const
  {
    return {.name = name, .minimum_wire_count = 1, .minimum_path_count = 3, .minimum_path_via_count = 1,
            .expected_counts = OpenDbCorpusCase::Counts{0, 2, 0}};
  }
};

void PrintTo(const MiniTechCase& sample, std::ostream* output)
{
  *output << sample.name;
}

const MiniTechCase kDualMetal{"DualMetal2k", "synthetic/dual-metal-2k", 2000,
                              {"metal1", TechRoutingDirection::kHorizontal, 160, 400},
                              {"metal2", TechRoutingDirection::kVertical, 240, 500},
                              "cut12", 180, "via1_0", {-60, -60, 60, 60}, {5800, 1400}};

class MiniTechTest : public testing::TestWithParam<MiniTechCase>
{
};

void expectMiniTechnology(const TechStore& technology, const MiniTechCase& sample)
{
  EXPECT_EQ(technology.globalStorage().getUnits().database_units_per_micron, sample.dbu);
  for (const auto* metal : {&sample.lower, &sample.upper}) {
    SCOPED_TRACE(metal->name);
    const auto id = technology.findLayer(metal->name);
    ASSERT_TRUE(id);
    const auto& layer = technology.routingLayerStorage().routingLayer(TechRoutingLayerId{id.entity()});
    EXPECT_EQ(layer.direction, metal->direction);
    EXPECT_EQ(layer.width, metal->width);
    EXPECT_EQ(layer.pitch_x, metal->pitch);
    EXPECT_EQ(layer.pitch_y, metal->pitch);
  }
  const auto& vias = technology.viaMasterStorage();
  const auto via = vias.findViaMaster(sample.via);
  ASSERT_TRUE(via);
  const auto& geometry = vias.geometry(via);
  EXPECT_EQ(geometry.bottom_layer.layer(), technology.findLayer(sample.lower.name));
  EXPECT_EQ(geometry.top_layer.layer(), technology.findLayer(sample.upper.name));
  ASSERT_EQ(geometry.cut_layer.entity(), technology.findLayer(sample.cut).entity());
  EXPECT_EQ(geometry.cut_geometry.rects, (std::vector<Rect>{sample.cut_rect}));
  const auto& cuts = technology.cutLayerStorage();
  const auto rules = cuts.spacingRules(geometry.cut_layer);
  ASSERT_FALSE(rules.empty());
  EXPECT_EQ(cuts.spacingRule(rules.front()).spacing, sample.spacing);
}

void expectMiniRoute(const DesignStore& design, const MiniTechCase& sample)
{
  EXPECT_EQ(design.floorplanStorage().rowCount(), 1u);
  const auto& netlist = design.netlistStorage();
  ASSERT_EQ(netlist.regularNets().size(), 1u);
  const auto link = netlist.findRegularNet("link");
  ASSERT_TRUE(link);
  for (const auto* name : {"IN", "OUT"}) {
    const auto port = netlist.findBlockTerm(name);
    ASSERT_TRUE(port) << name;
    EXPECT_EQ(netlist.blockTerm(port).net, link);
  }
  const auto& routing = design.routingStorage();
  const auto wires = routing.wires(link);
  ASSERT_EQ(wires.size(), 1u);
  std::vector<std::string> segments;
  int via_count = 0;
  routing.forEachShape(wires.front(), [&](DesignRouteShapeId, const DesignRouteShape& shape, const DesignRouteShapeAttributes*) {
    if (const auto* via = std::get_if<DesignRouteVia>(&shape.geometry)) {
      ++via_count;
      EXPECT_EQ(via->origin.position, sample.turn);
      EXPECT_EQ(viaName(design, via->via), sample.via);
    } else if (std::holds_alternative<DesignRouteSegment>(shape.geometry)) {
      segments.push_back(layerName(design, shape.layer));
    }
  });
  EXPECT_EQ(via_count, 1);
  EXPECT_EQ(segments, (std::vector<std::string>{sample.lower.name, sample.upper.name}));
}

void compareFrozenRoundTrip(const OpenDbCorpusCase& corpus, const DesignStore& source, const std::filesystem::path& reference)
{
  DesignStore golden(source.techRegistry(), source.libraryRegistry());
  ASSERT_NO_THROW(DefDesignImporter(golden).import(reference));
  expectRepresentedSemantics(corpus, golden, source);
  TemporaryWorkspace workspace;
  const auto exported = workspace.path("export.def");
  ASSERT_NO_THROW(DefDesignExporter(source).write(exported));
  DesignStore restored(source.techRegistry(), source.libraryRegistry());
  ASSERT_NO_THROW(DefDesignImporter(restored).import(exported));
  expectRepresentedSemantics(corpus, golden, restored);
  if (corpus.ignore_unrepresented_wire_mask) {
    expectAllNetRoutingSemantics(source, restored);
  }
}

TEST_P(MiniTechTest, MatchesFrozenOpenDb)
{
  const auto& sample = GetParam();
  const auto root = std::filesystem::path(ECCDB_FIXTURE_ROOT) / sample.directory;
  const auto lef = root / "input/tech.lef";
  TechStore technology;
  ASSERT_NO_THROW(LefTechImporter(technology).import(lef));
  expectMiniTechnology(technology, sample);
  LibraryStore library(technology.techRegistry());
  ASSERT_NO_THROW(LefLibraryImporter(technology, library).import(lef));
  DesignStore source(technology.techRegistry(), library.libraryRegistry());
  ASSERT_NO_THROW(DefDesignImporter(source).import(root / "input/design.def"));
  expectMiniRoute(source, sample);
  compareFrozenRoundTrip(sample.corpus(), source, root / "golden/opendb.def");
}

void compareMiniWithOpenDb(const MiniTechCase& sample, const std::filesystem::path& lef)
{
  if (!hasOpenDbRuntime()) {
    GTEST_SKIP() << "configure the OpenDB Python module or set OPENDB_TCL";
  }
  ASSERT_TRUE(std::filesystem::is_regular_file(lef)) << lef;
  const auto input = std::filesystem::path(ECCDB_FIXTURE_ROOT) / sample.directory / "input/design.def";
  TemporaryWorkspace workspace;
  compareWithOpenDb(sample.corpus(), {lef}, input, workspace, [&sample](const DesignStore& source, const DefDesignImporter& importer) {
    EXPECT_TRUE(importer.diagnostics().empty());
    expectMiniRoute(source, sample);
  });
}

TEST_P(MiniTechTest, MatchesLiveOpenDb)
{
  compareMiniWithOpenDb(GetParam(), std::filesystem::path(ECCDB_FIXTURE_ROOT) / GetParam().directory / "input/tech.lef");
}

INSTANTIATE_TEST_SUITE_P(
    BundledTech, MiniTechTest,
    testing::Values(MiniTechCase{"Ics55V2", "pdk-derived/ics55-v2", 1000,
                                 {"MET1", TechRoutingDirection::kHorizontal, 90, 200}, {"MET2", TechRoutingDirection::kVertical, 100, 200},
                                 "VIA1", 110, "MET2_MET1_VIA1_0", {-45, -45, 45, 45}, {4100, 1100}},
                    MiniTechCase{"Sky130HD", "pdk-derived/sky130hd", 1000,
                                 {"met1", TechRoutingDirection::kHorizontal, 140, 340}, {"met2", TechRoutingDirection::kVertical, 140, 460},
                                 "via", 170, "M1M2_PR", {-75, -75, 75, 75}, {4370, 1190}},
                    MiniTechCase{"IhpSg13g2", "pdk-derived/ihp-sg13g2", 1000,
                                 {"Metal1", TechRoutingDirection::kVertical, 160, 480}, {"Metal2", TechRoutingDirection::kHorizontal, 200, 420},
                                 "Via1", 220, "Via1_XXE_so", {-50, -95, 140, 95}, {960, 4200}},
                    kDualMetal),
    [](const testing::TestParamInfo<MiniTechCase>& info) { return info.param.name; });

TEST(OpenDbDesignDifferentialTest, DualMetalInputWithExternalNangate45)
{
  if (openRoadSource().empty()) {
    GTEST_SKIP() << "set OPENROAD_SOURCE_DIR to an OpenROAD checkout";
  }
  compareMiniWithOpenDb(kDualMetal, openRoadSource() / "src/odb/test/Nangate45/Nangate45.lef");
}

class MiniCellTest : public testing::TestWithParam<test::And2Fixture>
{
 protected:
  OpenDbCorpusCase corpus() const
  {
    return {.name = GetParam().name, .minimum_wire_count = 1, .minimum_path_count = 1,
            .expected_counts = OpenDbCorpusCase::Counts{2, 3, 0}};
  }
};

TEST_P(MiniCellTest, MatchesFrozenOpenDb)
{
  const auto& sample = GetParam();
  const auto lefs = sample.lefs();
  TechStore technology;
  ASSERT_NO_THROW(LefTechImporter(technology).import(lefs));
  LibraryStore library(technology.techRegistry());
  ASSERT_NO_THROW(LefLibraryImporter(technology, library).import(lefs));
  const auto geometry = readText(sample.root / "golden/and2.geometry.txt");
  ASSERT_FALSE(geometry.empty()) << sample.root;
  test::expectAnd2Library(technology, library, sample, geometry);
  DesignStore source(technology.techRegistry(), library.libraryRegistry());
  DefDesignImporter importer(source);
  ASSERT_NO_THROW(importer.import(sample.root / "input/and2.def"));
  EXPECT_TRUE(importer.diagnostics().empty());
  test::expectAnd2Design(source, sample);
  compareFrozenRoundTrip(corpus(), source, sample.root / "golden/and2.opendb.def");
}

TEST_P(MiniCellTest, MatchesLiveOpenDb)
{
  if (!hasOpenDbRuntime()) {
    GTEST_SKIP() << "configure the OpenDB Python module or set OPENDB_TCL";
  }
  const auto& sample = GetParam();
  TemporaryWorkspace workspace;
  compareWithOpenDb(corpus(), sample.lefs(), sample.root / "input/and2.def", workspace,
                    [&sample](const DesignStore& source, const DefDesignImporter& importer) {
                      EXPECT_TRUE(importer.diagnostics().empty());
                      test::expectAnd2Design(source, sample);
                    });
}

INSTANTIATE_TEST_SUITE_P(BundledTech, MiniCellTest, testing::Values(test::kSky130And2, test::kIhpAnd2),
                         [](const testing::TestParamInfo<test::And2Fixture>& info) { return info.param.name; });

const OpenDbCorpusCase kVirtualRoute{.name = "virtual_route",
                                     .lef = "openroad/gscl45/input/gscl45nm.lef",
                                     .def = "openroad/gscl45/input/virtual_route.def",
                                     .minimum_wire_count = 1,
                                     .minimum_path_count = 1,
                                     .minimum_virtual_point_count = 1,
                                     .root = OpenDbCorpusRoot::kBundled};
const OpenDbCorpusCase kNdr{.name = "ndr",
                            .lef = "openroad/gscl45/input/gscl45nm.lef",
                            .def = "openroad/gscl45/input/ndr.def",
                            .root = OpenDbCorpusRoot::kBundled,
                            .repair_zero_diearea = true,
                            .default_unspecified_pin_use_to_signal = true};
const OpenDbCorpusCase kMultiPatterned{.name = "sky130hd_multi_patterned",
                                       .lef = "openroad/sky130hd-multi-patterned/input/sky130hd_multi_patterned.tlef",
                                       .def = "openroad/sky130hd-multi-patterned/input/sky130hd_multi_patterned.def",
                                       .minimum_wire_count = 1,
                                       .minimum_path_count = 1,
                                       .root = OpenDbCorpusRoot::kBundled,
                                       .ignore_unrepresented_wire_mask = true};

class FrozenCorpusTest : public testing::TestWithParam<OpenDbCorpusCase>
{
};

TEST_P(FrozenCorpusTest, MatchesFrozenOpenDb)
{
  const auto& sample = GetParam();
  const std::filesystem::path root(ECCDB_FIXTURE_ROOT);
  const auto input = root / sample.def;
  TemporaryWorkspace workspace;
  const auto effective_input = sample.repair_zero_diearea ? repairZeroDieArea(sample, input, workspace) : input;
  TechStore technology;
  ASSERT_NO_THROW(LefTechImporter(technology).import(root / sample.lef));
  LibraryStore library(technology.techRegistry());
  ASSERT_NO_THROW(LefLibraryImporter(technology, library).import(root / sample.lef));
  DesignStore source(technology.techRegistry(), library.libraryRegistry());
  ASSERT_NO_THROW(DefDesignImporter(source).import(effective_input));
  if (sample.ignore_unrepresented_wire_mask) {
    std::vector<uint32_t> masks;
    const auto& routing = source.routingStorage();
    for (const auto net : source.netlistStorage().regularNets()) {
      for (const auto wire : routing.wires(net)) {
        routing.forEachShape(wire, [&](DesignRouteShapeId, const DesignRouteShape&, const DesignRouteShapeAttributes* attributes) {
          masks.push_back(attributes ? attributes->mask : 0u);
        });
      }
    }
    EXPECT_EQ(masks, (std::vector<uint32_t>{1u}));
  }
  compareFrozenRoundTrip(sample, source, input.parent_path().parent_path() / "golden" / (sample.name + ".opendb.def"));
}

INSTANTIATE_TEST_SUITE_P(BundledCorpus, FrozenCorpusTest, testing::Values(kVirtualRoute, kNdr, kMultiPatterned),
                         [](const testing::TestParamInfo<OpenDbCorpusCase>& info) { return info.param.name; });

class IhpStageTest : public testing::TestWithParam<std::string>
{
};

TEST_P(IhpStageTest, MatchesFrozenOpenDb)
{
  const auto& sample = test::kIhpAnd2;
  const auto name = "stage_" + GetParam();
  const bool placed = GetParam() != "floorplan";
  const bool routed = GetParam() == "routed";
  TechStore technology;
  ASSERT_NO_THROW(LefTechImporter(technology).import(sample.lefs()));
  LibraryStore library(technology.techRegistry());
  ASSERT_NO_THROW(LefLibraryImporter(technology, library).import(sample.lefs()));
  DesignStore source(technology.techRegistry(), library.libraryRegistry());
  DefDesignImporter importer(source);
  ASSERT_NO_THROW(importer.import(sample.root / "input" / (name + ".def")));
  EXPECT_TRUE(importer.diagnostics().empty());
  EXPECT_EQ(source.floorplanStorage().rowCount(), 2u);
  EXPECT_EQ(source.floorplanStorage().trackGridCount(), 2u);
  const auto& nets = source.netlistStorage();
  ASSERT_EQ(nets.instanceCount(), 2u);
  const auto driver = nets.findInstance("u0");
  const auto sink = nets.findInstance("u1");
  ASSERT_TRUE(driver);
  ASSERT_TRUE(sink);
  EXPECT_EQ(nets.instance(driver).placement_status, placed ? DesignPlacementStatus::kFixed : DesignPlacementStatus::kUnplaced);
  EXPECT_EQ(nets.instance(sink).placement_status, placed ? DesignPlacementStatus::kPlaced : DesignPlacementStatus::kUnplaced);
  EXPECT_EQ(nets.regularNets().size(), 1u);
  EXPECT_EQ(nets.specialNets().size(), placed ? 2u : 0u);
  EXPECT_EQ(nets.blockTermCount(), routed ? 2u : 0u);
  const auto link = nets.findRegularNet("link");
  ASSERT_TRUE(link);
  EXPECT_EQ(source.routingStorage().wires(link).empty(), !routed);
  if (placed) {
    EXPECT_EQ(nets.instance(sink).orientation, DesignOrientation::kFN);
    for (const auto& supply : {sample.power, sample.ground}) {
      const auto net = nets.findSpecialNet(supply);
      ASSERT_TRUE(net) << supply;
      EXPECT_FALSE(source.routingStorage().wires(net).empty());
      for (const auto instance : {driver, sink}) {
        const auto terminal = nets.findInstanceTerm(instance, supply);
        ASSERT_TRUE(terminal);
        EXPECT_EQ(nets.specialNetForInstanceTerm(terminal), net);
      }
      if (routed) {
        const auto pin = nets.findBlockTerm(supply == sample.power ? "VP" : "VG");
        ASSERT_TRUE(pin);
        EXPECT_EQ(nets.blockTerm(pin).special_net, net);
      }
    }
  }
  const auto coverage = routingCoverage(source);
  EXPECT_EQ(coverage.path_count, routed ? 7u : placed ? 4u : 0u);
  EXPECT_EQ(coverage.path_via_count, routed ? 3u : placed ? 1u : 0u);
  compareFrozenRoundTrip(OpenDbCorpusCase{.name = name}, source, sample.root / "golden" / (name + ".opendb.def"));
}

INSTANTIATE_TEST_SUITE_P(BundledCorpus, IhpStageTest, testing::Values("floorplan", "pdn", "routed"),
                         [](const testing::TestParamInfo<std::string>& info) { return info.param; });

void expectPreRouteMotif(const DesignStore& design, bool pinless)
{
  const auto& floorplan = design.floorplanStorage();
  EXPECT_EQ(floorplan.rowCount(), 2u);
  EXPECT_EQ(floorplan.trackGridCount(), 3u);
  const auto south = floorplan.findRow("south");
  ASSERT_TRUE(south);
  EXPECT_EQ(floorplan.row(south).orientation, DesignOrientation::kFS);
  EXPECT_EQ(floorplan.row(south).repeat_count_x, 30u);
  std::vector<std::string> layers;
  for (const auto id : floorplan.trackGrids()) {
    const auto& track = floorplan.trackGrid(id);
    ASSERT_EQ(track.layers.size(), 1u);
    const auto layer = layerName(design, track.layers.front());
    layers.push_back(layer);
    EXPECT_EQ(track.axis, layer == "M2" ? DesignAxis::kX : DesignAxis::kY);
    EXPECT_EQ(track.step, layer == "M1" ? 400 : (layer == "M2" ? 480 : 640));
    if (layer == "M3") {
      EXPECT_EQ(floorplan.trackCoordinates(id), (std::vector<int32_t>{320, 960, 1600, 2240, 2880, 3520, 4160}));
    }
  }
  std::sort(layers.begin(), layers.end());
  EXPECT_EQ(layers, (std::vector<std::string>{"M1", "M2", "M3"}));
  const auto& nets = design.netlistStorage();
  EXPECT_EQ(nets.instanceCount(), 3u);
  EXPECT_EQ(nets.blockTermCount(), pinless ? 0u : 3u);
  EXPECT_EQ(nets.regularNets().size(), 2u);
  EXPECT_TRUE(nets.specialNets().empty());
  EXPECT_EQ(design.routingStorage().wireCount(), 0u);
  const auto tree = nets.findRegularNet("tree");
  const auto input = nets.findRegularNet(pinless ? "floating" : "drive");
  ASSERT_TRUE(tree);
  ASSERT_TRUE(input);
  EXPECT_EQ(nets.instanceTerms(tree).size(), 3u);
  EXPECT_EQ(nets.instanceTerms(input).size(), 1u);
  EXPECT_EQ(nets.blockTerms(tree).size(), pinless ? 0u : 2u);
  if (!pinless) {
    for (const auto* name : {"pad", "pi0"}) {
      const auto instance = nets.findInstance(name);
      ASSERT_TRUE(instance) << name;
      const auto receiver = nets.findInstanceTerm(instance, "IN");
      ASSERT_TRUE(receiver) << name;
      EXPECT_EQ(nets.instanceTerm(receiver).net, tree);
    }
    for (const auto* name : {"west", "east_a", "east_b"}) {
      const auto id = nets.findBlockTerm(name);
      ASSERT_TRUE(id) << name;
      const auto& port = nets.blockTerm(id);
      const bool west = port.name == "west";
      EXPECT_EQ(port.net, west ? input : tree);
      ASSERT_EQ(port.pins.size(), 1u);
      EXPECT_EQ(nets.blockPin(port.pins.front()).orientation, west ? DesignOrientation::kE : DesignOrientation::kW);
    }
  }
}

void expectRoutedMotif(const DesignStore& design, bool branches)
{
  const auto& routing = design.routingStorage();
  const auto& nets = design.netlistStorage();
  EXPECT_EQ(routing.wireCount(), branches ? 1u : 2u);
  EXPECT_EQ(nets.blockTermCount(), branches ? 3u : 4u);
  const auto check_net = [&](const char* name, std::size_t segments, const std::vector<std::string>& expected_vias,
                             const std::vector<Rect>& rectangles) {
    SCOPED_TRACE(name);
    const auto net = nets.findRegularNet(name);
    ASSERT_TRUE(net);
    const auto wires = routing.wires(net);
    ASSERT_EQ(wires.size(), 1u);
    std::size_t segment_count = 0;
    std::vector<std::string> vias;
    std::vector<Rect> patches;
    routing.forEachShape(wires.front(), [&](DesignRouteShapeId, const DesignRouteShape& shape, const DesignRouteShapeAttributes*) {
      if (const auto* via = std::get_if<DesignRouteVia>(&shape.geometry)) {
        const auto type = viaName(design, via->via);
        vias.push_back(type);
        EXPECT_EQ(layerName(design, shape.layer), type == "LOWER" ? "M1" : "M2");
        EXPECT_EQ(layerName(design, via->exit_layer), type == "LOWER" ? "M2" : "M3");
        const Point expected = branches ? (type == "LOWER" ? Point{4080, 1000} : Point{4080, 3520}) : Point{5520, 1400};
        EXPECT_EQ(via->origin.position, expected);
      } else if (const auto* patch = std::get_if<DesignRoutePatch>(&shape.geometry)) {
        patches.push_back(patch->rectangle);
      } else {
        EXPECT_TRUE(std::holds_alternative<DesignRouteSegment>(shape.geometry));
        ++segment_count;
      }
    });
    EXPECT_EQ(segment_count, segments);
    EXPECT_EQ(patches, rectangles);
    EXPECT_EQ(vias, expected_vias);
  };
  if (branches) {
    check_net("bus", 3u, {"LOWER", "UPPER"}, {});
  } else {
    check_net("trunk", 2u, {"LOWER"}, {{5200, 1320, 5680, 1480}, {5420, 1240, 5620, 1660}});
    check_net("spur", 1u, {}, {{10360, 2720, 11000, 3040}});
  }
}

class RouteMotifTest : public testing::TestWithParam<std::string>
{
};

TEST_P(RouteMotifTest, MatchesFrozenOpenDb)
{
  const auto root = std::filesystem::path(ECCDB_FIXTURE_ROOT) / "synthetic/route-motifs";
  const auto lef = root / "input/tech.lef";
  TechStore technology;
  ASSERT_NO_THROW(LefTechImporter(technology).import(lef));
  LibraryStore library(technology.techRegistry());
  ASSERT_NO_THROW(LefLibraryImporter(technology, library).import(lef));
  DesignStore source(technology.techRegistry(), library.libraryRegistry());
  DefDesignImporter importer(source);
  const auto& name = GetParam();
  ASSERT_NO_THROW(importer.import(root / "input" / (name + ".def")));
  EXPECT_TRUE(importer.diagnostics().empty());
  if (name == "pinless" || name == "fanout") {
    expectPreRouteMotif(source, name == "pinless");
  } else {
    expectRoutedMotif(source, name == "branches");
  }
  compareFrozenRoundTrip(OpenDbCorpusCase{.name = name}, source, root / "golden" / (name + ".opendb.def"));
}

INSTANTIATE_TEST_SUITE_P(BundledCorpus, RouteMotifTest, testing::Values("pinless", "fanout", "branches", "patches"),
                         [](const testing::TestParamInfo<std::string>& info) { return info.param; });

TEST(IspdFixtureTest, PrefersFlatFilesAndAcceptsSplitArchives)
{
  TemporaryWorkspace workspace;
  const auto root = workspace.path("corpus");
  const auto lef = root / "ispd19_test10/ispd19_test10.input.lef";
  const auto def = root / "test10/def/12.t10.def";
  const auto input = root / "input/ispd19_test10/ispd19_test10.input.lef";
  const auto solution = root / "solutions/extracted/test10/def/12.t10.def";
  const auto create = [](const std::filesystem::path& path) {
    std::filesystem::create_directories(path.parent_path());
    ASSERT_TRUE(std::ofstream(path)) << path;
  };
  create(input);
  create(solution);
  EXPECT_EQ(test::ispd19Inputs(root).lef, input);
  EXPECT_EQ(test::ispd19Inputs(root).def, solution);
  create(lef);
  EXPECT_EQ(test::ispd19Inputs(root).lef, lef);
  EXPECT_EQ(test::ispd19Inputs(root).def, solution);
  create(def);
  EXPECT_EQ(test::ispd19Inputs(root).lef, lef);
  EXPECT_EQ(test::ispd19Inputs(root).def, def);
}

class OpenDbCorpusDifferentialTest : public testing::TestWithParam<OpenDbCorpusCase>
{
};

TEST_P(OpenDbCorpusDifferentialTest, MatchesOpenDbNormalizedImportAndExportSemantics)
{
  if (!hasOpenDbRuntime()) {
    GTEST_SKIP() << "configure the OpenDB Python module or set OPENDB_TCL";
  }
  const auto& test_case = GetParam();
  if (test_case.large && test_case.root == OpenDbCorpusRoot::kOpenRoad && std::getenv("ECCDB_RUN_LARGE_DEF_TESTS") == nullptr) {
    GTEST_SKIP() << "set ECCDB_RUN_LARGE_DEF_TESTS=1 to run the large OpenDB differential test";
  }
  const auto root = [&test_case] {
    switch (test_case.root) {
      case OpenDbCorpusRoot::kBundled:
        return std::filesystem::path(ECCDB_FIXTURE_ROOT);
      case OpenDbCorpusRoot::kOpenRoad:
        return openRoadSource();
      case OpenDbCorpusRoot::kIspd18:
        return ispd18Source();
      case OpenDbCorpusRoot::kIspd19:
        return ispd19Source();
    }
    return std::filesystem::path{};
  }();
  if (root.empty() || !std::filesystem::is_directory(root)) {
    ASSERT_NE(test_case.root, OpenDbCorpusRoot::kBundled) << root;
    if (test_case.root == OpenDbCorpusRoot::kIspd18) {
      GTEST_SKIP() << "set ECCDB_ISPD18_ROOT to the extracted ISPD 2018 benchmark root";
    }
    if (test_case.root == OpenDbCorpusRoot::kIspd19) {
      GTEST_SKIP() << "set ECCDB_ISPD19_ROOT to the extracted ISPD 2019 benchmark root";
    }
    GTEST_SKIP() << "set OPENROAD_SOURCE_DIR to an OpenROAD source checkout";
  }

  auto lef = root / test_case.lef;
  auto input_def = root / test_case.def;
  if (test_case.root == OpenDbCorpusRoot::kIspd19) {
    const auto inputs = test::ispd19Inputs(root);
    lef = inputs.lef;
    input_def = inputs.def;
  }
  ASSERT_TRUE(std::filesystem::is_regular_file(lef)) << lef;
  ASSERT_TRUE(std::filesystem::is_regular_file(input_def)) << input_def;

  TemporaryWorkspace workspace;
  const auto effective_input_def = test_case.repair_zero_diearea ? repairZeroDieArea(test_case, input_def, workspace) : input_def;
  std::vector<std::filesystem::path> lefs{lef};
  if (!test_case.additional_lef.empty()) {
    const auto additional_lef = root / test_case.additional_lef;
    ASSERT_TRUE(std::filesystem::is_regular_file(additional_lef)) << additional_lef;
    lefs.push_back(additional_lef);
  }
  compareWithOpenDb(test_case, lefs, effective_input_def, workspace);
}

INSTANTIATE_TEST_SUITE_P(
    OpenRoadOdbData, OpenDbCorpusDifferentialTest,
    testing::Values(
        kVirtualRoute, kNdr, kMultiPatterned,
        OpenDbCorpusCase{.name = "gcd_floorplan", .lef = "src/gpl/test/nangate45.lef", .def = "src/odb/test/data/gcd/floorplan.def"},
        OpenDbCorpusCase{.name = "gcd_placed",
                         .lef = "src/gpl/test/nangate45.lef",
                         .def = "src/odb/test/data/gcd/gcd.def",
                         .minimum_wire_count = 2,
                         .minimum_path_count = 300,
                         .minimum_path_via_count = 1},
        OpenDbCorpusCase{.name = "gcd_pdn",
                         .lef = "src/gpl/test/nangate45.lef",
                         .def = "src/odb/test/data/gcd/gcd_pdn.def",
                         .minimum_wire_count = 2,
                         .minimum_path_count = 200,
                         .minimum_path_via_count = 1},
        OpenDbCorpusCase{.name = "gcd_nangate45_route",
                         .lef = "src/gpl/test/nangate45.lef",
                         .def = "src/odb/test/data/gcd/gcd_nangate45_route.def",
                         .minimum_wire_count = 400,
                         .minimum_path_count = 4000,
                         .minimum_path_via_count = 100},
        OpenDbCorpusCase{.name = "gcd_route_via_only_layer",
                         .lef = "src/gpl/test/nangate45.lef",
                         .def = "src/odb/test/data/gcd/gcd_nangate45_route_via_only_layer.def",
                         .minimum_wire_count = 400,
                         .minimum_path_count = 4000,
                         .minimum_path_via_count = 100},
        OpenDbCorpusCase{.name = "gcd_route_with_power_pins",
                         .lef = "src/gpl/test/nangate45.lef",
                         .def = "src/odb/test/data/gcd/gcd_nangate45_route_with_power_pins.def",
                         .minimum_wire_count = 400,
                         .minimum_path_count = 4000,
                         .minimum_path_via_count = 100},
        OpenDbCorpusCase{.name = "large01", .lef = "src/gpl/test/nangate45.lef", .def = "src/gpl/test/large01.def", .large = true},
        OpenDbCorpusCase{.name = "aes_nangate45_preroute",
                         .lef = "test/Nangate45/Nangate45_tech.lef",
                         .def = "src/drt/test/aes_nangate45_preroute.def",
                         .minimum_wire_count = 2,
                         .minimum_path_count = 37000,
                         .minimum_path_via_count = 37000,
                         .large = true,
                         .additional_lef = "test/Nangate45/Nangate45_stdcell.lef"}),
    [](const testing::TestParamInfo<OpenDbCorpusCase>& info) { return info.param.name; });

INSTANTIATE_TEST_SUITE_P(Ispd18, OpenDbCorpusDifferentialTest,
                         testing::Values(OpenDbCorpusCase{.name = "test1",
                                                          .lef = "ispd18_test1/ispd18_test1.input.lef",
                                                          .def = "ispd18_test1/ispd18_test1.input.def",
                                                          .root = OpenDbCorpusRoot::kIspd18},
                                         OpenDbCorpusCase{.name = "test2",
                                                          .lef = "ispd18_test2/ispd18_test2.input.lef",
                                                          .def = "ispd18_test2/ispd18_test2.input.def",
                                                          .root = OpenDbCorpusRoot::kIspd18},
                                         OpenDbCorpusCase{.name = "test3",
                                                          .lef = "ispd18_test3/ispd18_test3.input.lef",
                                                          .def = "ispd18_test3/ispd18_test3.input.def",
                                                          .root = OpenDbCorpusRoot::kIspd18},
                                         OpenDbCorpusCase{.name = "test4",
                                                          .lef = "ispd18_test4/ispd18_test4.input.lef",
                                                          .def = "ispd18_test4/ispd18_test4.input.def",
                                                          .root = OpenDbCorpusRoot::kIspd18},
                                         OpenDbCorpusCase{.name = "test5",
                                                          .lef = "ispd18_test5/ispd18_test5.input.lef",
                                                          .def = "ispd18_test5/ispd18_test5.input.def",
                                                          .root = OpenDbCorpusRoot::kIspd18},
                                         OpenDbCorpusCase{.name = "test6",
                                                          .lef = "ispd18_test6/ispd18_test6.input.lef",
                                                          .def = "ispd18_test6/ispd18_test6.input.def",
                                                          .root = OpenDbCorpusRoot::kIspd18},
                                         OpenDbCorpusCase{.name = "test7",
                                                          .lef = "ispd18_test7/ispd18_test7.input.lef",
                                                          .def = "ispd18_test7/ispd18_test7.input.def",
                                                          .root = OpenDbCorpusRoot::kIspd18},
                                         OpenDbCorpusCase{.name = "test8",
                                                          .lef = "ispd18_test8/ispd18_test8.input.lef",
                                                          .def = "ispd18_test8/ispd18_test8.input.def",
                                                          .root = OpenDbCorpusRoot::kIspd18},
                                         OpenDbCorpusCase{.name = "test9",
                                                          .lef = "ispd18_test9/ispd18_test9.input.lef",
                                                          .def = "ispd18_test9/ispd18_test9.input.def",
                                                          .root = OpenDbCorpusRoot::kIspd18},
                                         OpenDbCorpusCase{.name = "test10",
                                                          .lef = "ispd18_test10/ispd18_test10.input.lef",
                                                          .def = "ispd18_test10/ispd18_test10.input.def",
                                                          .root = OpenDbCorpusRoot::kIspd18}),
                         [](const testing::TestParamInfo<OpenDbCorpusCase>& info) { return info.param.name; });

INSTANTIATE_TEST_SUITE_P(
    Ispd19LargestTest10, OpenDbCorpusDifferentialTest,
    testing::Values(OpenDbCorpusCase{.name = "test10_team12",
                                     .minimum_wire_count = 800000,
                                     .minimum_path_count = 800000,
                                     .minimum_path_via_count = 1000000,
                                     .large = true,
                                     .root = OpenDbCorpusRoot::kIspd19}),
    [](const testing::TestParamInfo<OpenDbCorpusCase>& info) { return info.param.name; });

}  // namespace
}  // namespace eccdb
