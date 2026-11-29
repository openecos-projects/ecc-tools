// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2026 Peng Cheng Laboratory

#include <pybind11/stl.h>
#include <pybind11/stl/filesystem.h>

#include "EccdbCommands.h"
#include "binary/BinaryDatabaseExporter.h"
#include "bindings.h"
#include "file_utils.h"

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

void writeLegacy(const ChipSession& session, const BinaryFiles& files)
{
  const auto tech = files.technology.lexically_normal();
  const auto lib = files.library.lexically_normal();
  const auto design = files.design.lexically_normal();
  if (tech.empty() || lib.empty() || design.empty() || tech == lib || tech == design || lib == design) {
    throw std::invalid_argument("legacy binary outputs require three distinct paths");
  }
  BinaryDatabaseExporter::saveTech(files.technology, session.technology());
  BinaryDatabaseExporter::saveLibrary(files.library, session.library());
  BinaryDatabaseExporter::saveDesign(files.design, session.design());
}

std::unique_ptr<ChipSession> adoptLegacy(eccdb::Database& legacy)
{
  auto result = std::make_unique<ChipSession>();
  auto& context = legacy.context();
  auto& tech = result->technology();
  auto& library = result->library();
  auto& design = result->design();
  auto& source_design = context.design();
  // Legacy import has already validated the registries. Transfer their
  // contents into fresh stores, then rebuild the indexes bound to each store.
  if (source_design.rootId() != design.rootId() || context.technology()->techRootId() != tech.techRootId()) {
    throw std::runtime_error("legacy archive has unexpected root IDs");
  }
  const auto symbols = source_design.designRegistry().symbols().exportBulk();
  result->symbols().importBulk(symbols.bytes, symbols.ranges);
  tech.techRegistry().registry().swap(context.technology()->techRegistry().registry());
  tech.geometryRegistry().registry().swap(context.technology()->geometryRegistry().registry());
  library.libraryRegistry().registry().swap(context.library()->libraryRegistry().registry());
  library.geometryRegistry().registry().swap(context.library()->geometryRegistry().registry());
  library.masterTermStorage().rebuildNameIndexes();
  design.designRegistry().registry().swap(source_design.designRegistry().registry());
  design.geometryRegistry().registry().swap(source_design.geometryRegistry().registry());
  design.netlistStorage().rebuildNameIndexes();
  design.netlistStorage().rebuildSpecialNetWildcards();
  design.netlistStorage().validateRestoredInstancePins();
  design.routingStorage().rebuildWireIndex();
  design.constraintStorage().rebuildInstanceReferences();
  return result;
}

namespace {

void runTool(Database& db, const std::string& tool, const std::optional<fs::path>& config, const py::object& options)
{
  if (!options.is_none() && !py::isinstance<py::dict>(options)) {
    throw py::type_error("options must be a dict or None");
  }
  const auto json = options.is_none() ? std::string("{}") : py::module_::import("json").attr("dumps")(options).cast<std::string>();
  auto& session = db.session();
  // The scripting entry point currently takes the legacy Database owner.
  // Keep the session authoritative and publish stage changes only on success.
  const ScratchDirectory scratch;
  const BinaryFiles files{scratch.path / "tech.bin", scratch.path / "lib.bin", scratch.path / "design.bin"};
  writeLegacy(session, files);
  auto native = eccdb::Database::open(Config{.input = BinaryInput{files}});
  ecc::scripting::runTool(native, tool, config.value_or(fs::path{}), json);
  if (native.context().revision() == 1)
    return;
  auto updated = adoptLegacy(native);
  updated->hierarchy() = session.hierarchy();
  for (const auto kind : {DomainPackKind::kTiming, DomainPackKind::kParasitic, DomainPackKind::kPower, DomainPackKind::kSignoff,
                          DomainPackKind::kClockTree}) {
    if (auto pack = session.removePack(kind)) {
      updated->attachPack(std::move(pack));
    }
  }
  db.replace(std::move(updated));
}

}  // namespace

void bindTools(py::module_& module, DatabaseClass& db)
{
  using namespace py::literals;
  module.def("supported_tools", &ecc::scripting::supportedTools);
  module.def("run_tool", runTool, "database"_a, "tool"_a, "config"_a = "", "options"_a = py::none());
  db.def("run_tool", runTool, "tool"_a, "config"_a = "", "options"_a = py::none());
  auto tools = ecc::scripting::supportedTools();
  tools.emplace_back("rcx");
  tools.emplace_back("ifp");
  for (const auto& name : tools) {
    const auto method = "run_" + name;
    const auto call = [tool = name == "ifp" ? "fp" : name](Database& database, const std::optional<fs::path>& config,
                                                           const py::object& options) { runTool(database, tool, config, options); };
    module.def(method.c_str(), call, "database"_a, "config"_a = "", "options"_a = py::none());
    db.def(method.c_str(), call, "config"_a = "", "options"_a = py::none());
  }
}

}  // namespace python_interface::sdk
