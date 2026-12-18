// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2026 Peng Cheng Laboratory

#include <pybind11/stl.h>
#include <pybind11/stl/filesystem.h>

#include "EccdbCommands.h"
#include "binary/BinaryPayload.h"
#include "binary/LibraryArchive.h"
#include "binary/v3/BinaryV3Archive.h"
#include "binary/v3/ArchiveSection.h"
#include "binary/v3/ChunkData.h"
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

// The v3 read view already holds the design's logical projections. Build a
// transient native STA context from them and the library/technology domains.
std::unique_ptr<ChipSession> timingSession(const Database& db)
{
  using namespace eccdb::binary_detail;
  using namespace v3::detail;
  using enum v3::BinaryV3ChunkType;
  auto session = std::make_unique<ChipSession>();
  auto& reader = *db.partial->reader;
  const auto verify = [](std::span<const char> archive, uint64_t expected) {
    Fingerprint hash;
    hash.update(archive);
    if (hash.digest().low64 != expected) throw std::runtime_error("Binary v3 timing dependency fingerprint mismatch");
  };
  const auto tech_chunk = reader.read(kTechRulesOpaque);
  verify(tech_chunk.bytes, reader.header().dep_tech_hash);
  auto& tech = session->technology();
  TechRegistry tech_registry;
  ArchiveInput tech_input(tech_chunk.bytes);
  readTechSnapshot(tech_input.archive, tech_registry, v3::techSnapshotVersion(tech_chunk.entry.schema_minor));
  tech_input.finish();
  if (!tech_registry.registry().all_of<TechRoot>(tech.techRootId().entity())) {
    throw std::runtime_error("Binary v3 timing technology root mismatch");
  }
  tech.techRegistry().registry().swap(tech_registry.registry());

  const auto library_chunk = reader.read(kLibMastersPod);
  const ChunkView library_view(library_chunk.bytes);
  const auto library_header = library_view.at<v3::LibMastersHeader>();
  const auto library_archive = library_view.slice(library_header.archive);
  verify(library_archive, reader.header().dep_lib_hash);
  ArchiveInput library_input(library_archive);
  auto& library = session->library();
  readLibrarySnapshot(library_input.archive, library, v3::librarySnapshotVersion(library_chunk.entry.schema_minor));
  library_input.finish();
  const auto masters = library_view.table<v3::CellMasterPod>(library_header.masters);
  const auto terms = library_view.table<v3::MasterTermPod>(library_header.terms);

  const auto global = ChunkView(findChunk(db, kDesignGlobalPod)->bytes).at<v3::DesignGlobalPod>();
  const auto name = [&](uint32_t symbol) { return std::string(archiveSymbol(db, symbol)); };
  auto& design = session->design();
  design.globalStorage().setInfo({name(global.design_name_sym), global.dbu_per_micron});
  auto& netlist = design.netlistStorage();
  const ChunkView instance_view(findChunk(db, kDesignInstancesPod)->bytes);
  std::vector<DesignInstanceId> instances;
  for (const auto& row : instance_view.table<v3::InstancePod>(instance_view.at<v3::InstanceTableHeader>().records)) {
    instances.push_back(netlist.createInstance({.name = name(row.name_sym),
                                                .master = LibraryCellMasterId{static_cast<LibraryEntity>(masters.at(row.master_idx).id)},
                                                .origin = {row.x, row.y},
                                                .orientation = static_cast<DesignOrientation>(row.orient),
                                                .placement_status = static_cast<DesignPlacementStatus>(row.status)}));
  }

  const ChunkView net_view(findChunk(db, kDesignNetlistCsrPod)->bytes);
  const auto header = net_view.at<v3::NetlistCsrHeader>();
  std::vector<DesignNetId> nets;
  for (const auto& row : net_view.table<v3::NetPod>(header.nets)) {
    DesignNet net{.name = name(row.name_sym), .use = static_cast<DesignSignalUse>(row.use)};
    nets.push_back(row.special ? netlist.createSpecialNet(std::move(net)) : netlist.createNet(std::move(net)));
  }
  std::vector<DesignBlockTermId> ports;
  for (const auto& row : net_view.table<v3::BlockTermPod>(header.block_terms)) {
    ports.push_back(netlist.createBlockTerm({.name = name(row.name_sym),
                                            .direction = static_cast<DesignBlockTermDirection>(row.direction),
                                            .use = static_cast<DesignSignalUse>(row.use), .flags = row.flags}));
  }
  const auto connect = [&](auto pin, const v3::NetPinPod& row) {
    if (!pin) throw std::runtime_error("Binary v3 timing pin does not belong to its master");
    if (row.net_index != v3::kNoIndex) netlist.connect(pin, nets.at(row.net_index));
    if (row.special_net_index != v3::kNoIndex) netlist.connect(pin, nets.at(row.special_net_index));
  };
  for (const auto& row : net_view.table<v3::NetPinPod>(header.pins)) {
    if (row.instance_index == v3::kNoIndex) {
      connect(ports.at(row.terminal_index), row);
    } else {
      const auto term = LibraryMasterTermId{static_cast<LibraryEntity>(terms.at(row.terminal_index).id)};
      connect(netlist.findInstanceTerm(instances.at(row.instance_index), term), row);
    }
  }
  return session;
}

py::object runTool(Database& db, const std::string& tool, const std::optional<fs::path>& config, const py::object& options)
{
  if (!options.is_none() && !py::isinstance<py::dict>(options)) {
    throw py::type_error("options must be a dict or None");
  }
  const auto json = options.is_none() ? std::string("{}") : py::module_::import("json").attr("dumps")(options).cast<std::string>();
  db.checkAccess();
  const auto config_path = config.value_or(fs::path{});
  std::unique_ptr<ClockTreePack> clock_tree;
  if (tool == "sta" && db.partial && findChunk(db, v3::BinaryV3ChunkType::kDesignNetlistCsrPod)
      && !ecc::scripting::staCapturesClockTree(config_path, json)) {
    auto session = timingSession(db);
    ecc::scripting::runTool(session->context(), tool, config_path, json);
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

}  // namespace

void bindTools(py::module_& module, DatabaseClass& db)
{
  using namespace py::literals;
  module.def("supported_tools", &ecc::scripting::supportedTools);
  module.def("run_tool", runTool, "database"_a, "tool"_a, "config"_a = "", "options"_a = py::none());
  db.def("run_tool", runTool, "tool"_a, "config"_a = "", "options"_a = py::none());
  auto tools = ecc::scripting::supportedTools();
  tools.emplace_back("ifp");
  for (const auto& name : tools) {
    const auto method = "run_" + name;
    const auto call = [tool = name == "ifp" ? "fp" : name](Database& database, const std::optional<fs::path>& config,
                                                           const py::object& options) { return runTool(database, tool, config, options); };
    module.def(method.c_str(), call, "database"_a, "config"_a = "", "options"_a = py::none());
    db.def(method.c_str(), call, "config"_a = "", "options"_a = py::none());
  }
}

}  // namespace python_interface::sdk
