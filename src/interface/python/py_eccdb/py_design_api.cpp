// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2026 Peng Cheng Laboratory

#include <pybind11/stl.h>
#include <pybind11/stl/filesystem.h>
#include <zlib.h>

#include <array>
#include <cstdlib>
#include <map>
#include <numeric>
#include <set>
#include <fstream>

#include "ThumbnailRenderer.h"
#include "adapters/common/PinCenter.h"
#include "adapters/irt/NativeEarlyRoute.h"
#include "adapters/irt/NativeRudyEval.h"
#include "service/context/DatabaseContext.h"
#include "binary/v3/ChunkData.h"
#include "ReplayCapture.h"
#include "bindings.h"
#include "geometry/PhysicalDesignService.h"
#include "def/DefDesignExporter.h"
#include "def/DefDesignImporter.h"
#include "design/geometry/DesignInstanceSpatialIndex.h"
#include "file_utils.h"
#include "gds/GdsDesignExporter.h"
#include "geometry/GeometryQueryService.h"
#include "geometry/PhysicalDesignService.h"
#include "lef/AbstractLefExporter.h"
#include "lef/LefCombinedImporter.h"
#include "tcl/MacroTclExporter.h"
#include "tech/TechStore.h"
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
      || (load == Mask::kViewerFirstFrame && !findChunk(*db, kTechLayersPod))) {
    throw std::runtime_error("Binary v3 is missing required read-view chunks");
  }
  return db;
}

std::shared_ptr<Database> openLegacy(const Path& technology, const Path& library, const Path& design)
{
  auto legacy = eccdb::Database::open(Config{.input = BinaryInput{{technology, library, design}}});
  return std::make_shared<Database>(adoptLegacy(legacy));
}

void writeLegacyBinary(Database& db, const Path& technology, const Path& library, const Path& design)
{
  const auto session = db.sessionHandle();
  writeLegacy(*session, {technology, library, design});
}

