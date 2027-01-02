#include "PlaceoptSession.h"

#include <algorithm>
#include <any>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <limits>
#include <map>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <unordered_map>

#include "CTSAPI.hh"
#include "ClockTreeCollector.h"
#include "GeometryDeflater.h"
#include "GeometrySnapshotExporter.h"
#include "GeometrySnapshotV2.h"
#include "IdbBlockages.h"
#include "IdbCellMaster.h"
#include "IdbDesign.h"
#include "IdbDie.h"
#include "IdbGCellGrid.h"
#include "IdbInstance.h"
#include "IdbLayer.h"
#include "IdbLayerShape.h"
#include "IdbLayout.h"
#include "IdbNet.h"
#include "IdbObs.h"
#include "IdbPins.h"
#include "IdbRegion.h"
#include "IdbRegularWire.h"
#include "IdbRow.h"
#include "IdbSite.h"
#include "IdbSpecialNet.h"
#include "IdbSpecialWire.h"
#include "IdbTerm.h"
#include "IdbTrackGrid.h"
#include "IdbUnits.h"
#include "IdbViaMaster.h"
#include "IdbVias.h"
#include "RTInterface.hpp"
#include "STAInterface.hpp"
#include "StaConfigMap.h"
#include "idm.h"
#include "json_parser.h"

