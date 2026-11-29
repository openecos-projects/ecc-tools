// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************

#include "gds_write.h"

#include "GdsWriter.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <fstream>
#include <limits>
#include <utility>

#include "../../../data/design/IdbDesign.h"
#include "utility/logger/Logger.hpp"

namespace idb {
namespace {
constexpr double kUserUnitInMeters = 1e-6;

ecc::gds::Transform referenceTransform(IdbOrient orient, int32_t width, int32_t height, int32_t& origin_x, int32_t& origin_y)
{
  ecc::gds::Transform transform;
  switch (orient) {
    case IdbOrient::kW_R90:
      transform.angle_degrees = 90;
      origin_x += height;
      break;
    case IdbOrient::kS_R180:
      transform.angle_degrees = 180;
      origin_x += width;
      origin_y += height;
      break;
    case IdbOrient::kE_R270:
      transform.angle_degrees = -90;
      origin_y += width;
      break;
    case IdbOrient::kFN_MY:
      transform.reflect_x = true;
      transform.angle_degrees = 180;
      origin_x += width;
      break;
    case IdbOrient::kFS_MX:
      transform.reflect_x = true;
      origin_y += height;
      break;
    case IdbOrient::kFW_MX90:
      transform.reflect_x = true;
      transform.angle_degrees = 90;
      break;
    case IdbOrient::kFE_MY90:
      transform.reflect_x = true;
      transform.angle_degrees = -90;
      origin_x += height;
      origin_y += width;
      break;
    case IdbOrient::kNone:
    case IdbOrient::kN_R0:
    case IdbOrient::kMax:
    default:
      break;
  }
  return transform;
}
}  // namespace

struct Def2GdsWrite::GdsCell
{
  struct Rectangle
  {
    ecc::gds::Point lower;
    ecc::gds::Point upper;
    uint16_t layer;
    uint16_t datatype;
  };

  struct Reference
  {
    const GdsCell* child;
    ecc::gds::Point origin;
    ecc::gds::Transform transform{};
    int32_t columns = 0;
    int32_t rows = 0;
    int32_t pitch_x = 0;
    int32_t pitch_y = 0;
  };