void writeBinary(Database& db, const Path& path, const py::object& domain, const py::object& codec, bool include_render,
                 bool include_overview)
{
  // The previous three-path overload also accepted strings positionally.
  // Existing path arguments can be distinguished from the v3 option names.
  if (py::hasattr(domain, "__fspath__")) {
    writeLegacyBinary(db, path, domain.cast<Path>(), codec.cast<Path>());
    return;
  }
  if (py::isinstance<py::str>(domain) && py::isinstance<py::str>(codec)) {
    const auto lib = domain.cast<Path>();
    const auto design = codec.cast<Path>();
    if (lib.has_extension() || lib.has_parent_path() || design.has_extension() || design.has_parent_path()) {
      writeLegacyBinary(db, path, lib, design);
      return;
    }
  }
  const auto kind = option<Domain>(domain, {{"tech", Domain::kTech},
                                            {"library", Domain::kLib},
                                            {"lib", Domain::kLib},
                                            {"design", Domain::kDesign},
                                            {"bundle", Domain::kBundle}});
  const auto compression = option<Codec>(codec, {{"none", Codec::kNone}, {"zstd", Codec::kZstd}, {"zlib", Codec::kZlib}});
  const auto session = db.sessionHandle();
  v3::BinaryV3Archive::save(path, *session, kind, {compression, include_render, include_overview});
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

namespace {

struct InstanceMetrics
{
  uint64_t count = 0;
  uint64_t pins = 0;
  double area = 0.0;
};

double ratio(double part, double whole)
{
  return whole > 0 ? part / whole : 0.0;
}

void appendRoutingSummary(py::dict& result, const ChipSession& session, int dbu)
{
  using namespace py::literals;
  struct WireMetrics {
    int64_t length = 0;
    size_t segments = 0;
    size_t patches = 0;
  };
  std::map<uint32_t, WireMetrics> wire_layers;
  std::map<uint32_t, size_t> via_layers;
  const auto& tech = session.technology();
  const auto& netlist = session.design().netlistStorage();
  const auto& routing = session.design().routingStorage();
  size_t nets = 0, signals = 0, clocks = 0, pins = 0, vias = 0, layer_vias = 0;
  int64_t signal_length = 0, clock_length = 0;
  WireMetrics total;

  const auto count_via_layers = [&](ShapeHandle id) {
    // A definition can contain several cut rectangles on the same layer.
    std::set<uint32_t> cuts;
    (void) routing.forEachViaLayerBounds(id, [&](TechLayerId layer, Rect) {
      if (tech.cutLayerStorage().contains(TechCutLayerId{layer.entity()})) {
        cuts.insert(layer.packed());
      }
    }, true);
    for (auto layer : cuts) {
      ++via_layers[layer];
      ++layer_vias;
    }
  };
  for (const auto net : netlist.regularNets()) {
    const auto use = netlist.net(net).use;
    const bool signal = use == DesignSignalUse::kSignal || use == DesignSignalUse::kNone;
    const bool clock = use == DesignSignalUse::kClock;
    ++nets;
    signals += signal;
    clocks += clock;
    pins += netlist.instanceTerms(net).size() + netlist.blockTerms(net).size();
    int64_t length = 0;
    for (const auto wire : routing.wireIds(net)) {
      routing.forEachShape(wire, [&](ShapeHandle id, const DesignRouteShape& shape, const auto*) {
        if (const auto* segment = std::get_if<DesignRouteSegment>(&shape.geometry)) {
          const auto begin = segment->begin.position;
          const auto end = segment->end.position;
          const auto distance = std::abs(int64_t{end.x} - begin.x) + std::abs(int64_t{end.y} - begin.y);
          auto& layer = wire_layers[shape.layer.packed()];
          layer.length += distance;
          ++layer.segments;
          ++total.segments;
          length += distance;
        } else if (std::holds_alternative<DesignRoutePatch>(shape.geometry)) {
          ++wire_layers[shape.layer.packed()].patches;
          ++total.patches;
        } else if (std::holds_alternative<DesignRouteVia>(shape.geometry)) {
          ++vias;
          count_via_layers(id);
        }
      });
    }
    total.length += length;
    if (signal) signal_length += length;
    if (clock) clock_length += length;
  }
  for (const auto net : netlist.specialNets()) {
    for (const auto wire : routing.wireIds(net)) {
      routing.forEachShape(wire, [&](ShapeHandle id, const DesignRouteShape& shape, const auto*) {
        if (std::holds_alternative<DesignRouteVia>(shape.geometry)) count_via_layers(id);
      });
    }
  }
  const auto microns = [dbu](int64_t length) { return ratio(length, dbu); };
  const auto wire_length = microns(total.length);
  result["Nets"] = py::dict("num_total"_a = nets, "num_signal"_a = signals, "num_clock"_a = clocks, "num_pins"_a = pins,
                            "num_segment"_a = total.segments + total.patches + vias, "num_via"_a = vias,
                            "num_wire"_a = total.segments, "num_patch"_a = total.patches, "wire_len"_a = wire_length,
                            "wire_len_signal"_a = microns(signal_length), "ratio_signal"_a = ratio(microns(signal_length), wire_length),
                            "wire_len_clock"_a = microns(clock_length), "ratio_clock"_a = ratio(microns(clock_length), wire_length));

  py::list routing_layers, cut_layers;
  const auto& layers = tech.layerSequence();
  for (size_t order = 0; order < layers.size(); ++order) {
    const auto layer = layers[order];
    const auto& name = tech.layerInfo(layer).name;
    if (tech.routingLayerStorage().contains(TechRoutingLayerId{layer.entity()})) {
      const auto& stats = wire_layers[layer.packed()];
      const auto length = microns(stats.length);
      routing_layers.append(py::dict("layer_name"_a = name, "layer_order"_a = order, "wire_len"_a = length,
                                     "wire_ratio"_a = ratio(length, wire_length), "wire_num"_a = stats.segments, "patch_num"_a = stats.patches));
    } else if (tech.cutLayerStorage().contains(TechCutLayerId{layer.entity()})) {
      const auto count = via_layers[layer.packed()];
      cut_layers.append(py::dict("layer_name"_a = name, "layer_order"_a = order, "via_num"_a = count,
                                 "via_ratio"_a = ratio(count, layer_vias)));
    }
  }
  result["Layers"] = py::dict("num_layers"_a = layers.size(), "num_layers_routing"_a = routing_layers.size(),
                              "num_layers_cut"_a = cut_layers.size(), "routing_layers"_a = routing_layers, "cut_layers"_a = cut_layers);
}

py::dict reportSummary(Database& database)
{
  using namespace py::literals;
  const auto& session = database.session();
  const auto freeze = session.design().freezeReads();
  const PhysicalDesignService physical(session.context());
  const auto dbu = physical.hasDesignInfo() ? physical.databaseUnitsPerMicron() : 0;
  const auto microns = [dbu](double value) { return dbu > 0 ? value / dbu : 0.0; };
  const auto die = physical.hasDieArea() ? physical.dieBounds() : Rect{};
  const bool has_core = physical.hasCoreArea() || session.design().floorplanStorage().rowCount() != 0;
  const auto core = has_core ? physical.coreBounds() : Rect{};
  const auto die_area = microns(microns(die.area()));
  const auto core_area = microns(microns(core.area()));
  enum Category { kTotal, kMacros, kLogic, kPads, kClock };
  std::array<InstanceMetrics, 5> metrics;
  double functional_area = 0.0;
  physical.forEachInstance([&](auto, const DesignInstance& instance, auto terms) {
    using Type = LibraryCellMasterType;
    const auto& master = physical.master(instance.master);
    const auto area = microns(master.width) * microns(master.height);
    const auto add = [&](Category category) {
      auto& metric = metrics[category];
      ++metric.count;
      metric.pins += terms.size();
      metric.area += area;
    };
    add(kTotal);
    const bool filler = instance.source == DesignInstanceSource::kDist || master.core_filler || master.pad_filler
                        || master.type == Type::kCoreSpacer || master.type == Type::kPadSpacer;
    if (!filler) functional_area += area;
    if (master.type >= Type::kBlock && master.type <= Type::kBlockSoft) {
      add(kMacros);
    } else if (master.type >= Type::kPad && master.type <= Type::kPadAreaIo) {
      if (!filler) add(kPads);
    } else if (!filler) {
      add(kLogic);
    }
    for (const auto term : terms) {
      const auto& pin = physical.instanceTerm(term);
      if (pin.net && session.design().netlistStorage().net(pin.net).use == DesignSignalUse::kClock) {
        add(kClock);
        break;
      }
    }
  });
  const auto& total = metrics[kTotal];
  py::dict instances;
  const std::array categories{"total", "macros", "logic", "iopads", "clock"};
  for (size_t i = 0; i < metrics.size(); ++i) {
    const auto& value = metrics[i];
    instances[categories[i]] = py::dict("num"_a = value.count, "num_ratio"_a = ratio(value.count, total.count),
                                        "area"_a = value.area, "area_ratio"_a = ratio(value.area, total.area),
                                        "core_usage"_a = ratio(value.area, core_area), "die_usage"_a = ratio(value.area, die_area),
                                        "pin_num"_a = value.pins, "pin_ratio"_a = ratio(value.pins, total.pins));
  }
  const auto& netlist = session.design().netlistStorage();
  py::dict result;
  result["Design Information"] = py::dict("design_name"_a = physical.hasDesignInfo() ? physical.designInfo().name : "",
                                          "design_version"_a = "5.8", "eda_tool"_a = "ecc");
  result["Design Layout"] = py::dict("design_dbu"_a = dbu, "die_area"_a = die_area, "core_area"_a = core_area,
                                     "die_bounding_width"_a = microns(die.width()), "die_bounding_height"_a = microns(die.height()),
                                     "core_bounding_width"_a = microns(core.width()), "core_bounding_height"_a = microns(core.height()),
                                     "die_usage"_a = ratio(functional_area, die_area), "core_usage"_a = ratio(functional_area, core_area));
  result["Design Statis"] = py::dict("num_instances"_a = total.count, "num_iopins"_a = netlist.ioPinCount(),
                                     "num_nets"_a = netlist.regularNets().size(), "num_pdn"_a = netlist.specialNets().size());
  result["Instances"] = std::move(instances);
  appendRoutingSummary(result, session, dbu);
  return result;
}

py::dict placementEval(Database& database)
{
  using namespace py::literals;
  const auto& session = database.session();
  const auto freeze = session.design().freezeReads();
  const PhysicalDesignService physical(session.context());
  int64_t hpwl = 0;
  uint64_t placed = 0;
  uint64_t unplaced = 0;
  physical.forEachInstance([&](auto id, const auto&, auto) { physical.isPlaced(id) ? ++placed : ++unplaced; });
  physical.forEachRegularNet([&](auto id, const DesignNet& net) {
    if (net.use == DesignSignalUse::kPower || net.use == DesignSignalUse::kGround) return;
    std::optional<Rect> bounds;
    const auto add = [&](Point p) {
      const Rect point{p.x, p.y, p.x, p.y};
      bounds = bounds ? bounds->united(point) : point;
    };
    physical.forEachNetPin(id, {
        [&](auto pin, const DesignInstancePin&, const DesignInstance& instance, const auto&) {
          if (instance.placement_status == DesignPlacementStatus::kUnplaced) return;
          add(adapters::pinCenter([&](const auto& visitor) { physical.forEachPlacedInstancePinGeometry(pin, visitor); }).value_or(instance.origin));
        },
        [&](auto pin, const DesignIoPin&) {
          if (const auto point = adapters::pinCenter([&](const auto& visitor) { physical.forEachIoPinGeometry(pin, visitor); })) add(*point);
        }});
    if (bounds) hpwl += bounds->width() + bounds->height();
  });
  const auto dbu = physical.hasDesignInfo() ? physical.databaseUnitsPerMicron() : 0;
  return py::dict("Wirelength"_a = py::dict("HPWL"_a = hpwl), "hpwl_dbu"_a = hpwl,
                  "hpwl_um"_a = dbu > 0 ? static_cast<double>(hpwl) / dbu : 0.0,
                  "placed_instances"_a = placed, "unplaced_instances"_a = unplaced);
}

struct OverflowStats
{
  int32_t max = 0;
  double top_average = 0.0;
  int64_t total = 0;
};

OverflowStats summarizeOverflow(std::vector<int32_t>& values)
{
  if (values.empty()) return {};
  const auto count = [&](std::size_t divisor) { return (values.size() - 1) / divisor + 1; };
  std::partial_sort(values.begin(), values.begin() + count(20), values.end(), std::greater<>{});
  const auto sum = [&](std::size_t size) { return std::accumulate(values.begin(), values.begin() + size, int64_t{0}); };
  // Match the historical feature map weighting for the top 0.5, 1, 2 and 5 percent.
  const double top = (0.4 * sum(count(200)) + 0.3 * sum(count(100)) + 0.2 * sum(count(50)) + 0.1 * sum(count(20))) / 4;
  return {values.front(), top, sum(values.size())};
}

py::dict evalMap(Database& database, const std::optional<Path>& json_path, const std::optional<Path>& work_dir, int threads)
{
  using namespace py::literals;
  auto& context = database.session().context();
  const auto revision = context.revision();
  auto result = placementEval(database);
  irt::EarlyRouteCongestionGrid grid;
  std::array<OverflowStats, 3> overflow;
  adapters::RudyUtilization utilization;
  {
    const py::gil_scoped_release release;
    grid = adapters::runNativeEarlyRoute(context, threads, "egr3D", "low", work_dir.value_or(Path{}), true);
    utilization = adapters::evaluateNativeRudy(context);
    if (revision != context.revision()) {
      throw std::runtime_error("database changed while evaluating placement and routing");
    }
    auto& horizontal = grid.reported_horizontal_overflow;
    auto& vertical = grid.reported_vertical_overflow;
    auto combined = horizontal;
    std::transform(combined.begin(), combined.end(), vertical.begin(), combined.begin(), std::plus<>{});
    overflow = {summarizeOverflow(horizontal), summarizeOverflow(vertical), summarizeOverflow(combined)};
  }
  const auto directions = [&](auto field) {
    return py::dict("horizontal"_a = overflow[0].*field, "vertical"_a = overflow[1].*field, "union"_a = overflow[2].*field);
  };
  const auto utilization_dict = [](const adapters::DirectionalUtilization& stats) {
    const auto values = [&](auto field) {
      return py::dict("horizontal"_a = stats.horizontal.*field, "vertical"_a = stats.vertical.*field, "union"_a = stats.combined.*field);
    };
    return py::dict("max"_a = values(&adapters::UtilizationStats::max),
                    "top_average"_a = values(&adapters::UtilizationStats::top_average));
  };
  result["Wirelength"]["GRWL"] = grid.wire_length_dbu;
  result["Congestion"] = py::dict("overflow"_a = py::dict("max"_a = directions(&OverflowStats::max),
      "top_average"_a = directions(&OverflowStats::top_average), "total"_a = directions(&OverflowStats::total)),
      "utilization"_a = py::dict("rudy"_a = utilization_dict(utilization.rudy), "lutrudy"_a = utilization_dict(utilization.lutrudy)));
  if (json_path && !json_path->empty()) {
    const auto serialized = py::module_::import("json").attr("dumps")(result).cast<std::string>();
    std::ofstream stream(*json_path);
    if (!(stream << serialized << '\n')) throw std::runtime_error("cannot write placement map: " + json_path->string());
  }
  return result;
}

}  // namespace

void bindDesignApi(py::module_& module, DatabaseClass& db)
{
  using namespace py::literals;
  module.attr("GDS_TRANSITIVE_LIBRARY_MERGE") = true;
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
      .def("replay_geometry", [](Database& database) {
        return ecc::replay::geometry(PhysicalDesignService{database.context()}).dump();
      })
      .def("report_summary", reportSummary)
      .def("placement_eval", placementEval)
      .def("eval_map", evalMap, "json_path"_a = py::none(), "work_dir"_a = py::none(), "threads"_a = 1)
      .def("write_binary", writeBinary, "path"_a, "domain"_a = "bundle", "codec"_a = "zstd", py::kw_only(),
           "include_render"_a = true, "include_overview"_a = true)
      .def("write_binary", writeLegacyBinary, "technology"_a, "library"_a, "design"_a)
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
