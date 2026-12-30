// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2026 Peng Cheng Laboratory

#include <pybind11/stl.h>
#include <pybind11/stl/filesystem.h>

#include "../py_native_operation.h"
#include "EccdbCommands.h"
#include "binary/v3/BinaryV3Archive.h"
#include "bindings.h"
#include "session/ClockTreePack.h"

namespace python_interface::sdk {
using namespace eccdb;
namespace fs = std::filesystem;

BinaryFiles legacyFiles(const fs::path& directory)
{
  for (const auto* extension : {".eccdb", ".bin"}) {
    for (const auto* technology : {"technology", "tech"}) {
      const BinaryFiles files{directory / (std::string(technology) + extension), directory / (std::string("library") + extension),
                              directory / (std::string("design") + extension)};
      if (fs::is_regular_file(files.technology) && fs::is_regular_file(files.library) && fs::is_regular_file(files.design)) {
        return files;
      }
      const auto lib = directory / (std::string("lib") + extension);
      if (fs::is_regular_file(files.technology) && fs::is_regular_file(lib) && fs::is_regular_file(files.design)) {
        return {files.technology, lib, files.design};
      }
    }
  }
  throw std::invalid_argument("expected a legacy binary directory containing technology, library and design archives");
}

namespace {

std::string optionsJson(const py::object& options)
{
  if (!options.is_none() && !py::isinstance<py::dict>(options)) {
    throw py::type_error("options must be a dict or None");
  }
  return options.is_none() ? std::string("{}") : py::module_::import("json").attr("dumps")(options).cast<std::string>();
}

using Region = std::array<int32_t, 4>;

py::list checkRegions(Database& db, const std::vector<Region>& boxes, const std::optional<fs::path>& config,
                      const py::object& options, bool export_maps)
{
  const auto json = optionsJson(options);
  auto owner = db.sessionHandle();
  std::string reports;
  {
    ecc::NativeOperation scope("check_global_route_regions");
    py::gil_scoped_release release;
    reports = ecc::scripting::checkGlobalRouteRegions(owner->context(), config.value_or(fs::path{}), json, boxes, export_maps);
  }
  return py::module_::import("json").attr("loads")(reports).cast<py::list>();
}

py::object checkRegion(Database& db, const Region& box, const std::optional<fs::path>& config, const py::object& options)
{
  return checkRegions(db, {box}, config, options, false)[0];
}

py::object invokeTool(Database& db, const std::string& tool, const std::optional<fs::path>& config, const py::object& options)
{
  const auto json = optionsJson(options);
  db.checkAccess();
  const auto config_path = config.value_or(fs::path{});
  std::unique_ptr<ClockTreePack> clock_tree;
  if (tool == "sta" && db.partial && findChunk(db, v3::BinaryV3ChunkType::kDesignNetlistCsrPod)
      && !ecc::scripting::staCapturesClockTree(config_path, json)) {
    v3::BinaryV3Archive::withTimingContext(*db.partial->reader, db.partial->chunks, [&](DatabaseContext& context) {
      ecc::scripting::runTool(context, tool, config_path, json);
    });
    return py::none();
  }
  fs::path power_dataset;
  ecc::scripting::runTool(db.context(), tool, config_path, json, &clock_tree, &power_dataset);
  if (clock_tree) {
    db.session().attachPack(std::move(clock_tree));
    db.changed();
  }
  if (!power_dataset.empty()) return py::cast(power_dataset);
  return py::none();
}

py::object runTool(Database& db, const std::string& tool, const std::optional<fs::path>& config, const py::object& options)
{
  return nativeOperation("run_tool", [&] { return invokeTool(db, tool, config, options); });
}

}  // namespace

void bindTools(py::module_& module, DatabaseClass& db)
{
  using namespace py::literals;
  module.def("supported_tools", &ecc::scripting::supportedTools);
  module.def("clear_liberty_cache", &ecc::scripting::clearLibertyCache, "Release cached STA/PW Liberty inputs without resetting counters.");
  module.def("liberty_cache_stats", [] {
    const auto stats = ecc::scripting::libertyCacheStats();
    return py::dict("cached"_a = stats.cached, "file_count"_a = stats.file_count, "hits"_a = stats.hits, "misses"_a = stats.misses);
  });
  module.def("run_tool", runTool, "database"_a, "tool"_a, "config"_a = "", "options"_a = py::none());
  db.def("run_tool", runTool, "tool"_a, "config"_a = "", "options"_a = py::none());
  module.def("check_global_route_region", checkRegion, "database"_a, "bbox_dbu"_a, "config"_a = "", "options"_a = py::none());
  db.def("check_global_route_region", checkRegion, "bbox_dbu"_a, "config"_a = "", "options"_a = py::none());
  module.def("check_global_route_regions", checkRegions, "database"_a, "bboxes_dbu"_a, "config"_a = "", "options"_a = py::none(),
             "export_overflow_maps"_a = false);
  db.def("check_global_route_regions", checkRegions, "bboxes_dbu"_a, "config"_a = "", "options"_a = py::none(),
         "export_overflow_maps"_a = false);
  auto tools = ecc::scripting::supportedTools();
  tools.emplace_back("ifp");
  for (const auto& name : tools) {
    const auto method = "run_" + name;
    const auto call = [method, tool = name == "ifp" ? "fp" : name](Database& database, const std::optional<fs::path>& config,
                                                                 const py::object& options) {
      return nativeOperation(method, [&] { return invokeTool(database, tool, config, options); });
    };
    module.def(method.c_str(), call, "database"_a, "config"_a = "", "options"_a = py::none());
    db.def(method.c_str(), call, "config"_a = "", "options"_a = py::none());
  }
}

}  // namespace python_interface::sdk