  string name;
  vector<Rectangle> rectangles;
  vector<Reference> references;
};

Def2GdsWrite::Def2GdsWrite(IdbDefService* def_service) : _def_service(def_service)
{
}

Def2GdsWrite::~Def2GdsWrite() = default;

bool Def2GdsWrite::writeDb(const char* file, const char* layer_map_path)
{
  if (!loadLayerMap(layer_map_path)) {
    return false;
  }
  if (set_units() != kDbSuccess) {
    return false;
  }

  const bool written = writeChip() && !_mapping_error && finishWrite(file);
  clearCells();
  return written;
}

bool Def2GdsWrite::finishWrite(const char* file) const
{
  std::ofstream output(file, std::ios::binary);
  if (!output) {
    return false;
  }
  const auto now = std::time(nullptr);
  std::tm timestamp{};
  localtime_r(&now, &timestamp);
  const double precision = kUserUnitInMeters / _unit_microns;
  const double scaling = kUserUnitInMeters / precision;
  const auto dbPoint = [&](double x, double y) -> ecc::gds::Point {
    return {static_cast<int32_t>(std::lround(x * scaling)), static_cast<int32_t>(std::lround(y * scaling))};
  };
  ecc::gds::GdsWriter writer(output, "ecc", precision / kUserUnitInMeters, precision, timestamp);
  for (const auto& cell : _cells) {
    writer.beginStructure(cell->name);
    for (const auto& rect : cell->rectangles) {
      const auto lo = rect.lower;
      const auto hi = rect.upper;
      writer.boundary(rect.layer, rect.datatype, std::array{lo, ecc::gds::Point{hi.x, lo.y}, hi, ecc::gds::Point{lo.x, hi.y}});
    }
    for (const auto& ref : cell->references) {
      // Keep the legacy rounding of array endpoints in user units.
      const double x = transDB2Unit(ref.origin.x);
      const double y = transDB2Unit(ref.origin.y);
      const auto origin = dbPoint(x, y);
      if (ref.columns == 0) {
        writer.sref(ref.child->name, origin, ref.transform);
      } else {
        if (ref.columns > std::numeric_limits<uint16_t>::max() || ref.rows > std::numeric_limits<uint16_t>::max()) {
          return false;
        }
        writer.aref(ref.child->name, origin, dbPoint(x + ref.columns * transDB2Unit(ref.pitch_x), y),
                    dbPoint(x, y + ref.rows * transDB2Unit(ref.pitch_y)), ref.columns, ref.rows);
      }
    }
    writer.endStructure();
  }
  writer.finish();
  output.close();
  return static_cast<bool>(output);
}

void Def2GdsWrite::clearCells()
{
  _cells.clear();
  _top_cell = nullptr;
  _cell_name_count.clear();
  _component_master_cells.clear();
  _generated_via_cut_cells.clear();
  _used_cell_names.clear();
}

bool Def2GdsWrite::writeChip()
{
  if (!createTopCell() || write_die() != kDbSuccess) {
    return false;
  }
  write_pin();
  write_component();
  write_fill();
  write_special_net();
  write_net();
  return true;
}

bool Def2GdsWrite::loadLayerMap(const char* layer_map_path)
{
  _has_layer_map = layer_map_path != nullptr && layer_map_path[0] != '\0';
  _mapping_error = false;
  if (!_has_layer_map) {
    ECCLOG.error(ecc::Loc::current(), "GDS layer map is required.");
    return false;
  }
  if (!_layer_map.load(layer_map_path)) {
    ECCLOG.warn(ecc::Loc::current(), "Load GDS layer map failed: ", _layer_map.error());
    return false;
  }
  return true;
}

bool Def2GdsWrite::resolveLayer(IdbLayer* layer, const string& purpose, int32_t& layer_id, int32_t& datatype, int32_t mask)
{
  if (layer == nullptr) {
    _mapping_error = true;
    ECCLOG.warn(ecc::Loc::current(), "GDS layer map requires a physical layer for purpose ", purpose);
    return false;
  }
  GdsLayerMapValue value;
  if (!_layer_map.resolve(layer->get_name(), purpose, value, mask)) {
    _mapping_error = true;
    ECCLOG.warn(ecc::Loc::current(), "Missing GDS layer map entry: ", layer->get_name(), "/", purpose);
    return false;
  }
  layer_id = static_cast<int32_t>(value.layer);
  datatype = static_cast<int32_t>(value.datatype);
  return true;
}

bool Def2GdsWrite::resolveVirtualLayer(const string& layer_name, const string& purpose, int32_t& layer_id, int32_t& datatype)
{
  GdsLayerMapValue value;
  if (_layer_map.resolve(layer_name, purpose, value)) {
    layer_id = static_cast<int32_t>(value.layer);
    datatype = static_cast<int32_t>(value.datatype);
    return true;
  }

  // DIEAREA and COMP are synthetic ECC layers represented by the chip
  // boundary record in the CX55 technology map.
  if ((layer_name == "DIEAREA" || layer_name == "COMP") && _layer_map.resolve("CHIPBLK", "mark", value)) {
    layer_id = static_cast<int32_t>(value.layer);
    datatype = static_cast<int32_t>(value.datatype);
    return true;
  }

  {
    _mapping_error = true;
    ECCLOG.warn(ecc::Loc::current(), "Missing GDS virtual layer map entry: ", layer_name, "/", purpose);
    return false;
  }
}

bool Def2GdsWrite::mapRect(GdsCell* gds_cell, IdbRect* rect, IdbLayer* layer, const string& purpose)
{
  int32_t layer_id = 0;
  int32_t datatype = 0;
  if (!resolveLayer(layer, purpose, layer_id, datatype, mask)) {
    return false;
  }
  if (rect != nullptr) {
    packRect(gds_cell, rect->get_low_x(), rect->get_low_y(), rect->get_high_x(), rect->get_high_y(), layer_id, datatype);
  }
  return true;
}

int32_t Def2GdsWrite::set_units()
{
  IdbDesign* design = _def_service->get_design();
  IdbUnits* def_units = design == nullptr ? nullptr : design->get_units();
  IdbUnits* lef_units = design == nullptr ? nullptr : design->get_layout()->get_units();
  if (def_units == nullptr && lef_units == nullptr) {
    ECCLOG.warn(ecc::Loc::current(), "Write UNITS failed...");
    return kDbFail;
  }

  _unit_microns = def_units != nullptr && def_units->get_micron_dbu() > 0 ? def_units->get_micron_dbu() : lef_units->get_micron_dbu();
  if (_unit_microns <= 0) {
    ECCLOG.warn(ecc::Loc::current(), "Write UNITS failed...");
    return kDbFail;
  }

  return kDbSuccess;
}

string Def2GdsWrite::sanitizeCellName(const string& name)
{
  string base;
  base.reserve(name.size());
  for (char c : name) {
    unsigned char uc = static_cast<unsigned char>(c);
    if (std::isalnum(uc) || c == '_' || c == '-' || c == '.' || c == '$') {
      base.push_back(c);
    } else {
      base.push_back('_');
    }
  }

  if (base.empty()) {
    base = "cell";
  }

  string candidate = base;
  auto [it, inserted] = _used_cell_names.insert(candidate);
  if (inserted) {
    _cell_name_count[base] = 0;
    return candidate;
  }

  int& count = _cell_name_count[base];
  do {
    ++count;
    candidate = base + "_" + std::to_string(count);
  } while (!_used_cell_names.insert(candidate).second);

  return candidate;
}

Def2GdsWrite::GdsCell* Def2GdsWrite::createCell(const string& name)
{
  auto cell = std::make_unique<GdsCell>();
  cell->name = sanitizeCellName(name);
  return _cells.emplace_back(std::move(cell)).get();
}

bool Def2GdsWrite::removeEmptyCell(GdsCell* cell)
{
  if (cell == nullptr || !cell->rectangles.empty() || !cell->references.empty()) {
    return false;
  }
  std::erase_if(_cells, [cell](const auto& entry) { return entry.get() == cell; });
  return true;
}

void Def2GdsWrite::addReferenceDefault(GdsCell* child)
{
  if (_top_cell == nullptr || child == nullptr || child == _top_cell) {
    return;
  }
  _top_cell->references.push_back({child, {0, 0}});
}

void Def2GdsWrite::addInstanceReference(GdsCell* child, IdbInstance* instance)
{
  if (_top_cell == nullptr || child == nullptr || instance == nullptr || instance->get_coordinate() == nullptr) {
    return;
  }

  int32_t origin_x = instance->get_coordinate()->get_x();
  int32_t origin_y = instance->get_coordinate()->get_y();
  auto* cell_master = instance->get_cell_master();
  int32_t width = cell_master == nullptr ? 0 : cell_master->get_width();
  int32_t height = cell_master == nullptr ? 0 : cell_master->get_height();
  const auto transform = referenceTransform(instance->get_orient(), width, height, origin_x, origin_y);
  _top_cell->references.push_back({child, {origin_x, origin_y}, transform});
}

bool Def2GdsWrite::createTopCell()
{
  IdbDesign* design = _def_service->get_design();
  if (design == nullptr || design->get_design_name().empty()) {
    ECCLOG.error(ecc::Loc::current(), "Cannot create GDS top cell: missing design name.");
    return false;
  }
  _top_cell = createCell(design->get_design_name());
  return _top_cell != nullptr;
}

int32_t Def2GdsWrite::write_die()
{
  if (_top_cell == nullptr) {
    ECCLOG.error(ecc::Loc::current(), "Write DIE failed: GDS top cell is not initialized.");
    return kDbFail;
  }

  IdbLayout* layout = _def_service->get_layout();
  IdbDie* die = layout == nullptr ? nullptr : layout->get_die();
  if (die == nullptr) {
    ECCLOG.warn(ecc::Loc::current(), "Write DIE failed...");
    return kDbFail;
  }

  auto* bbox = die->get_bounding_box();
  if (bbox != nullptr) {
    int32_t layer_id = 0;
    int32_t datatype = 2;
    if (resolveVirtualLayer("DIEAREA", "ALL", layer_id, datatype)) {
      packRect(_top_cell, bbox->get_low_x(), bbox->get_low_y(), bbox->get_high_x(), bbox->get_high_y(), layer_id, datatype);
    }
  }

  return kDbSuccess;
}

int32_t Def2GdsWrite::write_track_grid()
{
  IdbLayout* layout = _def_service->get_layout();
  IdbTrackGridList* track_grid_list = layout == nullptr ? nullptr : layout->get_track_grid_list();
  IdbDie* die = layout == nullptr ? nullptr : layout->get_die();
  if (track_grid_list == nullptr || die == nullptr) {
    ECCLOG.warn(ecc::Loc::current(), "Write Track Grid failed...");
    return kDbFail;
  }

  auto* cell = createCell("TRACKS");
  const int32_t width = die->get_width();
  const int32_t height = die->get_height();

  for (IdbTrackGrid* track_grid : track_grid_list->get_track_grid_list()) {
    IdbTrack* track = track_grid->get_track();
    if (track == nullptr) {
      continue;
    }
    int32_t start = track->get_start();
    int32_t pitch = track->get_pitch();

    for (IdbLayer* layer : track_grid->get_layer_list()) {
      if (track->is_track_direction_y()) {
        for (uint i = 0; i < track_grid->get_track_num(); ++i) {
          int32_t y = start + pitch * i;
          packRect(cell, 0, y, width, y + 1, layer, "COMP");
        }
      } else {
        for (uint i = 0; i < track_grid->get_track_num(); ++i) {
          int32_t x = start + pitch * i;
          packRect(cell, x, 0, x + 1, height, layer, "COMP");
        }
      }
    }
  }

  addReferenceDefault(cell);
  return kDbSuccess;
}

void Def2GdsWrite::packLayerShape(GdsCell* gds_cell, IdbLayerShape* layer_shape, const string& purpose)
{
  if (gds_cell == nullptr || layer_shape == nullptr) {
    return;
  }

  // The stream-out map assigns cut layers to VIA objects only.  LEF
  // pin/obstruction geometry is emitted for routing layers, while cut-layer
  // rectangles embedded in LEFPIN/LEFOBS are intentionally filtered out.
  // Otherwise standard-cell LEF cuts are mistaken for routed VIA shapes.
  if (layer_shape->get_layer() != nullptr && layer_shape->get_layer()->is_cut() && (purpose == "LEFPIN" || purpose == "LEFOBS")) {
    return;
  }

  for (auto rect : layer_shape->get_rect_list()) {
    mapRect(gds_cell, rect, layer_shape->get_layer(), purpose, mask);
  }
}

void Def2GdsWrite::packRect(GdsCell* gds_cell, IdbRect* rect, int32_t layer_id)
{
  if (rect == nullptr) {
    return;
  }

  packRect(gds_cell, rect->get_low_x(), rect->get_low_y(), rect->get_high_x(), rect->get_high_y(), layer_id, 0);
}

void Def2GdsWrite::packRect(GdsCell* gds_cell, IdbRect* rect, IdbLayer* layer)
{
  if (rect == nullptr) {
    return;
  }

  IdbLayout* layout = _def_service->get_layout();
  auto layer_list = layout == nullptr ? nullptr : layout->get_layers();
  int32_t order = layer == nullptr && layer_list != nullptr ? layer_list->get_bottom_routing_layer()->get_order()
                                                            : (layer == nullptr ? 0 : layer->get_order());
  packRect(gds_cell, rect, order);
}

void Def2GdsWrite::packRect(GdsCell* gds_cell, IdbRect* rect, IdbLayer* layer, const string& purpose)
{
  mapRect(gds_cell, rect, layer, purpose);
}

void Def2GdsWrite::packRect(GdsCell* gds_cell, int32_t ll_x, int32_t ll_y, int32_t ur_x, int32_t ur_y, IdbLayer* layer)
{
  IdbLayout* layout = _def_service->get_layout();
  auto layer_list = layout == nullptr ? nullptr : layout->get_layers();
  int32_t order = layer == nullptr && layer_list != nullptr ? layer_list->get_bottom_routing_layer()->get_order()
                                                            : (layer == nullptr ? 0 : layer->get_order());
  packRect(gds_cell, ll_x, ll_y, ur_x, ur_y, order, 0);
}

void Def2GdsWrite::packRect(GdsCell* gds_cell, int32_t ll_x, int32_t ll_y, int32_t ur_x, int32_t ur_y, IdbLayer* layer,
                            const string& purpose)
{
  IdbRect rect(ll_x, ll_y, ur_x, ur_y);
  mapRect(gds_cell, &rect, layer, purpose);
}

void Def2GdsWrite::packRect(GdsCell* gds_cell, int32_t ll_x, int32_t ll_y, int32_t ur_x, int32_t ur_y, int32_t layer_id,
                            int32_t datatype)
{
  if (gds_cell == nullptr || ll_x == ur_x || ll_y == ur_y) {
    return;
  }

  int32_t x0 = std::min(ll_x, ur_x);
  int32_t y0 = std::min(ll_y, ur_y);
  int32_t x1 = std::max(ll_x, ur_x);
  int32_t y1 = std::max(ll_y, ur_y);

  gds_cell->rectangles.push_back({{x0, y0}, {x1, y1}, static_cast<uint16_t>(std::max(layer_id, 0)),
                                  static_cast<uint16_t>(std::max(datatype, 0))});
}

void Def2GdsWrite::packVia(GdsCell* gds_cell, IdbVia* via, const string& purpose)
{
  if (gds_cell == nullptr || via == nullptr) {
    return;
  }

  // The compact cut array is axis-aligned in the master orientation.
  if (via->get_mask() == IdbViaMask{} && (via->get_orient() == IdbOrient::kNone || via->get_orient() == IdbOrient::kN_R0)
      && packGeneratedVia(gds_cell, via, purpose)) {
    return;
  }

  auto top_layer_shape = via->get_top_layer_shape();
  packLayerShape(gds_cell, &top_layer_shape, purpose, via->get_mask().top);

  auto cut_layer_shape = via->get_cut_layer_shape();
  packLayerShape(gds_cell, &cut_layer_shape, purpose, via->get_mask().cut);

  auto bottom_layer_shape = via->get_bottom_layer_shape();
  packLayerShape(gds_cell, &bottom_layer_shape, purpose, via->get_mask().bottom);
}

Def2GdsWrite::GdsCell* Def2GdsWrite::getGeneratedViaCutCell(IdbViaMasterGenerate* master_generate, const string& purpose)
{
  if (master_generate == nullptr || master_generate->get_layer_cut() == nullptr) {
    return nullptr;
  }

  int32_t cut_layer_id = 0;
  int32_t cut_datatype = 0;
  if (!resolveLayer(master_generate->get_layer_cut(), purpose, cut_layer_id, cut_datatype)) {
    return nullptr;
  }
  string name = "VIA_CUT_" + master_generate->get_rule_name() + "_" + std::to_string(master_generate->get_cut_size_x()) + "x"
                + std::to_string(master_generate->get_cut_size_y()) + "_L" + std::to_string(cut_layer_id) + "_T"
                + std::to_string(cut_datatype);
  auto it = _generated_via_cut_cells.find(name);
  if (it != _generated_via_cut_cells.end()) {
    return it->second;
  }

  auto* cell = createCell(name);
  packRect(cell, 0, 0, master_generate->get_cut_size_x(), master_generate->get_cut_size_y(), cut_layer_id, cut_datatype);
  _generated_via_cut_cells[name] = cell;
  return cell;
}

bool Def2GdsWrite::packGeneratedVia(GdsCell* gds_cell, IdbVia* via, const string& purpose)
{
  auto* master = via == nullptr ? nullptr : via->get_instance();
  if (gds_cell == nullptr || master == nullptr || !master->is_generate()) {
    return false;
  }

  auto* master_generate = master->get_master_generate();
  auto* coord = via->get_coordinate();
  if (master_generate == nullptr || coord == nullptr || master_generate->get_layer_bottom() == nullptr
      || master_generate->get_layer_top() == nullptr || master_generate->get_layer_cut() == nullptr) {
    return false;
  }

  int32_t rows = master_generate->get_cut_rows();
  int32_t cols = master_generate->get_cut_cols();
  if (rows <= 0 || cols <= 0 || master_generate->get_patttern() != nullptr) {
    return false;
  }

  int32_t cut_width = master_generate->get_cut_size_x();
  int32_t cut_height = master_generate->get_cut_size_y();
  int32_t pitch_x = cut_width + master_generate->get_cut_spcing_x();
  int32_t pitch_y = cut_height + master_generate->get_cut_spcing_y();
  if (cut_width <= 0 || cut_height <= 0 || pitch_x <= 0 || pitch_y <= 0) {
    return false;
  }

  auto top_layer_shape = via->get_top_layer_shape();
  packLayerShape(gds_cell, &top_layer_shape, purpose);

  auto bottom_layer_shape = via->get_bottom_layer_shape();
  packLayerShape(gds_cell, &bottom_layer_shape, purpose);

  auto* cut_cell = getGeneratedViaCutCell(master_generate, purpose);
  if (cut_cell == nullptr) {
    return false;
  }

  int64_t cut_width_total = static_cast<int64_t>(cols) * cut_width + static_cast<int64_t>(cols - 1) * master_generate->get_cut_spcing_x();
  int64_t cut_height_total = static_cast<int64_t>(rows) * cut_height + static_cast<int64_t>(rows - 1) * master_generate->get_cut_spcing_y();
  const auto origin_x = static_cast<int32_t>(coord->get_x() - cut_width_total / 2 + master_generate->get_original_offset_x());
  const auto origin_y = static_cast<int32_t>(coord->get_y() - cut_height_total / 2 + master_generate->get_original_offset_y());
  gds_cell->references.push_back({cut_cell, {origin_x, origin_y}, {}, cols, rows, pitch_x, pitch_y});

  return true;
}

void Def2GdsWrite::packTerm(GdsCell* gds_cell, IdbTerm* term)
{
  if (gds_cell == nullptr || term == nullptr || !term->is_port_exist()) {
    return;
  }

  for (auto* port : term->get_port_list()) {
    if (port == nullptr) {
      continue;
    }

    for (auto* layer_shape : port->get_layer_shape()) {
      packLayerShape(gds_cell, layer_shape, "LEFPIN");
    }

    // The stream-out mapping assigns VIA objects explicitly, but does not map LEFPIN
    // via geometry onto the cut layers.  Keep the via list attached to the
    // LEF pin in the database without flattening it into the component
    // master GDS cell.  DEF/top-level IO vias are still emitted by packPin().
  }
}

Def2GdsWrite::GdsCell* Def2GdsWrite::getComponentMasterCell(IdbCellMaster* cell_master)
{
  if (cell_master == nullptr) {
    return nullptr;
  }

  auto it = _component_master_cells.find(cell_master);
  if (it != _component_master_cells.end()) {
    return it->second;
  }

  auto* cell = createCell("Master_" + cell_master->get_name());
  int32_t boundary_layer = 0;
  int32_t boundary_datatype = 0;
  if (resolveVirtualLayer("COMP", "ALL", boundary_layer, boundary_datatype)) {
    packRect(cell, 0, 0, cell_master->get_width(), cell_master->get_height(), boundary_layer, boundary_datatype);
  }

  for (auto* term : cell_master->get_term_list()) {
    packTerm(cell, term);
  }

  for (auto* obs : cell_master->get_obs_list()) {
    if (obs == nullptr) {
      continue;
    }

    for (auto* obs_layer : obs->get_obs_layer_list()) {
      if (obs_layer != nullptr) {
        packLayerShape(cell, obs_layer->get_shape(), "LEFOBS");
      }
    }
  }

  _component_master_cells[cell_master] = cell;
  return cell;
}

void Def2GdsWrite::packPin(GdsCell* gds_cell, IdbPin* pin)
{
  if (gds_cell == nullptr || pin == nullptr || pin->get_term() == nullptr) {
    return;
  }

  // DEF pins may use the legacy LAYER/PLACED form without a PORT block.
  // The pin parser still materializes absolute port boxes and vias, so do not
  // gate their GDS output on IdbTerm::is_port_exist().
  for (auto layer_shape : pin->get_port_box_list()) {
    packLayerShape(gds_cell, layer_shape, "PIN");
  }

  for (auto via : pin->get_via_list()) {
    packVia(gds_cell, via, "VIA");
  }
}

void Def2GdsWrite::packSegment(GdsCell* gds_cell, IdbLayerRouting* routing_layer, IdbCoordinate<int32_t>* point_1,
                               IdbCoordinate<int32_t>* point_2, int32_t width, const string& purpose,
                               std::optional<int32_t> ext_1, std::optional<int32_t> ext_2)
{
  if (gds_cell == nullptr || routing_layer == nullptr || point_1 == nullptr || point_2 == nullptr) {
    return;
  }

  int32_t routing_width = width > 0 ? width : routing_layer->get_width();
  const int32_t half_width = routing_width / 2;

  int32_t ll_x = 0;
  int32_t ll_y = 0;
  int32_t ur_x = 0;
  int32_t ur_y = 0;
  auto get_endpoint_extension = [&](const std::optional<int32_t>& extension) {
    return extension.value_or(purpose == "SPNET" ? 0 : half_width);
  };
  if (point_1->get_y() == point_2->get_y()) {
    IdbCoordinate<int32_t>* point_low = point_1->get_x() <= point_2->get_x() ? point_1 : point_2;
    IdbCoordinate<int32_t>* point_high = point_low == point_1 ? point_2 : point_1;
    std::optional<int32_t> ext_low = point_low == point_1 ? ext_1 : ext_2;
    std::optional<int32_t> ext_high = point_high == point_1 ? ext_1 : ext_2;
    ll_x = point_low->get_x() - get_endpoint_extension(ext_low);
    ll_y = std::min(point_1->get_y(), point_2->get_y()) - half_width;
    ur_x = point_high->get_x() + get_endpoint_extension(ext_high);
    ur_y = ll_y + routing_width;
  } else if (point_1->get_x() == point_2->get_x()) {
    IdbCoordinate<int32_t>* point_low = point_1->get_y() <= point_2->get_y() ? point_1 : point_2;
    IdbCoordinate<int32_t>* point_high = point_low == point_1 ? point_2 : point_1;
    std::optional<int32_t> ext_low = point_low == point_1 ? ext_1 : ext_2;
    std::optional<int32_t> ext_high = point_high == point_1 ? ext_1 : ext_2;
    ll_x = std::min(point_1->get_x(), point_2->get_x()) - half_width;
    ll_y = point_low->get_y() - get_endpoint_extension(ext_low);
    ur_x = ll_x + routing_width;
    ur_y = point_high->get_y() + get_endpoint_extension(ext_high);
  } else {
    ECCLOG.warn(ecc::Loc::current(), "Error...Regular segment only support horizontal & vertical direction... ");
    return;
  }

  packRect(gds_cell, ll_x, ll_y, ur_x, ur_y, routing_layer, purpose);
}

int32_t Def2GdsWrite::write_via()
{
  return kDbSuccess;
}

int32_t Def2GdsWrite::write_row()
{
  IdbLayout* layout = _def_service->get_layout();
  IdbRows* rows = layout == nullptr ? nullptr : layout->get_rows();
  if (rows == nullptr) {
    ECCLOG.warn(ecc::Loc::current(), "Write ROWS failed...");
    return kDbFail;
  }

  auto* cell = createCell("Rows");
  for (IdbRow* row : rows->get_row_list()) {
    packRect(cell, row->get_bounding_box(), 0);
  }

  addReferenceDefault(cell);
  return kDbSuccess;
}

int32_t Def2GdsWrite::write_component()
{
  IdbDesign* design = _def_service->get_design();
  IdbInstanceList* instance_list = design == nullptr ? nullptr : design->get_instance_list();
  if (instance_list == nullptr || instance_list->get_num() == 0) {
    ECCLOG.warn(ecc::Loc::current(), "Write COMPONENTS failed...");
    return kDbFail;
  }

  int x = 0;
  int max_num = instance_list->get_num();
  for (IdbInstance* instance : instance_list->get_instance_list()) {
    if (instance == nullptr) {
      continue;
    }

    addInstanceReference(getComponentMasterCell(instance->get_cell_master()), instance);

    x++;
    if (x % 1000 == 0) {
      ECCLOG.info(ecc::Loc::current(), "Write COMPONENTS. ", x, " / ", max_num);
    }
  }

  ECCLOG.info(ecc::Loc::current(), "Write COMPONENTS success. ", max_num, " / ", max_num);
  return kDbSuccess;
}

int32_t Def2GdsWrite::write_pin()
{
  IdbDesign* design = _def_service->get_design();
  IdbPins* pin_list = design == nullptr ? nullptr : design->get_io_pin_list();
  if (pin_list == nullptr) {
    ECCLOG.warn(ecc::Loc::current(), "Write PINS failed...");
    return kDbFail;
  }

  auto* cell = createCell("PINS");
  for (IdbPin* pin : pin_list->get_pin_list()) {
    packPin(cell, pin);
  }

  addReferenceDefault(cell);
  return kDbSuccess;
}

int32_t Def2GdsWrite::write_blockage()
{
  IdbDesign* design = _def_service->get_design();
  IdbBlockageList* blockage_list = design == nullptr ? nullptr : design->get_blockage_list();
  if (blockage_list == nullptr || blockage_list->get_num() == 0) {
    ECCLOG.warn(ecc::Loc::current(), "Write blocakge failed...");
    return kDbFail;
  }

  for (IdbBlockage* blockage : blockage_list->get_blockage_list()) {
    auto* cell = createCell("Blockage_" + blockage->get_instance_name());
    addReferenceDefault(cell);

    if (blockage->is_palcement_blockage()) {
      for (auto idb_rect : blockage->get_rect_list()) {
        packRect(cell, idb_rect, ((IdbPlacementBlockage*) blockage)->get_layer(), "LEFOBS");
      }
    } else {
      for (auto idb_rect : blockage->get_rect_list()) {
        packRect(cell, idb_rect, ((IdbRoutingBlockage*) blockage)->get_layer(), "LEFOBS");
      }
    }
  }

  return kDbSuccess;
}

int32_t Def2GdsWrite::write_specialnet_wire_segment_points(GdsCell* gds_cell, IdbSpecialWireSegment* segment)
{
  if (segment->get_point_list().size() < _POINT_MAX_) {
    ECCLOG.info(ecc::Loc::current(), "Specialnet wire points are less than 2...");
    return kDbFail;
  }

  if (segment->get_point_num() >= _POINT_MAX_) {
    IdbLayerRouting* routing_layer = dynamic_cast<IdbLayerRouting*>(segment->get_layer());
    int32_t routing_width = segment->get_route_width() == 0 ? routing_layer->get_width() : segment->get_route_width();

    IdbCoordinate<int32_t>* point_1 = segment->get_point_start();
    IdbCoordinate<int32_t>* point_2 = segment->get_point_second();

    packSegment(gds_cell, routing_layer, point_1, point_2, routing_width, "SPNET", segment->get_point_ext(point_1),
                segment->get_point_ext(point_2));
  }

  return kDbSuccess;
}

int32_t Def2GdsWrite::write_specialnet_wire_segment_via(GdsCell* gds_cell, IdbSpecialWireSegment* segment)
{
  if (segment->get_point_list().size() <= 0 || segment->get_layer() == nullptr || segment->get_via() == nullptr) {
    ECCLOG.info(ecc::Loc::current(), "No net wire segment via...");
    return kDbFail;
  }

  packVia(gds_cell, segment->get_via(), "VIA");

  if (segment->get_point_list().size() >= _POINT_MAX_) {
    return write_specialnet_wire_segment_points(gds_cell, segment);
  }

  return kDbSuccess;
}

int32_t Def2GdsWrite::write_specialnet_wire_segment_rect(GdsCell* gds_cell, IdbSpecialWireSegment* segment)
{
  if (segment->get_layer() == nullptr || segment->get_delta_rect() == nullptr) {
    ECCLOG.info(ecc::Loc::current(), "No special wire segment rect...");
    return kDbFail;
  }

  IdbRect* rect = new IdbRect(segment->get_delta_rect());
  packRect(gds_cell, rect, segment->get_layer(), "SPNET");
  delete rect;

  return kDbSuccess;
}

int32_t Def2GdsWrite::write_specialnet_wire_segment(GdsCell* gds_cell, IdbSpecialWireSegment* segment)
{
  if (!segment) {
    return kDbFail;
  }
  for (auto* via : segment->get_via_list()) {
    packVia(gds_cell, via, "VIA");
  }
  if (auto* layer = segment->get_layer()) {
    if (segment->is_polygon()) {
      int32_t layer_id = 0, datatype = 0;
      if (!resolveLayer(layer, "SPNET", layer_id, datatype, segment->get_mask())) {
        return kDbFail;
      }
      auto* boundary = static_cast<gdstk::Polygon*>(gdstk::allocate_clear(sizeof(gdstk::Polygon)));
      boundary->tag = gdstk::make_tag(layer_id, datatype);
      const auto& vertices = segment->get_polygon();
      // GDS serialization adds the closing vertex.
      const auto count = vertices.size() - (vertices.front() == vertices.back());
      for (size_t i = 0; i < count; ++i) {
        boundary->point_array.append({transDB2Unit(vertices[i].get_x()), transDB2Unit(vertices[i].get_y())});
      }
      gds_cell->polygon_array.append(boundary);
      return kDbSuccess;
    }
    size_t edge = 0;
    for (auto& rect : segment->get_metal_rects()) {
      mapRect(gds_cell, &rect, layer, "SPNET", segment->get_mask(edge++));
    }
  }
  return kDbSuccess;
}

int32_t Def2GdsWrite::write_specialnet_wire(GdsCell* gds_cell, IdbSpecialWire* wire)
{
  if (wire == nullptr) {
    return kDbFail;
  }

  for (IdbSpecialWireSegment* segment : wire->segments()) {
    write_specialnet_wire_segment(gds_cell, segment);
  }

  return kDbSuccess;
}

int32_t Def2GdsWrite::write_special_net()
{
  IdbSpecialNetList* special_net_list = _def_service->get_design()->get_special_net_list();
  if (special_net_list == nullptr || special_net_list->get_num() == 0) {
    ECCLOG.info(ecc::Loc::current(), "No SPECIALNETS...");
    return kDbFail;
  }

  for (IdbSpecialNet* special_net : special_net_list->get_net_list()) {
    if (special_net == nullptr) {
      continue;
    }
    auto* cell = createCell(special_net->get_net_name());
    addReferenceDefault(cell);

    for (IdbSpecialWire* wire : special_net->get_wire_list()->get_wire_list()) {
      write_specialnet_wire(cell, wire);
    }
  }

  return kDbSuccess;
}

int32_t Def2GdsWrite::write_net()
{
  IdbDesign* design = _def_service->get_design();
  IdbNetList* net_list = design == nullptr ? nullptr : design->get_net_list();
  if (net_list == nullptr) {
    ECCLOG.info(ecc::Loc::current(), "No NET To Write...");
    return kDbFail;
  }

  if (net_list->get_num() == 0) {
    ECCLOG.info(ecc::Loc::current(), "NO NET ...");
    return kDbFail;
  }

  int x = 0;
  int max_num = net_list->get_num();
  for (IdbNet* net : net_list->get_net_list()) {
    if (net == nullptr) {
      continue;
    }

    if (net->get_wire_list() == nullptr || net->get_segment_num() == 0) {
      x++;
      if (x % 1000 == 0) {
        ECCLOG.info(ecc::Loc::current(), "Write NETS. ", x, " / ", max_num);
      }
      continue;
    }

    auto* cell = createCell(net->get_net_name());
    addReferenceDefault(cell);

    for (auto* wire : net->special_wires()) {
      write_specialnet_wire(cell, wire);
    }
    if (net->get_wire_list() != nullptr && net->get_wire_list()->get_num() > 0) {
      for (IdbRegularWire* wire : net->get_wire_list()->get_wire_list()) {
        write_net_wire(cell, wire);
      }
    }

    x++;
    if (x % 1000 == 0) {
      ECCLOG.info(ecc::Loc::current(), "Write NETS. ", x, " / ", max_num);
    }
  }

  ECCLOG.info(ecc::Loc::current(), "Write NETS success. ", max_num, " / ", max_num);
  return kDbSuccess;
}

int32_t Def2GdsWrite::write_net_wire(GdsCell* gds_cell, IdbRegularWire* wire)
{
  if (wire == nullptr) {
    return kDbFail;
  }

  for (IdbRegularWireSegment* segment : wire->get_segment_list()) {
    write_net_wire_segment(gds_cell, segment);
  }

  return kDbSuccess;
}

int32_t Def2GdsWrite::write_net_wire_segment(GdsCell* gds_cell, IdbRegularWireSegment* segment)
{
  if (segment == nullptr) {
    return kDbFail;
  }

  if (segment->is_rect()) {
    return write_net_wire_segment_rect(gds_cell, segment);
  }
  if (segment->is_via()) {
    return write_net_wire_segment_via(gds_cell, segment);
  }
  return write_net_wire_segment_points(gds_cell, segment);
}

int32_t Def2GdsWrite::write_net_wire_segment_points(GdsCell* gds_cell, IdbRegularWireSegment* segment)
{
  if (segment->get_point_list().size() < _POINT_MAX_ || segment->get_layer() == nullptr) {
    return kDbFail;
  }

  if (!dynamic_cast<IdbLayerRouting*>(segment->get_layer())) {
    return kDbFail;
  }
  segment->for_each_wire_rect([&](size_t, IdbRect rect) { mapRect(gds_cell, &rect, segment->get_layer(), "NET", segment->get_mask()); });
  return kDbSuccess;
}

int32_t Def2GdsWrite::write_net_wire_segment_via(GdsCell* gds_cell, IdbRegularWireSegment* segment)
{
  if (segment->get_point_list().size() <= 0 || segment->get_layer() == nullptr || segment->get_via_list().size() <= 0) {
    ECCLOG.info(ecc::Loc::current(), "No net wire segment via...");
    return kDbFail;
  }

  packVia(gds_cell, segment->get_via_list().at(_POINT_START_), "VIA");

  if (segment->get_point_number() >= _POINT_MAX_) {
    return write_net_wire_segment_points(gds_cell, segment);
  }

  return kDbSuccess;
}

int32_t Def2GdsWrite::write_net_wire_segment_rect(GdsCell* gds_cell, IdbRegularWireSegment* segment)
{
  if (segment->get_point_list().size() <= 0 || segment->get_layer() == nullptr || segment->get_delta_rect() == nullptr) {
    ECCLOG.info(ecc::Loc::current(), "No net wire segment rect...");
    return kDbFail;
  }

  IdbCoordinate<int32_t>* coordinate = segment->get_point_start();
  IdbRect* rect_delta = segment->get_delta_rect();

  if (coordinate->get_x() < 0 || coordinate->get_y() < 0) {
    ECCLOG.warn(ecc::Loc::current(), "Error...Coordinate error...x = ", coordinate->get_x(), " y = ", coordinate->get_y());
  }

  IdbRect* rect = new IdbRect(rect_delta);
  rect->moveByStep(coordinate->get_x(), coordinate->get_y());
  mapRect(gds_cell, rect, segment->get_layer(), "NET", segment->get_mask());
  delete rect;

  return kDbSuccess;
}

int32_t Def2GdsWrite::write_gcell_grid()
{
  return kDbSuccess;
}

int32_t Def2GdsWrite::write_region()
{
  return kDbSuccess;
}

int32_t Def2GdsWrite::write_slot()
{
  return kDbSuccess;
}

int32_t Def2GdsWrite::write_group()
{
  return kDbSuccess;
}

int32_t Def2GdsWrite::write_fill()
{
  IdbDesign* design = _def_service->get_design();
  IdbFillList* fill_list = design == nullptr ? nullptr : design->get_fill_list();
  if (fill_list == nullptr || fill_list->get_num_fill() == 0) {
    ECCLOG.info(ecc::Loc::current(), "No FILLS ...");
    return kDbFail;
  }

  auto* cell = createCell("Fills");

  for (IdbFill* fill : fill_list->get_fill_list()) {
    if (fill == nullptr) {
      continue;
    }

    if (fill->get_layer() != nullptr) {
      for (IdbRect* rect : fill->get_layer()->get_rect_list()) {
        packRect(cell, rect, fill->get_layer()->get_layer(), "FILL");
      }
    }

    if (fill->get_via() != nullptr && fill->get_via()->get_via() != nullptr) {
      IdbVia* via = fill->get_via()->get_via()->clone();
      for (IdbCoordinate<int32_t>* point : fill->get_via()->get_coordinate_list()) {
        via->set_coordinate(point);
        packVia(cell, via, "VIAFILL");
      }
      delete via;
    }
  }

  addReferenceDefault(cell);
  return kDbSuccess;
}

}  // namespace idb
