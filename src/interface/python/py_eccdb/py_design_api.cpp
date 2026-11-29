// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2026 Peng Cheng Laboratory

#include <pybind11/stl.h>
#include <pybind11/stl/filesystem.h>
#include <zlib.h>

#include <fstream>

#include "ThumbnailRenderer.h"
#include "binary/v3/ChunkData.h"
#include "bindings.h"
#include "def/DefDesignExporter.h"
#include "def/DefDesignImporter.h"
#include "file_utils.h"
#include "gds/GdsDesignExporter.h"
#include "geometry/GeometryQueryService.h"
#include "lef/AbstractLefExporter.h"
#include "lef/LefCombinedImporter.h"
#include "tcl/MacroTclExporter.h"
#include "verilog/VerilogNetlistExporter.h"

namespace python_interface::sdk {
using namespace eccdb;
using Path = std::filesystem::path;

namespace {

template <typename Enum>
Enum option(const py::object& value, std::initializer_list<std::pair<std::string_view, Enum>> choices)
{
  if (!py::isinstance<py::str>(value)) {
    return value.cast<Enum>();
  }
  const auto text = value.cast<std::string>();
  for (const auto& [name, code] : choices) {
    if (text == name)
      return code;
  }
  throw py::value_error("unknown binary option: " + text);
}

using Mask = v3::BinaryLoadMask;
using Codec = v3::BinaryCodec;
using Domain = v3::BinaryDomainKind;

std::shared_ptr<Database> openV3(const Path& path, const py::object& mask, const Path& tech, const Path& lib)
{
  const auto load = option<Mask>(mask, {{"global_only", Mask::kGlobalOnly},
                                        {"kGlobalOnly", Mask::kGlobalOnly},
                                        {"netlist_only", Mask::kNetlistOnly},
                                        {"kNetlistOnly", Mask::kNetlistOnly},
                                        {"viewer_first_frame", Mask::kViewerFirstFrame},
                                        {"kViewerFirstFrame", Mask::kViewerFirstFrame},
                                        {"full", Mask::kFull},
                                        {"kFull", Mask::kFull}});
  py::gil_scoped_release release;
  if (std::filesystem::is_directory(path)) {
    auto legacy = eccdb::Database::open(Config{.input = BinaryInput{legacyFiles(path)}});
    return std::make_shared<Database>(adoptLegacy(legacy));
  }
  auto reader = std::make_unique<v3::BinaryV3Reader>(path);
  const v3::BinaryDependencies dependencies{tech, lib};
  if (load == Mask::kFull || reader->header().domain_kind != static_cast<uint32_t>(Domain::kBundle)) {
    return std::make_shared<Database>(v3::BinaryV3Archive::load(*reader, dependencies));
  }
  auto chunks = reader->load(load);
  auto db = std::make_shared<Database>();
  db->partial.emplace(PartialDesign{std::move(reader), dependencies, std::move(chunks)});
  using enum v3::BinaryV3ChunkType;
  if (!findChunk(*db, kDesignGlobalPod) || !findChunk(*db, kSymbolTable)
      || (load == Mask::kNetlistOnly && (!findChunk(*db, kDesignInstancesPod) || !findChunk(*db, kDesignNetlistCsrPod)))
      || (load == Mask::kViewerFirstFrame && (!findChunk(*db, kTechLayersPod) || !findChunk(*db, kOverviewTilesPod)))) {
    throw std::runtime_error("Binary v3 is missing required read-view chunks");
  }
  return db;
}

std::shared_ptr<Database> openLegacy(const Path& technology, const Path& library, const Path& design)
{
  auto legacy = eccdb::Database::open(Config{.input = BinaryInput{{technology, library, design}}});
  return std::make_shared<Database>(adoptLegacy(legacy));
}

void writeBinary(Database& db, const Path& path, const py::object& domain, const py::object& codec)
{
  // The previous three-path overload also accepted strings positionally.
  // Existing path arguments can be distinguished from the v3 option names.
  if (py::hasattr(domain, "__fspath__")) {
    writeLegacy(db.session(), {path, domain.cast<Path>(), codec.cast<Path>()});
    return;
  }
  if (py::isinstance<py::str>(domain) && py::isinstance<py::str>(codec)) {
    const auto lib = domain.cast<Path>();
    const auto design = codec.cast<Path>();
    if (lib.has_extension() || lib.has_parent_path() || design.has_extension() || design.has_parent_path()) {
      writeLegacy(db.session(), {path, lib, design});
      return;
    }
  }
  const auto kind = option<Domain>(domain, {{"tech", Domain::kTech},
                                            {"library", Domain::kLib},
                                            {"lib", Domain::kLib},
                                            {"design", Domain::kDesign},
                                            {"bundle", Domain::kBundle}});
  const auto compression = option<Codec>(codec, {{"none", Codec::kNone}, {"zstd", Codec::kZstd}, {"zlib", Codec::kZlib}});
  v3::BinaryV3Archive::save(path, db.session(), kind, {compression});
}

std::shared_ptr<Database> openLefs(const std::vector<Path>& files)
{
  if (files.empty())
    throw std::invalid_argument("at least one LEF file is required");
  auto db = std::make_shared<Database>(std::make_unique<ChipSession>());
  auto& session = db->session();
  LefCombinedImporter importer(session.technology(), session.library());
  importer.import(files);
  for (const auto& diagnostic : importer.diagnostics()) {
    db->diagnostics.push_back({"LEF", diagnostic.statement, diagnostic.occurrence_count});
  }
  return db;
}

void importDef(DefDesignImporter& importer, const Path& path)
{
  if (path.extension() != ".gz") {
    importer.import(path);
    return;
  }
  std::unique_ptr<gzFile_s, decltype(&gzclose)> input(gzopen(path.c_str(), "rb"), gzclose);
  if (!input)
    throw std::runtime_error("cannot open compressed DEF: " + path.string());
  const ScratchDirectory scratch;
  const auto target = scratch.path / path.stem();
  std::ofstream output(target, std::ios::binary);
  output.exceptions(std::ios::failbit | std::ios::badbit);
  std::array<char, 64 * 1024> buffer;
  int count;
  while ((count = gzread(input.get(), buffer.data(), buffer.size())) > 0)
    output.write(buffer.data(), count);
  const auto close_status = gzclose(input.release());
  if (count < 0 || close_status != Z_OK) {
    throw std::runtime_error("cannot decompress DEF: " + path.string());
  }
  output.close();
  importer.import(target);
}

std::shared_ptr<Database> openLefDef(const std::vector<Path>& files, const Path& path)
{
  auto db = openLefs(files);
  DefDesignImporter importer(db->session().design());
  importDef(importer, path);
  for (const auto& diagnostic : importer.diagnostics()) {
    if (!diagnostic.stored_in_def_extensions) {
      db->diagnostics.push_back({"DEF", diagnostic.statement, diagnostic.occurrence_count});
    }
  }
  return db;
}

VerilogNetlistImportResult importVerilog(Database& db, const Path& path, const std::string& top, bool flatten)
{
  auto& session = db.session();
  auto result = VerilogNetlistImportService(session.context()).import({path, top, flatten});
  if (result.hierarchy) {
    session.hierarchy() = *result.hierarchy;
    db.changed();
  }
  return result;
}

std::shared_ptr<Database> openLefVerilog(const std::vector<Path>& files, const Path& path, const std::string& top)
{
  auto db = openLefs(files);
  importVerilog(*db, path, top, true);
  return db;
}

ThumbnailRenderer::Bounds imageBounds(Rect value)
{
  return {value.ll_x, value.ll_y, value.ur_x, value.ur_y};
}

void renderThumbnail(Database& db, const Path& path, uint32_t width, uint32_t height)
{
  auto& session = db.session();
  const GeometryQueryService query(session.context());
  const auto die = query.designBounds().value_or(Rect{});
  const auto& floorplan = session.design().floorplanStorage();
  std::optional<ThumbnailRenderer::Bounds> core;
  if (floorplan.hasCoreArea())
    core = imageBounds(floorplan.coreBounds());
  std::vector<ThumbnailRenderer::Rectangle> shapes;
  if (die.hasArea()) {
    const auto span = std::max(die.width(), die.height());
    uint8_t lod = 0;
    while (span / session.design().geometryOverview().tileSize(lod) > 64)
      ++lod;
    for (const auto& tile : query.queryOverview(die, lod).tiles) {
      if (tile.shape_count)
        shapes.push_back({imageBounds(tile.occupied), {102, 166, 198, 160}});
    }
  }
  const auto png = ThumbnailRenderer::render(imageBounds(die), core, shapes, {.width = width, .height = height});
  std::ofstream output(path, std::ios::binary);
  output.exceptions(std::ios::failbit | std::ios::badbit);
  output.write(reinterpret_cast<const char*>(png.data()), png.size());
  output.close();
}

}  // namespace

const v3::BinaryV3Chunk* findChunk(const Database& db, v3::BinaryV3ChunkType type)
{
  if (!db.partial)
    return nullptr;
  for (const auto& chunk : db.partial->chunks) {
    if (chunk.entry.chunk_type == static_cast<uint32_t>(type))
      return &chunk;
  }
  return nullptr;
}

std::string_view archiveSymbol(const Database& db, uint32_t index)
{
  if (index == v3::kNoIndex)
    return {};
  using namespace v3::detail;
  const ChunkView chunk(findChunk(db, v3::BinaryV3ChunkType::kSymbolTable)->bytes);
  const auto header = chunk.at<v3::SymbolTableHeader>();
  if (index >= header.ranges.count || header.ranges.stride < sizeof(v3::SymbolRange)) {
    throw std::runtime_error("invalid Binary v3 symbol index");
  }
  const auto range = chunk.at<v3::SymbolRange>(header.ranges.offset + uint64_t{index} * header.ranges.stride);
  const auto arena = chunk.slice(header.arena);
  if (range.offset > arena.size() || range.length > arena.size() - range.offset) {
    throw std::runtime_error("invalid Binary v3 symbol range");
  }
  return {arena.data() + range.offset, range.length};
}

py::dict databaseInfo(Database& db)
{
  using namespace py::literals;
  db.checkAccess();
  py::dict result("backend"_a = "eccdb", "schema_version"_a = 1, "context_revision"_a = db.revision(),
                  "diagnostics"_a = db.diagnostics.size());
  if (const auto* chunk = findChunk(db, v3::BinaryV3ChunkType::kDesignGlobalPod)) {
    const auto global = v3::detail::ChunkView(chunk->bytes).at<v3::DesignGlobalPod>();
    result.attr("update")(py::dict("name"_a = archiveSymbol(db, global.design_name_sym), "dbu_per_micron"_a = global.dbu_per_micron,
                                   "instances"_a = global.instance_count, "nets"_a = global.net_count, "wires"_a = global.wire_count));
    return result;
  }
  const auto& session = db.session();
  const auto& design = session.design();
  const auto& global = design.globalStorage();
  const auto& netlist = design.netlistStorage();
  const auto& routing = design.routingStorage();
  result.attr("update")(py::dict(
      "name"_a = global.hasInfo() ? global.info().name : "",
      "dbu_per_micron"_a = global.hasInfo() ? global.info().database_units_per_micron : 0, "instances"_a = netlist.instanceCount(),
      "instance_terms"_a = netlist.instancePinCount(), "block_terms"_a = netlist.ioPinCount(), "nets"_a = netlist.netCount(),
      "regular_nets"_a = netlist.regularNets().size(), "special_nets"_a = netlist.specialNets().size(), "wires"_a = routing.wireCount(),
      "design_vias"_a = routing.viaCount(), "geometry_epoch"_a = routing.geometryEpoch(),
      "cell_masters"_a = session.library().cellMasterStorage().cellMasterCount(),
      "master_terms"_a = session.library().masterTermStorage().masterTermCount(), "has_library"_a = true, "has_technology"_a = true));
  return result;
}

void bindDesignApi(py::module_& module, DatabaseClass& db)
{
  using namespace py::literals;
  module.def("supports_lef_def", &eccdb::Database::supportsLefDef);
  module.def("open_lef_def", openLefDef, "lef_files"_a, "def_file"_a, py::call_guard<py::gil_scoped_release>());
  module.def("open_lef_verilog", openLefVerilog, "lef_files"_a, "verilog_file"_a, "top_module"_a = "",
             py::call_guard<py::gil_scoped_release>());
  module.def("open_binary", openLegacy, "technology"_a, "library"_a, "design"_a, py::call_guard<py::gil_scoped_release>());
  module.def("open_binary", openV3, "path"_a, "load_mask"_a = "full", "tech_dep"_a = "", "lib_dep"_a = "");
  db.def_static("open_lef_def", openLefDef, "lef_files"_a, "def_file"_a, py::call_guard<py::gil_scoped_release>())
      .def_static("open_lef_verilog", openLefVerilog, "lef_files"_a, "verilog_file"_a, "top_module"_a = "",
                  py::call_guard<py::gil_scoped_release>())
      .def_static("open_binary", openLegacy, "technology"_a, "library"_a, "design"_a, py::call_guard<py::gil_scoped_release>())
      .def_static("open_binary", openV3, "path"_a, "load_mask"_a = "full", "tech_dep"_a = "", "lib_dep"_a = "")
      .def_static("create_empty", [] { return std::make_shared<Database>(std::make_unique<ChipSession>()); })
      .def(
          "import_verilog",
          [](Database& database, const Path& file, const std::string& top, bool flatten) {
            const auto result = importVerilog(database, file, top, flatten);
            return py::dict("top_module"_a = result.top_module, "instances"_a = result.instances,
                            "instance_terms"_a = result.instance_terms, "nets"_a = result.nets, "block_terms"_a = result.block_terms,
                            "aliases"_a = result.aliases);
          },
          "verilog_file"_a, "top_module"_a = "", "flatten_hierarchy"_a = true)
      .def(
          "write_def", [](Database& database, const Path& path) { DefDesignExporter(database.session().design()).write(path); }, "path"_a)
      .def("write_binary", writeBinary, "path"_a, "domain"_a = "bundle", "codec"_a = "zstd")
      .def(
          "write_binary",
          [](Database& database, const Path& technology, const Path& library, const Path& design) {
            writeLegacy(database.session(), {technology, library, design});
          },
          "technology"_a, "library"_a, "design"_a)
      .def(
          "write_verilog",
          [](Database& database, const Path& path, const std::set<std::string, std::less<>>& excluded, bool pg) {
            const auto& session = database.session();
            VerilogNetlistExporter::write(path, session.design(), session.library(), {excluded, pg});
          },
          "path"_a, "exclude_cell_names"_a = py::set(), "include_power_ground"_a = false)
      .def(
          "write_gds",
          [](Database& database, const Path& path, const Path& map, const std::vector<Path>& libraries) {
            const auto& session = database.session();
            GdsDesignExporter(session.technology(), session.library(), session.design()).write(path, {map, libraries});
          },
          "path"_a, "layer_map"_a = "", "lib_gds_paths"_a = py::tuple())
      .def(
          "write_abstract_lef",
          [](Database& database, const Path& path) {
            const auto& session = database.session();
            AbstractLefExporter::write(path, session.technology(), session.library(), session.design());
          },
          "path"_a)
      .def(
          "write_macro_tcl",
          [](Database& database, const Path& path) {
            const auto& session = database.session();
            MacroTclExporter::write(path, session.design(), session.library());
          },
          "path"_a)
      .def("render_thumbnail_png", renderThumbnail, "path"_a, "width"_a = 1024, "height"_a = 1024)
      .def("prepare_read_views",
           [](Database& database) {
             GeometryQueryService query(database.context());
             query.prepareLayerQueries();
             query.warmupIndex();
             database.session().design().instanceIndex().prepare();
           })
      .def("info", databaseInfo)
      .def("info_json", [](Database& database) { return py::module_::import("json").attr("dumps")(databaseInfo(database)); })
      .def("diagnostics", [](const Database& database) { return database.diagnostics; });
}

}  // namespace python_interface::sdk