namespace ecc_placeopt_native {

namespace {

bool place_timing_active = false;
std::optional<PlaceTimingInputs> last_timing_inputs;

std::vector<std::string> to_strings(const std::vector<std::filesystem::path>& paths)
{
  std::vector<std::string> out;
  out.reserve(paths.size());
  for (const auto& path : paths) {
    if (!path.empty()) {
      out.push_back(path.string());
    }
  }
  return out;
}

}  // namespace

// Same order and conditions as python_interface::db_init (py_config.cpp).
bool initConfig(const DbPaths& paths)
{
  idm::DataConfig& config = dmInst->get_config();
  if (!paths.config.empty() && !config.initConfig(paths.config.string())) {
    return false;
  }
  if (!paths.output.empty()) {
    config.set_output_path(paths.output.string());
  }
  if (!paths.feature.empty()) {
    config.set_feature_path(paths.feature.string());
  }
  return true;
}

// The readers below match initTechLef/initLef/initDef/initVerilog in py_db.cpp.
bool initTechLef(const std::filesystem::path& tech_lef)
{
  const std::string path = tech_lef.string();
  dmInst->get_config().set_tech_lef_path(path);
  return dmInst->readLef(std::vector<std::string>{path}, true);
}

bool initLef(const std::vector<std::filesystem::path>& lefs)
{
  const std::vector<std::string> paths = to_strings(lefs);
  dmInst->get_config().set_lef_paths(paths);
  return dmInst->readLef(paths);
}

bool readDef(const std::filesystem::path& def)
{
  const std::string path = def.string();
  dmInst->get_config().set_def_path(path);
  return dmInst->readDef(path);
}

bool readVerilog(const std::filesystem::path& verilog, const std::string& top_module)
{
  const std::string path = verilog.string();
  dmInst->get_config().set_verilog_path(path);
  return dmInst->readVerilog(path, top_module);
}

python_interface::PlaceDB buildPlaceDB(const python_interface::PlaceDBOptions& options)
{
  return python_interface::PlaceDB::build(dmInst, options);
}

// ECCToolsModule._start_place_timing with ecc_py's lib_init, sdc_init,
// spef_init, init_sta, run_sta / prepare_timing_model and destroy_sta.
PlaceTimingSummary preparePlaceTiming(const PlaceTimingInputs& inputs)
{
  destroyPlaceTiming();
  if (inputs.timing_mode != "complete" && inputs.timing_mode != "model_only") {
    throw std::invalid_argument("timing_mode must be complete or model_only");
  }
  if (auto* design = dmInst->get_idb_design()) {
    design->canonicalizeNetNames();
  }
  const std::vector<std::string> libs = to_strings(inputs.lib_paths);
  const std::string sdc = inputs.sdc_path.string();
  const std::string spef = inputs.spef_path.string();
  if (libs.empty()) {
    throw std::invalid_argument("ECC placement timing requires at least one Liberty");
  }
  if (sdc.empty()) {
    throw std::invalid_argument("ECC placement timing requires an SDC path");
  }
  // lib_init(lib_paths=...) leaves thread_number unset.
  dmInst->get_config().set_lib_paths(libs);
  if (!dmInst->readLib(libs)) {
    throw std::runtime_error("ECC placement timing Liberty initialization failed");
  }
  dmInst->get_config().set_sdc_path(sdc);
  if (!inputs.rcx_config.empty()) {
    throw std::runtime_error("ecc-placeopt: placement timing RCX extraction is not migrated yet");
  }
  if (!spef.empty()) {
    dmInst->get_config().set_spef_path(spef);
    if (!dmInst->readSpef(spef)) {
      throw std::runtime_error("ECC placement timing SPEF initialization failed");
    }
  }
  if (inputs.thread_number <= 0) {
    throw std::invalid_argument("placement timing thread_number must be positive");
  }
  if (inputs.max_paths <= 0) {
    throw std::invalid_argument("placement timing max_paths must be positive");
  }
  std::map<std::string, std::string> config_dict{
      {"-output_timing_reports", "0"},
      {"-output_timing_features", "0"},
      {"-timing_path_limit", std::to_string(inputs.max_paths)},
      {"-max_paths", std::to_string(inputs.max_paths)},
      {"-thread_number", std::to_string(inputs.thread_number)},
  };
  if (!inputs.work_dir.empty()) {
    config_dict["-temp_directory_path"] = inputs.work_dir.string();
  }
  std::map<std::string, std::any> config_map;
  if (!inputs.config.empty() && !python_interface::initStaConfigMapByJSON(inputs.config.string(), config_map)) {
    throw std::runtime_error("ECC placement timing STA initialization failed");
  }
  python_interface::initStaConfigMapByDict(config_dict, config_map);
  try {
    if (!STAI.initSTA(config_map)) {
      throw std::runtime_error("ECC placement timing STA initialization failed");
    }
    if (inputs.timing_mode == "complete") {
      STAI.runSTA();
    } else {
      STAI.prepareTimingModel();
    }
  } catch (...) {
    STAI.destroySTA();
    throw;
  }
  place_timing_active = true;
  last_timing_inputs = inputs;
  return {inputs.timing_mode, libs.size(), sdc, spef, spef.empty() ? "none" : "spef"};
}

void destroyPlaceTiming()
{
  if (!place_timing_active) {
    return;
  }
  place_timing_active = false;
  STAI.destroySTA();
}

bool placeTimingActive()
{
  return place_timing_active;
}

python_interface::PlaceDBTiming buildPlaceDBTiming(const python_interface::PlaceDB& geometry, bool model_only, bool include_min)
{
  if (!place_timing_active) {
    throw std::runtime_error("placement timing export requires an active timing session");
  }
  const auto snapshot = model_only ? STAI.exportTimingModel(include_min) : STAI.exportTimingData();
  return python_interface::PlaceDBTiming::build(snapshot, geometry, dmInst);
}

python_interface::PlaceDBRoutability buildPlaceDBRoutability(const python_interface::PlaceDB& geometry, int num_routing_grids_x,
                                                             int num_routing_grids_y)
{
  return python_interface::PlaceDBRoutability::build(dmInst, geometry, num_routing_grids_x, num_routing_grids_y);
}

void writePlacementBack(const std::vector<double>& x, const std::vector<double>& y)
{
  // As ecc_py.write_placement_back: movable nodes precede fixed ones.
  const auto len = std::min(x.size(), y.size());
  dmInst->write_placement_back(x.data(), y.data(), len);
}

void writePlacementBack(const std::vector<float>& x, const std::vector<float>& y)
{
  const auto len = std::min(x.size(), y.size());
  std::vector<double> xd(len);
  std::vector<double> yd(len);
  for (std::size_t i = 0; i < len; ++i) {
    xd[i] = static_cast<double>(x[i]);
    yd[i] = static_cast<double>(y[i]);
  }
  writePlacementBack(xd, yd);
}

void syncPlacementFromIdb(python_interface::PlaceDB& geometry)
{
  geometry.syncPlacementFromIdb(dmInst);
}

// Same checks and conversion as PyPlaceDB::writeMacroPlacementBack.
std::size_t writeMacroPlacementBack(const python_interface::PlaceDB& geometry, const std::vector<double>& movable_x,
                                    const std::vector<double>& movable_y)
{
  const auto num_movable_nodes = static_cast<std::ptrdiff_t>(geometry.num_nodes - geometry.num_terminals - geometry.num_terminal_NIs);
  if (movable_x.size() != movable_y.size() || static_cast<std::ptrdiff_t>(movable_x.size()) != num_movable_nodes) {
    throw std::invalid_argument("Macro placement writeback requires equal one-dimensional arrays for every movable node");
  }
  std::vector<idm::InstancePlacementUpdate> updates;
  updates.reserve(geometry.macro_writeback_candidates.size());
  for (const auto& candidate : geometry.macro_writeback_candidates) {
    if (candidate.node_id < 0 || candidate.node_id >= num_movable_nodes) {
      throw std::runtime_error("Frozen macro candidate is outside the movable node range");
    }
    const double candidate_x = movable_x[candidate.node_id];
    const double candidate_y = movable_y[candidate.node_id];
    if (!std::isfinite(candidate_x) || !std::isfinite(candidate_y)
        || candidate_x < static_cast<double>(std::numeric_limits<int32_t>::lowest())
        || candidate_x > static_cast<double>(std::numeric_limits<int32_t>::max())
        || candidate_y < static_cast<double>(std::numeric_limits<int32_t>::lowest())
        || candidate_y > static_cast<double>(std::numeric_limits<int32_t>::max())) {
      throw std::invalid_argument("Macro placement writeback coordinates must be finite int32-compatible values");
    }
    updates.push_back({candidate.instance_name, candidate.instance_id, static_cast<int32_t>(candidate_x),
                       static_cast<int32_t>(candidate_y), candidate.orient});
  }
  return dmInst->write_selected_placement_back(updates);
}

std::size_t writeMacroPlacementBack(const python_interface::PlaceDB& geometry, const std::vector<float>& movable_x,
                                    const std::vector<float>& movable_y)
{
  std::vector<double> xd(movable_x.size());
  std::vector<double> yd(movable_y.size());
  for (std::size_t i = 0; i < movable_x.size(); ++i) {
    xd[i] = static_cast<double>(movable_x[i]);
  }
  for (std::size_t i = 0; i < movable_y.size(); ++i) {
    yd[i] = static_cast<double>(movable_y[i]);
  }
  return writeMacroPlacementBack(geometry, xd, yd);
}

python_interface::SizingSummary applySizing(const python_interface::PlaceDB& geometry, const std::vector<int>& cell_ids,
                                            const std::vector<std::string>& target_master_names)
{
  return python_interface::applySizing(dmInst, geometry.node_names, cell_ids, target_master_names, nullptr);
}

python_interface::SizingSummary applySizing(python_interface::PlaceDB& geometry, const std::vector<int>& cell_ids,
                                            const std::vector<std::string>& target_master_names)
{
  return python_interface::applySizing(dmInst, geometry.node_names, cell_ids, target_master_names, &geometry);
}

python_interface::BufferSummary applyBufferActions(const std::vector<python_interface::BufferAction>& actions)
{
  return python_interface::applyBufferActions(dmInst, actions);
}

python_interface::BufferRemovalSummary applyBufferRemovals(const std::vector<python_interface::BufferRemovalAction>& actions)
{
  return python_interface::applyBufferRemovals(dmInst, actions);
}

bool saveDef(const std::filesystem::path& def)
{
  if (auto* design = dmInst->get_idb_design()) {
    design->canonicalizeNetNames();
  }
  return dmInst->saveDef(def.string());
}

bool saveNetlist(const std::filesystem::path& verilog, std::set<std::string> exclude_cell_names)
{
  if (auto* design = dmInst->get_idb_design()) {
    design->canonicalizeNetNames();
  }
  // ECCToolsModule.verilog_save -> saveNetList(..., is_add_space_for_escape_name=false)
  dmInst->saveVerilog(verilog.string(), std::move(exclude_cell_names), false);
  return true;
}

bool saveMacroTcl(const std::filesystem::path& tcl)
{
  return dmInst->saveMacroTCL(tcl.string());
}

bool hasActiveDesign()
{
  return dmInst && dmInst->get_idb_design() && dmInst->get_idb_layout();
}

std::size_t pruneEmptyPowerGroundStubNets()
{
  auto* design = dmInst ? dmInst->get_idb_design() : nullptr;
  if (!design || !design->get_net_list() || !design->get_special_net_list()) return 0;

  std::vector<std::string> names;
  for (auto* net : design->get_net_list()->get_net_list()) {
    if (!net || !net->is_pdn() || net->get_pin_number() != 0) continue;
    const auto& wires = net->wires();
    if (std::any_of(wires.begin(), wires.end(), [](auto* wire) { return wire && wire->get_num() != 0; })
        || net->has_special_wires() || !net->get_special_pin_patterns().empty()) {
      continue;
    }
    auto* special = design->get_special_net_list()->find_net(net->get_net_name());
    if (special && (special->is_vdd() || special->is_vss())) names.push_back(net->get_net_name());
  }
  // Removal may invalidate the net list being inspected.
  std::size_t pruned = 0;
  for (const auto& name : names) {
    if (design->removeNetSafe(name)) ++pruned;
  }
  return pruned;
}

namespace {

uint32_t designDbu()
{
  auto* design = dmInst->get_idb_design();
  auto* layout = dmInst->get_idb_layout();
  if (design && design->get_units() && design->get_units()->get_micron_dbu() > 0) return design->get_units()->get_micron_dbu();
  return layout && layout->get_units() ? layout->get_units()->get_micron_dbu() : 0;
}

RectDbu rectDbu(idb::IdbRect* rect)
{
  return {rect->get_low_x(), rect->get_low_y(), rect->get_high_x(), rect->get_high_y()};
}

int defOrient(idb::IdbOrient orient)
{
  using enum idb::IdbOrient;
  switch (orient) {
    case kN_R0: return 0;
    case kW_R90: return 1;
    case kS_R180: return 2;
    case kE_R270: return 3;
    case kFN_MY: return 4;
    case kFW_MX90: return 5;
    case kFS_MX: return 6;
    case kFE_MY90: return 7;
    default: return -1;
  }
}

PlacementStatus placementStatus(idb::IdbPlacementStatus status)
{
  switch (status) {
    case idb::IdbPlacementStatus::kPlaced: return PlacementStatus::kPlaced;
    case idb::IdbPlacementStatus::kFixed: return PlacementStatus::kFixed;
    case idb::IdbPlacementStatus::kCover: return PlacementStatus::kCover;
    default: return PlacementStatus::kUnplaced;
  }
}

template <class Routing, class Placement>
void visitBlockages(idb::IdbDesign& design, Routing routing, Placement placement)
{
  using Type = idb::IdbBlockage::IdbBlockageType;
  if (!design.get_blockage_list()) return;
  for (auto* blockage : design.get_blockage_list()->get_blockage_list()) {
    if (!blockage) continue;
    if (blockage->get_type() == Type::kRoutingBlockage) {
      auto* route = dynamic_cast<idb::IdbRoutingBlockage*>(blockage);
      if (!route) continue;
      const auto name = route->get_layer_name();
      for (auto* rect : route->get_rect_list()) {
        if (rect) routing(name, rectDbu(rect));
      }
    } else if (blockage->get_type() == Type::kPlacementBlockage) {
      if (auto* place = dynamic_cast<idb::IdbPlacementBlockage*>(blockage)) {
        for (auto* rect : place->get_rect_list()) {
          if (rect) placement(rectDbu(rect));
        }
      }
    }
  }
}

template <class Visit>
void visitSpecialSegments(idb::IdbSpecialNet& net, Visit visit)
{
  if (!net.get_wire_list()) return;
  for (auto* wire : net.get_wire_list()->get_wire_list()) {
    if (!wire) continue;
    for (auto* segment : wire->segments()) {
      if (segment) visit(*segment);
    }
  }
}

// Fixed-metal estimation supplies a minimum half-width. Routing keeps the DEF width, including zero-width rails.
template <class Emit>
void visitSpecialRects(idb::IdbSpecialWireSegment& seg, int32_t half_width, Emit emit)
{
  if (seg.is_rect()) {
    if (auto* rect = seg.get_delta_rect()) {
      const auto box = rectDbu(rect);
      emit(box, box.ly == box.hy, box.ly);
    }
    return;
  }
  const auto& pts = seg.get_point_list();
  for (std::size_t i = 1; i < pts.size(); ++i) {
    auto* from = pts[i - 1];
    auto* to = pts[i];
    if (!from || !to) continue;
    const int32_t fx = from->get_x(), fy = from->get_y();
    const int32_t tx = to->get_x(), ty = to->get_y();
    const int32_t fz = seg.get_point_ext(from).value_or(-1);
    const int32_t tz = seg.get_point_ext(to).value_or(-1);
    const int32_t e0 = fz == -1 ? 0 : fz;
    const int32_t e1 = tz == -1 ? 0 : tz;
    if (fy == ty && fx != tx) {
      emit(RectDbu{fx < tx ? fx - e0 : tx - e1, fy - half_width, fx < tx ? tx + e1 : fx + e0, fy + half_width}, true, fy);
    } else if (fx == tx && fy != ty) {
      emit(RectDbu{fx - half_width, fy < ty ? fy - e0 : ty - e1, fx + half_width, fy < ty ? ty + e1 : fy + e0}, false, fy);
    }
  }
}

std::string upperName(std::string name)
{
  for (char& c : name) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
  return name;
}

}  // namespace

std::vector<LayerFixedMetalRects> queryFixedMetalRectsByLayer()
{
  std::vector<LayerFixedMetalRects> result;
  if (!hasActiveDesign()) return result;
  auto* layers = dmInst->get_idb_layout()->get_layers();
  if (!layers) return result;
  struct LayerInfo
  {
    std::size_t index;
    int32_t width;
  };
  std::unordered_map<std::string, LayerInfo> by_name;
  for (auto* layer : layers->get_routing_layers()) {
    auto* rl = dynamic_cast<idb::IdbLayerRouting*>(layer);
    if (!rl) continue;
    by_name[upperName(rl->get_name())] = {result.size(), rl->get_width() > 0 ? rl->get_width() : rl->get_min_width()};
    result.push_back({rl->get_name(), {}});
  }
  const auto add = [&](std::size_t index, RectDbu box) {
    if (box.lx < box.hx && box.ly < box.hy) result[index].rects.push_back(box);
  };
  auto* design = dmInst->get_idb_design();
  visitBlockages(*design, [&](const std::string& layer, RectDbu box) {
    if (auto it = by_name.find(upperName(layer)); it != by_name.end()) add(it->second.index, box);
  }, [](RectDbu) {});
  if (auto* nets = design->get_special_net_list()) {
    for (auto* net : nets->get_net_list()) {
      if (!net) continue;
      visitSpecialSegments(*net, [&](idb::IdbSpecialWireSegment& seg) {
        if (!seg.get_layer()) return;
        auto it = by_name.find(upperName(seg.get_layer()->get_name()));
        if (it == by_name.end()) return;
        const auto [index, width] = it->second;
        const int32_t w = seg.get_route_width() > 0 ? seg.get_route_width() : std::max<int32_t>(2, width);
        visitSpecialRects(seg, std::max<int32_t>(1, w / 2), [&](RectDbu box, bool, int32_t) { add(index, box); });
      });
    }
  }
  return result;
}

namespace {

void collectLayers(idb::IdbLayout& layout, RoutingResourceSnapshot& out)
{
  if (!layout.get_layers()) return;
  for (auto* layer : layout.get_layers()->get_routing_layers()) {
    if (!layer) continue;
    auto& item = out.routing_layers.emplace_back();
    item.name = layer->get_name();
    item.is_horizontal = out.routing_layers.size() % 2 == 1;
    auto* rl = dynamic_cast<idb::IdbLayerRouting*>(layer);
    if (!rl) continue;
    const auto direction = rl->get_direction();
    item.has_explicit_direction = direction == idb::IdbLayerDirection::kHorizontal || direction == idb::IdbLayerDirection::kVertical;
    if (item.has_explicit_direction) item.is_horizontal = direction == idb::IdbLayerDirection::kHorizontal;
    item.pitch_x_dbu = rl->get_pitch_x();
    item.pitch_y_dbu = rl->get_pitch_y();
    item.width_dbu = rl->get_width();
    item.min_width_dbu = rl->get_min_width();
    int32_t pitch = rl->is_vertical() ? item.pitch_x_dbu : item.pitch_y_dbu;
    if (pitch <= 0) pitch = std::max(item.pitch_x_dbu, item.pitch_y_dbu);
    if (pitch <= 0) pitch = static_cast<int32_t>(std::lround(0.2 * out.dbu_per_micron));
    int32_t width = item.width_dbu > 0 ? item.width_dbu : item.min_width_dbu;
    if (width <= 0) width = pitch / 2;
    item.default_spacing_dbu = std::max(pitch - width, 0);
    if (auto* spacings = rl->get_spacing_list()) {
      for (auto* spacing : spacings->get_spacing_list()) {
        if (!spacing) continue;
        if (spacing->get_eol_width() > 0) {
          item.eol_spacing_dbu = std::max(item.eol_spacing_dbu, spacing->get_min_spacing());
          item.eol_width_dbu = std::max(item.eol_width_dbu, spacing->get_eol_width());
        } else if (spacing->get_min_spacing() > 0) {
          item.default_spacing_dbu = spacing->get_min_spacing();
        }
      }
    }
    item.eol_spacing_dbu = std::max(item.default_spacing_dbu, item.eol_spacing_dbu);
    if (auto table = rl->get_spacing_table(); table && table->is_parallel()) {
      if (auto parallel = table->get_parallel()) {
        item.prl_widths_dbu = parallel->get_width_list();
        item.prl_table_dbu = parallel->get_spacing_table();
      }
    }
  }
}

void collectGrids(idb::IdbLayout& layout, RoutingResourceSnapshot& out)
{
  using enum idb::IdbTrackDirection;
  if (auto* rows = layout.get_rows()) {
    for (auto* row : rows->get_row_list()) {
      if (!row || !row->get_site() || !row->get_original_coordinate()) continue;
      auto* site = row->get_site();
      auto* orig = row->get_original_coordinate();
      out.rows.push_back({row->get_name(), site->get_name(), orig->get_x(), orig->get_y(), row->get_row_num_x(),
                          row->get_row_num_y(), defOrient(site->get_orient()), row->get_step_x(), row->get_step_y()});
    }
  }
  if (auto* grids = layout.get_track_grid_list()) {
    for (auto* grid : grids->get_track_grid_list()) {
      if (!grid || !grid->get_track()) continue;
      auto* track = grid->get_track();
      auto& item = out.track_grids.emplace_back();
      if (track->get_direction() == kDirectionX) item.direction = 'v';
      if (track->get_direction() == kDirectionY) item.direction = 'h';
      item.start = track->get_start();
      item.count = grid->get_track_num();
      item.step = track->get_pitch();
      for (auto* layer : grid->get_layer_list()) {
        if (layer) item.layer_names.push_back(layer->get_name());
      }
    }
  }
  if (auto* grids = layout.get_gcell_grid_list()) {
    for (auto* grid : grids->get_gcell_grid_list()) {
      if (!grid || (grid->get_direction() != kDirectionX && grid->get_direction() != kDirectionY)) continue;
      out.gcell_grids.push_back({grid->get_direction() == kDirectionX, grid->get_start(), grid->get_num(), grid->get_space()});
    }
  }
}

void appendLayerRects(std::vector<LayerRectSnapshot>& rects, const std::string& name, const std::vector<idb::IdbRect*>& source)
{
  for (auto* rect : source) {
    if (rect) rects.push_back({name, rectDbu(rect)});
  }
}

void collectVias(idb::IdbDesign& design, RoutingResourceSnapshot& out)
{
  if (!design.get_via_list()) return;
  for (auto* via : design.get_via_list()->get_via_list()) {
    if (!via || !via->get_instance()) continue;
    auto* master = via->get_instance();
    auto& item = out.vias.emplace_back();
    item.name = via->get_name();
    item.is_generate = master->is_generate();
    if (item.is_generate) {
      auto* gen = master->get_master_generate();
      if (!gen) continue;
      item.rule_name = gen->get_rule_name();
      item.cut_size_x = gen->get_cut_size_x();
      item.cut_size_y = gen->get_cut_size_y();
      item.cut_spacing_x = gen->get_cut_spcing_x();
      item.cut_spacing_y = gen->get_cut_spcing_y();
      item.bot_enclosure_x = gen->get_enclosure_bottom_x();
      item.bot_enclosure_y = gen->get_enclosure_bottom_y();
      item.top_enclosure_x = gen->get_enclosure_top_x();
      item.top_enclosure_y = gen->get_enclosure_top_y();
      if (gen->get_layer_bottom()) item.bot_layer = gen->get_layer_bottom()->get_name();
      if (gen->get_layer_cut()) item.cut_layer = gen->get_layer_cut()->get_name();
      if (gen->get_layer_top()) item.top_layer = gen->get_layer_top()->get_name();
      item.cut_rows = gen->get_cut_rows();
      item.cut_cols = gen->get_cut_cols();
    } else {
      for (auto* fixed : master->get_master_fixed_list()) {
        if (fixed && fixed->get_layer()) appendLayerRects(item.fixed_rects, fixed->get_layer()->get_name(), fixed->get_rect_list());
      }
    }
  }
}

void appendShape(std::vector<LayerRectSnapshot>& rects, idb::IdbLayerShape* shape)
{
  if (shape && shape->get_layer()) appendLayerRects(rects, shape->get_layer()->get_name(), shape->get_rect_list());
}

MasterObsSnapshot collectMaster(idb::IdbCellMaster& master)
{
  MasterObsSnapshot item;
  item.name = master.get_name();
  item.width = master.get_width();
  item.height = master.get_height();
  item.origin_x = master.get_origin_x();
  item.origin_y = master.get_origin_y();
  item.is_core_or_block = master.is_core() || master.is_block();
  for (auto* obs : master.get_obs_list()) {
    if (!obs) continue;
    for (auto* layer : obs->get_obs_layer_list()) {
      if (layer) appendShape(item.obs_and_pin_rects, layer->get_shape());
    }
  }
  for (auto* term : master.get_term_list()) {
    if (!term || term->get_name() == "VBB" || term->get_name() == "VPP") continue;
    for (auto* port : term->get_port_list()) {
      if (!port) continue;
      for (auto* shape : port->get_layer_shape()) appendShape(item.obs_and_pin_rects, shape);
    }
  }
  return item;
}

void collectInstances(idb::IdbDesign& design, RoutingResourceSnapshot& out)
{
  if (!design.get_instance_list()) return;
  std::unordered_map<idb::IdbCellMaster*, int32_t> indices;
  const auto& instances = design.get_instance_list()->get_instance_list();
  out.instances.reserve(instances.size());
  for (auto* inst : instances) {
    if (!inst) continue;
    auto& item = out.instances.emplace_back();
    item.name = inst->get_name();
    if (auto* master = inst->get_cell_master()) {
      auto [it, inserted] = indices.try_emplace(master, static_cast<int32_t>(out.masters.size()));
      if (inserted) out.masters.push_back(collectMaster(*master));
      item.master_index = it->second;
      item.master_name = out.masters[item.master_index].name;
    }
    item.orient_def = defOrient(inst->get_orient());
    item.status = placementStatus(inst->get_status());
    if (auto* coord = inst->get_coordinate()) {
      item.has_coordinate = true;
      item.x = coord->get_x();
      item.y = coord->get_y();
    }
    if (inst->get_region()) item.region_name = inst->get_region()->get_name();
  }
}

bool specialOrPg(idb::IdbPin& pin)
{
  auto* term = pin.get_term();
  return pin.is_special_net_pin() || term->is_special_net() || term->is_power() || term->is_ground() || term->is_pdn();
}

IoPinSnapshot collectIoPin(idb::IdbPin& pin)
{
  auto* term = pin.get_term();
  IoPinSnapshot item;
  item.pin_name = pin.get_pin_name();
  item.net_name = pin.get_net_name();
  if (item.net_name.empty() && pin.get_net()) item.net_name = pin.get_net()->get_net_name();
  if (term->get_direction() == idb::IdbConnectDirection::kInput) item.xplace_direction = 'o';
  if (term->get_direction() == idb::IdbConnectDirection::kOutput) item.xplace_direction = 'i';
  item.is_special_or_pg = specialOrPg(pin);
  item.is_port_exist = term->is_port_exist();
  item.term_status = placementStatus(term->get_placement_status());
  item.term_placed = term->is_placed();
  item.orient_def = defOrient(pin.get_orient());
  if (auto* loc = pin.get_cached_location()) {
    item.has_location = true;
    item.loc_x = loc->get_x();
    item.loc_y = loc->get_y();
  }
  for (auto* port : term->get_port_list()) {
    if (!port) continue;
    auto& p = item.ports.emplace_back();
    p.placed = port->is_placed();
    p.status = placementStatus(port->get_placement_status());
    p.orient_def = defOrient(port->get_orient());
    if (auto* coord = port->get_coordinate()) {
      p.has_coordinate = true;
      p.x = coord->get_x();
      p.y = coord->get_y();
    }
    for (auto* shape : port->get_layer_shape()) appendShape(p.shapes, shape);
  }
  return item;
}

SpecialNetSnapshot collectSpecialNet(idb::IdbSpecialNet& net)
{
  SpecialNetSnapshot item;
  item.name = net.get_net_name();
  item.type = net.is_vdd() ? 'p' : net.is_vss() ? 'g' : 'x';
  visitSpecialSegments(net, [&](idb::IdbSpecialWireSegment& seg) {
    if (auto* layer = seg.get_layer()) {
      visitSpecialRects(seg, seg.get_route_width() / 2, [&](RectDbu box, bool horizontal, int32_t y) {
        item.rects.push_back({layer->get_name(), box, horizontal, y});
      });
    }
    const auto& pts = seg.get_point_list();
    if (seg.is_via() && seg.get_via() && !pts.empty() && pts.back()) {
      item.vias.push_back({seg.get_via()->get_name(), pts.back()->get_x(), pts.back()->get_y()});
    }
  });
  return item;
}

RegularNetSnapshot collectRegularNet(idb::IdbNet& net)
{
  RegularNetSnapshot item;
  item.name = net.get_net_name();
  switch (net.get_connect_type()) {
    case idb::IdbConnectType::kPower: item.connect_type = 'p'; break;
    case idb::IdbConnectType::kGround: item.connect_type = 'g'; break;
    case idb::IdbConnectType::kSignal: item.connect_type = 's'; break;
    case idb::IdbConnectType::kClock: item.connect_type = 'c'; break;
    default: item.connect_type = 'x'; break;
  }
  for (auto* pin : net.io_pins()) {
    if (pin) item.io_pin_names.push_back(pin->get_pin_name());
  }
  if (auto* pins = net.get_instance_pin_list()) {
    for (auto* pin : pins->get_pin_list()) {
      if (!pin || !pin->get_instance()) continue;
      if (auto* term = pin->get_term(); term && (term->is_power() || term->is_ground())) continue;
      item.inst_pins.emplace_back(pin->get_instance()->get_name(), pin->get_pin_name());
    }
  }
  for (auto* wire : net.wires()) {
    if (!wire) continue;
    for (auto* seg : wire->segments()) {
      if (!seg || !seg->get_layer()) continue;
      const auto& pts = seg->get_point_list();
      for (std::size_t i = 1; i < pts.size(); ++i) {
        auto* from = pts[i - 1];
        auto* to = pts[i];
        if (!from || !to) continue;
        item.wires.push_back({seg->get_layer()->get_name(), from->get_x(), from->get_y(), seg->get_point_ext(from).value_or(0),
                              to->get_x(), to->get_y(), seg->get_point_ext(to).value_or(-1)});
      }
    }
  }
  return item;
}

}  // namespace

RoutingResourceSnapshot queryRoutingResourceSnapshot()
{
  RoutingResourceSnapshot out;
  if (!hasActiveDesign()) return out;
  auto& design = *dmInst->get_idb_design();
  auto& layout = *dmInst->get_idb_layout();
  out.valid = true;
  out.dbu_per_micron = designDbu();
  out.design_name = design.get_design_name();
  if (auto* die = layout.get_die()) {
    out.has_die = true;
    out.die = {die->get_llx(), die->get_lly(), die->get_urx(), die->get_ury()};
  }
  collectLayers(layout, out);
  collectGrids(layout, out);
  collectVias(design, out);
  if (auto* regions = design.get_region_list()) {
    for (auto* region : regions->get_region_list()) {
      if (!region) continue;
      auto& item = out.regions.emplace_back();
      item.name = region->get_name();
      item.is_guide = region->get_type() == idb::IdbRegionType::kGuide;
      for (auto* rect : region->get_boundary()) {
        if (rect) item.rects.push_back(rectDbu(rect));
      }
    }
  }
  collectInstances(design, out);
  if (auto* pins = design.get_io_pin_list()) {
    for (auto* pin : pins->get_pin_list()) {
      if (pin && pin->get_term()) out.io_pins.push_back(collectIoPin(*pin));
    }
  }
  visitBlockages(design, [&](const std::string& name, RectDbu box) { out.routing_blockages.push_back({name, box}); },
                 [&](RectDbu box) { out.placement_blockages.push_back(box); });
  if (auto* nets = design.get_special_net_list()) {
    for (auto* net : nets->get_net_list()) {
      if (net) out.special_nets.push_back(collectSpecialNet(*net));
    }
  }
  if (auto* nets = design.get_net_list()) {
    out.regular_nets.reserve(nets->get_net_list().size());
    for (auto* net : nets->get_net_list()) {
      if (net) out.regular_nets.push_back(collectRegularNet(*net));
    }
  }
  return out;
}

namespace {

using IoPinMap = std::unordered_map<std::string_view, idb::IdbPin*>;

IoPinMap ioPinMap(idb::IdbDesign& design)
{
  IoPinMap pins;
  if (auto* list = design.get_io_pin_list()) {
    pins.reserve(list->get_pin_list().size());
    for (auto* pin : list->get_pin_list()) {
      if (pin) pins.emplace(pin->get_pin_name(), pin);
    }
  }
  return pins;
}

bool movableIoPin(idb::IdbPin& pin)
{
  auto* term = pin.get_term();
  if (!term || specialOrPg(pin)) return false;
  const auto& ports = term->get_port_list();
  if (ports.size() != 1 || !ports.front()) return false;
  if (term->is_port_exist()) {
    return ports.front()->get_placement_status() == idb::IdbPlacementStatus::kPlaced && ports.front()->get_coordinate();
  }
  return term->get_placement_status() == idb::IdbPlacementStatus::kPlaced && pin.get_cached_location();
}

struct IoSlot
{
  idb::IdbCoordinate<int32_t> location;
  idb::IdbOrient orient;
  idb::IdbCoordinate<int32_t> port_avg, term_avg, pin_avg;
  RectDbu port_box, term_box, pin_box;
  std::vector<idb::IdbLayerShape> shapes;
};

IoSlot captureSlot(idb::IdbPin& pin)
{
  auto* term = pin.get_term();
  auto* port = term->get_port_list().front();
  const bool explicit_port = term->is_port_exist();
  IoSlot slot{explicit_port ? *port->get_coordinate() : *pin.get_location(),
              explicit_port ? port->get_orient() : pin.get_orient(),
              *port->get_io_average_coordinate(), term->get_average_position(), *pin.get_average_coordinate(),
              rectDbu(port->get_io_bounding_box()), rectDbu(term->get_bounding_box()), rectDbu(pin.get_bounding_box()), {}};
  // IdbLayerShape's copy constructor deep-copies all rectangles.
  slot.shapes.reserve(port->get_layer_shape().size());
  for (auto* shape : port->get_layer_shape()) {
    if (shape) slot.shapes.emplace_back(*shape);
  }
  return slot;
}

void applySlot(idb::IdbPin& pin, const IoSlot& slot)
{
  auto* term = pin.get_term();
  auto* port = term->get_port_list().front();
  pin.set_location(slot.location.get_x(), slot.location.get_y());
  pin.set_orient(slot.orient);
  port->set_coordinate(slot.location.get_x(), slot.location.get_y());
  port->set_orient(slot.orient);
  auto& shapes = port->get_layer_shape();
  while (shapes.size() > slot.shapes.size()) {
    delete shapes.back();
    shapes.pop_back();
  }
  while (shapes.size() < slot.shapes.size()) port->add_layer_shape();
  for (std::size_t i = 0; i < shapes.size(); ++i) {
    if (!shapes[i]) shapes[i] = new idb::IdbLayerShape();
    shapes[i]->clear();
    *shapes[i] = slot.shapes[i];
  }

  // Implicit ports and explicit pins may have no cached box in a freshly read DEF.
  const auto restore = [](idb::IdbRect* box, RectDbu saved) {
    if (saved.lx < saved.hx && saved.ly < saved.hy) box->set_rect(saved.lx, saved.ly, saved.hx, saved.hy);
  };
  port->set_io_bounding_box();
  restore(port->get_io_bounding_box(), slot.port_box);
  port->set_io_average_coordinate(slot.port_avg.get_x(), slot.port_avg.get_y());
  term->set_average_position(slot.term_avg.get_x(), slot.term_avg.get_y());
  term->set_bounding_box(slot.term_box.lx, slot.term_box.ly, slot.term_box.hx, slot.term_box.hy);
  pin.set_bounding_box();
  restore(pin.get_bounding_box(), slot.pin_box);
  pin.get_average_coordinate()->set_xy(slot.pin_avg.get_x(), slot.pin_avg.get_y());
}

}  // namespace

std::size_t permutePlacedIoPinSlots(const std::vector<std::pair<std::string, std::string>>& target_to_source_pin_names)
{
  if (!hasActiveDesign() || target_to_source_pin_names.empty()) return 0;
  const auto pins = ioPinMap(*dmInst->get_idb_design());
  std::vector<std::pair<idb::IdbPin*, IoSlot>> updates;
  updates.reserve(target_to_source_pin_names.size());
  for (const auto& [target, source] : target_to_source_pin_names) {
    auto dst = pins.find(target);
    auto src = pins.find(source);
    if (dst == pins.end() || src == pins.end() || dst == src) continue;
    if (!movableIoPin(*dst->second) || !movableIoPin(*src->second)) continue;
    if (dst->second->get_term()->is_port_exist() != src->second->get_term()->is_port_exist()) continue;
    updates.emplace_back(dst->second, captureSlot(*src->second));
  }
  for (const auto& [pin, slot] : updates) applySlot(*pin, slot);
  return updates.size();
}

namespace {

std::optional<CapturedClockTree> last_captured_clock_tree;

CapturedClockTree captureClockTree(const icts::CTSClockGraph& graph)
{
  CapturedClockTree tree;
  tree.timing_source = graph.timing_source;
  tree.arrival_reference = graph.arrival_reference;
  tree.clocks.reserve(graph.clocks.size());
  for (const auto& network : graph.clocks) {
    auto& clock = tree.clocks.emplace_back();
    clock.name = network.name;
    clock.net_name = network.net_name;
    clock.roots = network.roots;
    clock.timing_available = network.timing_available;
    clock.diagnostic = network.diagnostic;
    clock.nodes.reserve(network.nodes.size());
    for (const auto& n : network.nodes) {
      clock.nodes.push_back({n.id, n.name, n.instance_name, n.pin_name, n.master, n.kind, n.cell_role, n.x_dbu, n.y_dbu,
                             n.position_valid, n.sink, n.inactive, n.arrival_valid, n.slew_valid, n.arrival_ns, n.slew_ns, {}});
      auto& states = clock.nodes.back().timing_states;
      states.reserve(n.timing_states.size());
      for (const auto& s : n.timing_states) {
        states.push_back({s.analysis, s.source_edge, s.local_edge, s.predecessor, s.arrival_ns, s.slew_ns, s.arrival_valid, s.slew_valid});
      }
    }
    clock.edges.reserve(network.edges.size());
    for (const auto& e : network.edges) {
      clock.edges.push_back({e.from, e.to, e.cell_arc, e.negative_unate, e.net_name, e.cell_master});
    }
  }
  return tree;
}

}  // namespace

std::optional<CapturedClockTree> lastCapturedClockTree()
{
  return last_captured_clock_tree;
}

void clearCapturedClockTree()
{
  last_captured_clock_tree.reset();
}

bool reconcileClockTreeWithIdb(CapturedClockTree& tree)
{
  auto* design = dmInst ? dmInst->get_idb_design() : nullptr;
  if (!design) return false;
  std::unordered_map<std::string_view, idb::IdbInstance*> instances;
  if (auto* list = design->get_instance_list()) {
    instances.reserve(list->get_instance_list().size());
    for (auto* inst : list->get_instance_list()) {
      if (inst) instances.emplace(inst->get_name(), inst);
    }
  }
  const auto pins = ioPinMap(*design);
  for (auto& clock : tree.clocks) {
    std::unordered_map<uint64_t, const ClockTreeNode*> nodes;
    nodes.reserve(clock.nodes.size());
    for (auto& node : clock.nodes) {
      nodes.emplace(node.id, &node);
      node.position_valid = false;
      idb::IdbCoordinate<int32_t>* coord = nullptr;
      if (node.instance_name.empty()) {
        auto it = pins.find(node.pin_name);
        if (it != pins.end()) coord = it->second->get_location();
      } else {
        auto it = instances.find(node.instance_name);
        if (it == instances.end()) {
          node.inactive = true;
          continue;
        }
        auto* inst = it->second;
        if (auto* master = inst->get_cell_master()) node.master = master->get_name();
        if (!inst->is_placed() && !inst->is_fixed() && !inst->is_cover()) continue;
        // get_pin searches existing pins by name before trying the terminal name.
        auto* pin = inst->get_pin(node.pin_name);
        if (pin) coord = pin->get_average_coordinate();
      }
      if (coord && !coord->is_negative()) {
        node.x_dbu = coord->get_x();
        node.y_dbu = coord->get_y();
        node.position_valid = true;
      }
    }
    for (auto& edge : clock.edges) {
      if (!edge.cell_arc) continue;
      if (auto it = nodes.find(edge.from); it != nodes.end() && !it->second->master.empty()) edge.cell_master = it->second->master;
    }
  }
  return true;
}

NativeCtsResult runNativeCts(const std::filesystem::path& config_file, const std::filesystem::path& work_dir)
{
  NativeCtsResult res;
  clearCapturedClockTree();
  const bool had_sta = place_timing_active;
  const auto saved_inputs = last_timing_inputs;
  // iCTS runs native_sta_import internally and rejects an active iSTA singleton
  // (`ista_session_in_use`). Destroy iSTA before iCTS and rebuild it on the post-CTS
  // netlist afterwards so iECO TimingView re-attaches with all new CTS clock cells.
  if (had_sta) {
    destroyPlaceTiming();
  }
  try {
    const auto status = icts::CTSAPI::runCTS(config_file.string(), work_dir.string());
    res.ok = status.ok();
    res.message = status.message;
    if (res.ok) {
      const auto exported = icts::CTSAPI::outputClockGraph();
      if (exported.ok()) {
        res.clock_tree = captureClockTree(exported.graph);
        res.has_clock_tree = true;
        last_captured_clock_tree = res.clock_tree;
      }
    }
    icts::CTSAPI::destroyCTS();
  } catch (const std::exception& ex) {
    res.ok = false;
    res.message = ex.what();
    try {
      icts::CTSAPI::destroyCTS();
    } catch (...) {
    }
  }
  if (auto* design = dmInst->get_idb_design()) {
    design->canonicalizeNetNames();
  }
  if (had_sta && saved_inputs.has_value()) {
    try {
      PlaceTimingInputs rebuild_inputs = *saved_inputs;
      rebuild_inputs.timing_mode = "complete";
      preparePlaceTiming(rebuild_inputs);
    } catch (const std::exception& ex) {
      if (res.ok) {
        res.ok = false;
        res.message = std::string("post-CTS iSTA rebuild failed: ") + ex.what();
      }
    }
  }
  return res;
}

namespace {

using namespace ecc::geometry;

ClockTreeCollectOptions collectOptions(const std::string& stage)
{
  ClockTreeCollectOptions options;
  if (stage == "post_floorplan" || stage == "postFloorplan") {
    options.stage = ClockTreeStage::kPostFloorplan;
    options.timing_unavailable_reason = "post_floorplan clock network has topology only; insertion delay was not requested";
  } else if (stage == "cts" || stage == "CTS") {
    options.stage = ClockTreeStage::kCts;
    options.analysis_source = ClockTreeAnalysisSource::kCtsFastSta;
    options.timing_unavailable_reason = "CTS clock topology is available; committed FastSTA edge-level timing was unavailable";
  } else if (stage == "filler") {
    options.stage = ClockTreeStage::kFiller;
    options.analysis_source = ClockTreeAnalysisSource::kIstaTypical;
    options.rc_corner = "TYPICAL";
    options.liberty_corner = "TYP";
    options.temperature_c = 25.0;
    options.timing_unavailable_reason = "filler clock topology is available; TYPICAL RC/iSTA timing capture was unavailable";
  } else {
    throw std::invalid_argument("unknown clock-tree stage: " + stage);
  }
  return options;
}

ClockNodeKind nodeKind(const ClockTreeNode& node)
{
  const auto& kind = node.kind;
  const auto& role = node.cell_role;
  if (kind == "root_port" || kind == "source") return ClockNodeKind::kRootPort;
  if (kind == "internal_root") return ClockNodeKind::kInternalRoot;
  if (kind == "sink") return ClockNodeKind::kSink;
  if (kind == "inverter_input") return ClockNodeKind::kInverterInput;
  if (kind == "inverter_output") return ClockNodeKind::kInverterOutput;
  if (kind == "icg_input") return ClockNodeKind::kIcgInput;
  if (kind == "icg_output") return ClockNodeKind::kIcgOutput;
  if (kind == "macro_boundary") return ClockNodeKind::kMacroBoundary;
  if (kind == "other_boundary") return ClockNodeKind::kOtherBoundary;
  const bool output = kind == "buffer_output";
  if (role == "clock_gate") return output ? ClockNodeKind::kIcgOutput : ClockNodeKind::kIcgInput;
  if (role == "inverter") return output ? ClockNodeKind::kInverterOutput : ClockNodeKind::kInverterInput;
  if (role == "io_pad" || role == "clock_mux" || role == "other") return ClockNodeKind::kOtherBoundary;
  if (role == "macro") return ClockNodeKind::kMacroBoundary;
  return output ? ClockNodeKind::kBufferOutput : ClockNodeKind::kBufferInput;
}

// The producer fingerprint covers the uncompressed tables in this order, excluding metadata.
uint64_t clockFingerprint(const ClockTreeSnapshot& snapshot)
{
  uint64_t hash = 1469598103934665603ULL;
  const auto append = [&](const auto& table) {
    for (auto byte : std::as_bytes(std::span{table})) {
      hash ^= static_cast<uint8_t>(byte);
      hash *= 1099511628211ULL;
    }
  };
  append(snapshot.clocks);
  append(snapshot.nodes);
  append(snapshot.edges);
  append(snapshot.timing);
  append(snapshot.roots);
  append(snapshot.strings);
  return hash;
}

void appendLine(std::string& text, const std::string& line)
{
  if (!text.empty()) text += '\n';
  text += line;
}

using NodeIds = std::unordered_map<uint64_t, uint32_t>;

void appendClockNetwork(ClockTreeSnapshot& snapshot, const ClockTreeNetwork& network, std::string& diagnostics)
{
  ClockRecord clock;
  clock.clock_id = snapshot.clocks.size();
  clock.flags = kClockNameValid | kClockTopologyValid | kClockRootsValid;
  clock.source_edge = static_cast<uint8_t>(ClockEdgeTransition::kRise);
  set_string_reference(snapshot, clock.name_offset, clock.name_size, network.name);
  std::string messages = network.diagnostic;
  const auto note = [&](const std::string& message) {
    appendLine(diagnostics, network.name + ": " + message);
    appendLine(messages, message);
  };

  // CTS ids are local to a clock, may be sparse, and need not fit in a table index.
  NodeIds ids;
  ids.reserve(network.nodes.size());
  clock.node_first = snapshot.nodes.size();
  for (const auto& n : network.nodes) {
    const uint32_t index = snapshot.nodes.size();
    if (!ids.emplace(n.id, index).second) {
      note("duplicate node id " + std::to_string(n.id) + "; node skipped");
      continue;
    }
    auto& node = snapshot.nodes.emplace_back();
    node.node_id = index;
    node.clock_id = clock.clock_id;
    node.kind = static_cast<uint8_t>(nodeKind(n));
    node.x = n.x_dbu;
    node.y = n.y_dbu;
    set_string_reference(snapshot, node.instance_offset, node.instance_size, n.instance_name);
    set_string_reference(snapshot, node.pin_offset, node.pin_size, n.pin_name);
    set_string_reference(snapshot, node.master_offset, node.master_size, n.master);
    if (n.position_valid) node.flags |= kClockNodePositionValid;
    if (n.sink || node.kind == static_cast<uint8_t>(ClockNodeKind::kSink)) {
      node.flags |= kClockNodeSink;
      ++clock.sink_count;
    }
  }
  clock.node_count = snapshot.nodes.size() - clock.node_first;
  clock.edge_first = snapshot.edges.size();
  for (std::size_t i = 0; i < network.edges.size(); ++i) {
    const auto& e = network.edges[i];
    const auto from = ids.find(e.from);
    const auto to = ids.find(e.to);
    if (from == ids.end() || to == ids.end()) {
      note("edge " + std::to_string(i) + " references an unknown node; edge skipped");
      continue;
    }
    if (from == to) {
      note("edge " + std::to_string(i) + " is a self-loop; edge skipped");
      continue;
    }
    ClockEdgeRecord edge;
    edge.edge_id = snapshot.edges.size();
    edge.from_node = from->second;
    edge.to_node = to->second;
    edge.kind = static_cast<uint8_t>(e.cell_arc ? ClockEdgeKind::kCell : ClockEdgeKind::kNet);
    edge.polarity = static_cast<uint8_t>(e.negative_unate ? ClockEdgeTransition::kFall : ClockEdgeTransition::kRise);
    set_string_reference(snapshot, edge.net_offset, edge.net_size, e.net_name);
    set_string_reference(snapshot, edge.cell_offset, edge.cell_size, e.cell_master);
    snapshot.edges.push_back(edge);
  }
  clock.edge_count = snapshot.edges.size() - clock.edge_first;
  clock.root_node_first = snapshot.roots.size();
  for (std::size_t i = 0; i < network.roots.size(); ++i) {
    auto it = ids.find(network.roots[i]);
    if (it == ids.end()) {
      note("root " + std::to_string(i) + " references an unknown node; root skipped");
      continue;
    }
    auto& node = snapshot.nodes[it->second];
    if (node.flags & kClockNodeRoot) continue;
    node.flags |= kClockNodeRoot;
    snapshot.roots.push_back(node.node_id);
  }
  clock.root_node_count = snapshot.roots.size() - clock.root_node_first;

  const auto transition = [](const std::string& value) {
    return static_cast<uint8_t>(value == "fall" ? ClockEdgeTransition::kFall : ClockEdgeTransition::kRise);
  };
  for (const auto& n : network.nodes) {
    auto& node = snapshot.nodes[ids.at(n.id)];
    for (const auto& state : n.timing_states) {
      ClockTimingRecord timing;
      timing.node_id = node.node_id;
      timing.source_edge = transition(state.source_edge);
      timing.local_edge = transition(state.local_edge);
      if (state.predecessor != UINT64_MAX) {
        auto it = ids.find(state.predecessor);
        if (it == ids.end()) {
          note("timing predecessor for node " + std::to_string(n.id) + " references an unknown node");
        } else if (it->second == node.node_id) {
          note("timing predecessor for node " + std::to_string(n.id) + " is itself; predecessor ignored");
        } else {
          timing.predecessor_node = it->second;
          timing.flags |= kClockTimingPredecessorValid;
        }
      }
      if (state.arrival_valid) {
        if (std::isfinite(state.arrival_ns) && state.arrival_ns >= 0) {
          timing.arrival_ns = state.arrival_ns;
          timing.flags |= kClockTimingArrivalValid;
          node.flags |= kClockNodeTimingValid;
          clock.flags |= kClockTimingValid;
        } else {
          note("invalid arrival for node " + std::to_string(n.id));
        }
      }
      if (state.slew_valid) {
        if (std::isfinite(state.slew_ns) && state.slew_ns >= 0) {
          timing.slew_ns = state.slew_ns;
          timing.flags |= kClockTimingSlewValid;
        } else {
          note("invalid slew for node " + std::to_string(n.id));
        }
      }
      if (!(timing.flags & (kClockTimingArrivalValid | kClockTimingSlewValid))) {
        note("timing state for node " + std::to_string(n.id) + " has no valid arrival or slew");
        continue;
      }
      const auto scenario = state.analysis + "/" + state.source_edge + "->" + state.local_edge;
      set_string_reference(snapshot, timing.scenario_offset, timing.scenario_size, scenario);
      snapshot.timing.push_back(timing);
    }
  }
  set_string_reference(snapshot, clock.diagnostics_offset, clock.diagnostics_size, messages);
  snapshot.clocks.push_back(clock);
}

ClockTreeSnapshot buildClockTreeSnapshot(const CapturedClockTree& captured, const std::string& stage, uint32_t dbu_per_micron)
{
  const auto options = collectOptions(stage);
  const bool filler = options.stage == ClockTreeStage::kFiller;
  ClockTreeSnapshot snapshot;
  auto& meta = snapshot.meta;
  meta.stage = static_cast<uint16_t>(options.stage);
  meta.analysis_source = static_cast<uint16_t>(options.analysis_source);
  meta.dbu_per_micron = dbu_per_micron;
  meta.temperature_c = options.temperature_c;
  set_string_reference(snapshot, meta.rc_corner_offset, meta.rc_corner_size, filler ? "TYPICAL" : "cts_faststa_estimated_rc");
  set_string_reference(snapshot, meta.liberty_corner_offset, meta.liberty_corner_size, options.liberty_corner);

  std::string diagnostics;
  for (const auto& network : captured.clocks) appendClockNetwork(snapshot, network, diagnostics);
  const auto timed = std::count_if(snapshot.nodes.begin(), snapshot.nodes.end(),
                                   [](const auto& node) { return node.flags & kClockNodeTimingValid; });
  if (snapshot.clocks.empty()) {
    meta.status = static_cast<uint16_t>(ClockTreeStatus::kNoClocks);
    diagnostics = "no clock networks were found in the stage design";
  } else if (!timed) {
    meta.status = static_cast<uint16_t>(ClockTreeStatus::kTopologyOnly);
    if (diagnostics.empty()) {
      diagnostics = filler ? "filler clock graph has no valid iSTA insertion timing" : "clock graph has no valid insertion timing";
    }
  } else {
    meta.status = static_cast<uint16_t>(static_cast<std::size_t>(timed) == snapshot.nodes.size() ? ClockTreeStatus::kCompleteTiming
                                                                                               : ClockTreeStatus::kPartialTiming);
  }
  if (diagnostics.empty() && options.analysis_source == ClockTreeAnalysisSource::kCtsFastSta) {
    diagnostics = "Committed CTS FastSTA clock graph; not signoff timing";
  }
  set_string_reference(snapshot, meta.diagnostics_offset, meta.diagnostics_size, diagnostics);
  meta.node_count = snapshot.nodes.size();
  meta.edge_count = snapshot.edges.size();
  meta.timing_count = snapshot.timing.size();
  meta.clock_count = snapshot.clocks.size();
  meta.root_count = snapshot.roots.size();
  meta.producer_fingerprint = clockFingerprint(snapshot);
  meta.string_size = snapshot.strings.size();
  return snapshot;
}

std::optional<ClockTreeSnapshot> capturedSnapshot(const std::string& stage, const CapturedClockTree* tree, bool use_last, bool reconcile)
{
  if (!tree && use_last && last_captured_clock_tree) tree = &*last_captured_clock_tree;
  if (!tree || !tree->valid()) return std::nullopt;
  if (reconcile && hasActiveDesign()) {
    auto refreshed = *tree;
    reconcileClockTreeWithIdb(refreshed);
    return buildClockTreeSnapshot(refreshed, stage, designDbu());
  }
  return buildClockTreeSnapshot(*tree, stage, designDbu());
}

// Same v2 framing as BinarySideFiles::write. The meta prefix, clocks and root indices
// form one payload and (when compressed) a single zlib stream.
template <class T, class... Tail>
void writeClockFile(const std::filesystem::path& path, GeometryFileKind kind, std::span<const T> records, Tail... tail)
{
  GeometryFileHeader header{.schema_version = kGeometrySchemaVersionV2,
                            .file_kind = kind,
                            .record_size = sizeof(T),
                            .record_count = records.size(),
                            .payload_size = (records.size_bytes() + ... + tail.size_bytes())};
  if (header.payload_size >= 4096) header.flags |= kGeometryFileFlagZlib;
  std::ofstream file(path, std::ios::binary);
  if (!file) throw std::runtime_error("cannot open " + path.string());
  const auto write = [&](const void* data, std::size_t size) {
    if (size) file.write(static_cast<const char*>(data), size);
  };
  write(&header, sizeof(header));
  if (header.flags & kGeometryFileFlagZlib) {
    GeometryDeflater compressor(write);
    compressor.append(records.data(), records.size_bytes());
    (compressor.append(tail.data(), tail.size_bytes()), ...);
    compressor.finish();
  } else {
    write(records.data(), records.size_bytes());
    (write(tail.data(), tail.size_bytes()), ...);
  }
  file.close();
  if (!file) throw std::runtime_error("cannot write " + path.string());
}

void writeClockFiles(const std::filesystem::path& dir, const ClockTreeSnapshot& tree)
{
  std::filesystem::create_directories(dir);
  using enum GeometryFileKind;
  writeClockFile(dir / "geometry.clock_tree.meta.bin", kClockTreeMeta, std::span(&tree.meta, 1), std::span{tree.clocks},
                 std::span{tree.roots});
  writeClockFile(dir / "geometry.clock_tree.nodes.bin", kClockTreeNodes, std::span{tree.nodes});
  writeClockFile(dir / "geometry.clock_tree.edges.bin", kClockTreeEdges, std::span{tree.edges});
  writeClockFile(dir / "geometry.clock_tree.timing.bin", kClockTreeTiming, std::span{tree.timing});
  writeClockFile(dir / "geometry.clock_tree.strings.bin", kClockTreeStrings, std::span{tree.strings});
}

}  // namespace

GeometrySnapshotResult saveGeometrySnapshot(const GeometrySnapshotOptions& options, const CapturedClockTree* explicit_clock_tree)
{
  GeometrySnapshotResult result;
  try {
    if (!hasActiveDesign()) throw std::runtime_error("no active iDB design and layout");
    if (options.output_dir.empty()) throw std::invalid_argument("empty geometry output directory");
    if (options.schema_version != 1 && options.schema_version != 2) throw std::invalid_argument("unsupported geometry schema version");
    std::optional<ecc::geometry::ClockTreeCollectOptions> collect;
    std::optional<ecc::geometry::ClockTreeSnapshot> snapshot;
    if (!options.clock_tree_stage.empty()) {
      collect = collectOptions(options.clock_tree_stage);
      snapshot = capturedSnapshot(options.clock_tree_stage, explicit_clock_tree, options.use_last_captured_clock_tree,
                                  options.reconcile_clock_tree_with_idb);
    }
    const auto exporter = options.schema_version == 2 ? ecc::geometry::export_geometry_snapshot_v2 : ecc::geometry::export_geometry_snapshot;
    const auto written = exporter(*dmInst->get_idb_design(), *dmInst->get_idb_layout(), options.output_dir, std::nullopt,
                                  options.thumbnail_path, std::move(collect), std::move(snapshot));
    result.ok = written.ok;
    result.manifest_path = written.manifest_path;
    result.clock_tree_clock_count = written.clock_tree_clock_count;
    result.clock_tree_node_count = written.clock_tree_node_count;
    result.clock_tree_edge_count = written.clock_tree_edge_count;
    result.clock_tree_timing_count = written.clock_tree_timing_count;
    result.message = written.ok ? "ok" : "geometry export failed in " + options.output_dir.string();
  } catch (const std::exception& ex) {
    result.message = ex.what();
  }
  return result;
}

GeometrySnapshotResult saveClockTreeBinary(const std::filesystem::path& output_dir, const std::string& stage,
                                           const CapturedClockTree* explicit_clock_tree, bool reconcile_with_idb)
{
  GeometrySnapshotResult result;
  try {
    if (output_dir.empty()) throw std::invalid_argument("empty clock-tree output directory");
    auto snapshot = capturedSnapshot(stage, explicit_clock_tree, true, reconcile_with_idb);
    if (!snapshot) {
      if (!hasActiveDesign()) throw std::runtime_error("no captured clock tree or active iDB design");
      // Standalone files have no geometry owner table to reference.
      snapshot = ecc::geometry::collect_clock_tree_snapshot(*dmInst->get_idb_design(), *dmInst->get_idb_layout(),
                                                            ecc::geometry::GeometryStore{}, collectOptions(stage));
    }
    if (!snapshot) throw std::runtime_error("clock-tree collection failed");
    writeClockFiles(output_dir, *snapshot);
    result.clock_tree_clock_count = snapshot->clocks.size();
    result.clock_tree_node_count = snapshot->nodes.size();
    result.clock_tree_edge_count = snapshot->edges.size();
    result.clock_tree_timing_count = snapshot->timing.size();
    result.message = "ok";
    result.ok = true;
  } catch (const std::exception& ex) {
    result.message = ex.what();
  }
  return result;
}

namespace {

bool buildRtConfigMap(const std::filesystem::path& config_file,
                      const std::map<std::string, std::string>& overrides,
                      std::map<std::string, std::any>& out)
{
  auto parseBoolOrInt = [](const std::string& raw) -> int {
    if (raw == "true" || raw == "TRUE" || raw == "True") return 1;
    if (raw == "false" || raw == "FALSE" || raw == "False") return 0;
    return std::stoi(raw);
  };
  if (!config_file.empty()) {
    std::ifstream ifs(config_file);
    if (!ifs.is_open()) {
      return false;
    }
    nlohmann::json j;
    ifs >> j;
    if (j.contains("RT") && j["RT"].is_object()) {
      const auto& rt = j["RT"];
      auto readScalarStr = [&](const char* k) -> std::string {
        if (!rt.contains(k) || rt[k].is_null()) return "";
        const auto& v = rt[k];
        if (v.is_string()) return v.get<std::string>();
        if (v.is_boolean()) return v.get<bool>() ? "1" : "0";
        if (v.is_number_integer()) return std::to_string(v.get<int64_t>());
        return "";
      };
      for (const char* k : {"-temp_directory_path", "-bottom_routing_layer", "-top_routing_layer"}) {
        const std::string v = readScalarStr(k);
        if (!v.empty()) out[k] = v;
      }
      for (const char* k : {"-thread_number", "-output_inter_result", "-enable_timing", "-output_csv"}) {
        const std::string v = readScalarStr(k);
        if (!v.empty()) out[k] = parseBoolOrInt(v);
      }
    }
  }
  for (const auto& [k, v] : overrides) {
    if (v.empty()) continue;
    if (k == "-thread_number" || k == "-output_inter_result" || k == "-enable_timing" || k == "-output_csv") {
      out[k] = parseBoolOrInt(v);
    } else {
      out[k] = v;
    }
  }
  return true;
}

}  // namespace

NativeRtResult runNativeRouting(const std::filesystem::path& config_file,
                                const std::map<std::string, std::string>& overrides)
{
  NativeRtResult res;
  if (auto* design = dmInst->get_idb_design()) {
    design->canonicalizeNetNames();
  }
  try {
    std::map<std::string, std::any> cfg_map;
    if (!buildRtConfigMap(config_file, overrides, cfg_map)) {
      res.ok = false;
      res.message = "cannot open RT config: " + config_file.string();
      return res;
    }
    RTI.clearLastDetailedRouteSummary();
    RTI.initRT(cfg_map);
    const bool ok = RTI.runRT();
    RTI.destroyRT();
    res.ok = ok;
    res.message = ok ? "ok" : "iRT runRT returned false";
    const auto dr_sum = RTI.getLastDetailedRouteSummary();
    if (dr_sum.measured) {
      res.has_dr_summary = true;
      res.within_net_violations = dr_sum.within_net_violations;
      res.among_net_violations = dr_sum.among_net_violations;
      res.total_violations = dr_sum.total_violations;
      res.total_vias = dr_sum.total_vias;
      res.total_patches = dr_sum.total_patches;
      res.total_wirelength_um = dr_sum.total_wirelength_um;
    }
  } catch (const std::exception& ex) {
    res.ok = false;
    res.message = ex.what();
    try {
      RTI.destroyRT();
    } catch (...) {
    }
  }
  return res;
}

NativeRtResult runNativeErt(const std::filesystem::path& config_file,
                            const std::map<std::string, std::string>& rt_overrides,
                            const std::map<std::string, std::string>& ert_overrides)
{
  NativeRtResult res;
  try {
    std::map<std::string, std::any> rt_map;
    if (!buildRtConfigMap(config_file, rt_overrides, rt_map)) {
      res.ok = false;
      res.message = "cannot open RT config: " + config_file.string();
      return res;
    }
    std::map<std::string, std::any> ert_map;
    for (const auto& [k, v] : ert_overrides) {
      if (!v.empty()) ert_map[k] = v;
    }
    if (ert_map.empty()) {
      ert_map["-stage"] = std::string("egr3D");
      ert_map["-resolve_congestion"] = std::string("high");
    }
    RTI.initRT(rt_map);
    RTI.runERT(ert_map);
    RTI.destroyRT();
    res.ok = true;
    res.message = "ok";
  } catch (const std::exception& ex) {
    res.ok = false;
    res.message = ex.what();
    try {
      RTI.destroyRT();
    } catch (...) {
    }
  }
  return res;
}

void resetData()
{
  // ecc_py's resetData also clears its geometry edit session; the native
  // process never opens one, so only the design is released.
  destroyPlaceTiming();
  last_timing_inputs.reset();
  clearCapturedClockTree();
  dmInst->resetData();
}

}  // namespace ecc_placeopt_native
