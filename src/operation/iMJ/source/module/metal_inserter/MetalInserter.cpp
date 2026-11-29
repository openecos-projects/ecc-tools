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
// MERCHANTABILITY OR FITNESS FOR A PARTICULAR PURPOSE.
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#include "MetalInserter.hpp"

#include "MetalFillKernel.hpp"

#include <functional>

#include "GeometryLayerMetadata.h"
#include "GeometryStore.h"
#include "IdbBlockages.h"
#include "IdbNet.h"
#include "IdbRegularWire.h"
#include "IdbSlot.h"
#include "IdbSpecialNet.h"
#include "IdbSpecialWire.h"
#include "IdbVias.h"
#include "IdbDesign.h"
#include "IdbFill.h"
#include "IdbLayout.h"
#include "IdbTrackGrid.h"
#include "Utility.hpp"
#include "idm.h"

namespace imj {

namespace {

using namespace ecc::geometry;

LayerId physicalLayerId(idb::IdbLayer* layer)
{
  if (layer == nullptr) return 0;
  return static_cast<LayerId>(std::max<int32_t>(layer->get_id(), layer->get_order() + 1));
}

OwnerRef physicalViaOwner(OwnerRef parent)
{
  parent.owner_id = (static_cast<OwnerId>(parent.type) << 56U) | (parent.owner_id & 0x00ffffffffffffffULL);
  parent.type = OwnerType::kVia;
  return parent;
}

Rect32 physicalRect(idb::IdbRect* rect)
{
  if (!rect) return {};
  return {rect->get_low_x(), rect->get_low_y(), rect->get_high_x(), rect->get_high_y()};
}

Rect32 specialWireRect(idb::IdbSpecialWireSegment& segment)
{
  if (segment.is_rect()) return physicalRect(segment.get_delta_rect());
  const auto box = physicalRect(segment.get_bounding_box());
  if (box.lx < box.hx && box.ly < box.hy) return box;
  if (segment.get_point_num() < 2 || segment.get_route_width() <= 0) return {};
  auto* start = segment.get_point_start();
  auto* end = segment.get_point_second();
  if (!start || !end) return {};
  const auto width = segment.get_route_width();
  const auto low = width / 2;
  const auto high = width - low;
  if (start->get_y() == end->get_y()) {
    return {std::min(start->get_x(), end->get_x()), start->get_y() - low,
            std::max(start->get_x(), end->get_x()), start->get_y() + high};
  }
  return {start->get_x() - low, std::min(start->get_y(), end->get_y()),
          start->get_x() + high, std::max(start->get_y(), end->get_y())};
}

}  // namespace

// The fill and stub-router queries share only physical obstacles. Owner IDs
// agree with the stub router's pin/net maps so it can exclude same-net shapes.
void collectIdbMetalObstacles(idb::IdbDesign& design, ecc::geometry::GeometryStore& store)
{
  const auto rect = [&](idb::IdbLayer* layer, Rect32 box, OwnerRef owner) {
    if (layer && box.lx < box.hx && box.ly < box.hy) store.add_rect(physicalLayerId(layer), box, owner);
  };
  const auto layer_shape = [&](idb::IdbLayerShape& shape, OwnerRef owner) {
    for (auto* box : shape.get_rect_list()) rect(shape.get_layer(), physicalRect(box), owner);
  };
  const auto via = [&](idb::IdbVia* object, OwnerRef owner, idb::IdbCoordinate<int32_t>* origin = nullptr) {
    if (!object || !object->get_instance()) return;
    if (origin) {
      for (auto* source : {object->get_instance()->get_bottom_layer_shape(), object->get_instance()->get_cut_layer_shape(),
                           object->get_instance()->get_top_layer_shape()}) {
        idb::IdbLayerShape shape;
        source->clone(shape);
        shape.moveToLocation(origin);
        layer_shape(shape, owner);
      }
      return;
    }
    auto bottom = object->get_bottom_layer_shape();
    auto cut = object->get_cut_layer_shape();
    auto top = object->get_top_layer_shape();
    for (auto* shape : {&bottom, &cut, &top}) layer_shape(*shape, owner);
  };
  const auto pins = [&](idb::IdbPins* list, OwnerType type, OwnerId instance_index) {
    if (!list) return;
    uint32_t index = 0;
    for (auto* pin : list->get_pin_list()) {
      const auto path = index++;
      if (!pin) continue;
      const OwnerRef owner{.type = type, .owner_id = pin->get_id() ? pin->get_id() : (instance_index << 32U) | path};
      for (auto* shape : pin->get_port_box_list()) {
        if (shape) layer_shape(*shape, owner);
      }
      for (auto* placement : pin->get_via_list()) via(placement, physicalViaOwner(owner));
    }
  };

  if (auto* list = design.get_instance_list()) {
    OwnerId index = 0;
    for (auto* instance : list->get_instance_list()) {
      const auto path = index++;
      if (!instance || (!instance->is_placed() && !instance->is_fixed() && !instance->is_cover())) continue;
      pins(instance->get_pin_list(), OwnerType::kInstancePinPortShape, path);
      if (!instance->get_cell_master()) continue;
      const OwnerRef owner{.type = OwnerType::kObs, .owner_id = instance->get_id() ? instance->get_id() : path};
      instance->set_obs_box_list();
      for (auto* shape : instance->get_obs_box_list()) {
        if (shape) layer_shape(*shape, owner);
      }
    }
  }
  pins(design.get_io_pin_list(), OwnerType::kIoPinPortShape, 0);

  const auto nets = [&](auto* list, OwnerType type, const auto& emit) {
    if (!list) return;
    OwnerId index = 0;
    for (auto* net : list->get_net_list()) {
      const auto path = index++;
      if (!net || !net->get_wire_list()) continue;
      auto owner_id = path;
      if constexpr (requires { net->get_id(); }) {
        if (net->get_id()) owner_id = net->get_id();
      }
      const OwnerRef owner{.type = type, .owner_id = owner_id};
      for (auto* wire : net->get_wire_list()->get_wire_list()) {
        if (!wire) continue;
        for (auto* segment : wire->get_segment_list()) {
          if (segment) emit(*segment, owner);
        }
      }
    }
  };
  nets(design.get_net_list(), OwnerType::kNetWireSegment, [&](idb::IdbRegularWireSegment& segment, OwnerRef owner) {
    if (segment.get_layer() && (segment.is_wire() || (segment.is_rect() && segment.get_delta_rect()))) {
      auto box = segment.get_segment_rect();
      rect(segment.get_layer(), physicalRect(&box), owner);
    }
    for (auto* placement : segment.get_via_list()) via(placement, physicalViaOwner(owner));
  });
  nets(design.get_special_net_list(), OwnerType::kSpecialWireSegment, [&](idb::IdbSpecialWireSegment& segment, OwnerRef owner) {
    if (!segment.is_via()) rect(segment.get_layer(), specialWireRect(segment), owner);
    via(segment.get_via(), physicalViaOwner(owner));
  });
  if (auto* list = design.get_blockage_list()) {
    OwnerId index = 0;
    for (auto* blockage : list->get_blockage_list()) {
      const auto path = index++;
      if (auto* routing = dynamic_cast<idb::IdbRoutingBlockage*>(blockage)) {
        for (auto* box : routing->get_rect_list()) {
          rect(routing->get_layer(), physicalRect(box), {.type = OwnerType::kBlockage, .owner_id = path});
        }
      }
    }
  }
  if (auto* list = design.get_fill_list()) {
    OwnerId index = 0;
    for (auto* fill : list->get_fill_list()) {
      const OwnerRef owner{.type = OwnerType::kFill, .owner_id = index++};
      if (!fill) continue;
      if (fill->get_type() == idb::IdbFill::IdbFillType::kLayer && fill->get_layer()) {
        for (auto* box : fill->get_layer()->get_rect_list()) rect(fill->get_layer()->get_layer(), physicalRect(box), owner);
      } else if (fill->get_type() == idb::IdbFill::IdbFillType::kVia && fill->get_via()) {
        for (auto* origin : fill->get_via()->get_coordinate_list()) {
          if (origin) via(fill->get_via()->get_via(), owner, origin);
        }
      }
    }
  }
  if (auto* list = design.get_slot_list()) {
    OwnerId index = 0;
    for (auto* slot : list->get_slot_list()) {
      const OwnerRef owner{.type = OwnerType::kSlot, .owner_id = index++};
      if (slot) {
        for (auto* box : slot->get_rect_list()) rect(slot->get_layer(), physicalRect(box), owner);
      }
    }
  }
  store.clear_delta_events();
}

// public

void MetalInserter::initInst()
{
  if (_mi_instance == nullptr) {
    _mi_instance = new MetalInserter();
  }
}

MetalInserter& MetalInserter::getInst()
{
  if (_mi_instance == nullptr) {
    MJLOG.error(Loc::current(), "The instance not initialized!");
  }
  return *_mi_instance;
}

void MetalInserter::destroyInst()
{
  if (_mi_instance != nullptr) {
    delete _mi_instance;
    _mi_instance = nullptr;
  }
}

// function

void MetalInserter::insert(std::map<std::string, std::any> config_map)
{
  Monitor monitor;
  MJLOG.info(Loc::current(), "Starting...");

  MIModel mi_model = initMIModel(config_map);
  buildMetalFill(mi_model);
  writeMetalFill(mi_model);
  printResult(mi_model);

  MJLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

// private

#if 1  // 初始化

MIModel MetalInserter::initMIModel(std::map<std::string, std::any>& config_map)
{
  MIModel mi_model;
  setMIComParam(mi_model, config_map);
  initDatabaseInfo(mi_model);
  initMILayerList(mi_model);
  return mi_model;
}

void MetalInserter::setMIComParam(MIModel& mi_model, std::map<std::string, std::any>& config_map)
{
  MIComParam mi_com_param(100.0, 50.0, 0.10, 0.80);
  if (Utility::exist(config_map, std::string("-min_fill_layer"))) {
    mi_com_param.set_min_fill_layer(MJUTIL.getConfigValue<std::string>(config_map, "-min_fill_layer", ""));
  }
  if (Utility::exist(config_map, std::string("-max_fill_layer"))) {
    mi_com_param.set_max_fill_layer(MJUTIL.getConfigValue<std::string>(config_map, "-max_fill_layer", ""));
  }
  mi_model.set_mi_com_param(mi_com_param);
}

void MetalInserter::initDatabaseInfo(MIModel& mi_model)
{
  idb::IdbLayout* idb_layout = dmInst->get_idb_layout();
  if (idb_layout == nullptr || idb_layout->get_units() == nullptr || idb_layout->get_die() == nullptr || idb_layout->get_die()->get_bounding_box() == nullptr) {
    MJLOG.error(Loc::current(), "The idb layout data is incomplete!");
  }

  idb::IdbRect* die_rect = idb_layout->get_die()->get_bounding_box();
  mi_model.set_die(MIRect(die_rect->get_low_x(), die_rect->get_low_y(), die_rect->get_high_x(), die_rect->get_high_y()));
  mi_model.set_micron_dbu(idb_layout->get_units()->get_micron_dbu());
  mi_model.set_manufacture_grid(std::max(idb_layout->get_munufacture_grid(), 1));
  if (!mi_model.get_die().is_valid() || mi_model.get_micron_dbu() <= 0) {
    MJLOG.error(Loc::current(), "The iDB die or DBU is invalid!");
  }
}

void MetalInserter::initMILayerList(MIModel& mi_model)
{
  idb::IdbLayout* idb_layout = dmInst->get_idb_layout();
  if (idb_layout == nullptr || idb_layout->get_layers() == nullptr) {
    MJLOG.error(Loc::current(), "The iDB routing layer list is null!");
  }


  std::vector<idb::IdbLayer*>& idb_routing_layer_list = idb_layout->get_layers()->get_routing_layers();
  if (idb_routing_layer_list.empty()) {
    MJLOG.error(Loc::current(), "The iDB routing layer list is empty!");
  }

  MIComParam& mi_com_param = mi_model.get_mi_com_param();
  if (mi_com_param.get_min_fill_layer().empty()) {
    mi_com_param.set_min_fill_layer(idb_routing_layer_list.front()->get_name());
  }
  if (mi_com_param.get_max_fill_layer().empty()) {
    mi_com_param.set_max_fill_layer(idb_routing_layer_list.back()->get_name());
  }
  int32_t min_fill_layer_idx = getRoutingLayerIdx(idb_routing_layer_list, mi_com_param.get_min_fill_layer());
  int32_t max_fill_layer_idx = getRoutingLayerIdx(idb_routing_layer_list, mi_com_param.get_max_fill_layer());
  if (min_fill_layer_idx < 0 || max_fill_layer_idx < 0 || min_fill_layer_idx > max_fill_layer_idx) {
    MJLOG.error(Loc::current(), "The metal fill layer range is invalid: ", mi_com_param.get_min_fill_layer(), " to ", mi_com_param.get_max_fill_layer());
  }

  std::vector<ecc::geometry::GeometryLayerMetadata> geometry_layer_list;
  for (auto* layer : idb_routing_layer_list) {
    if (layer) geometry_layer_list.push_back({.layer_id = physicalLayerId(layer), .name = layer->get_name()});
  }
  std::vector<MILayer> mi_layer_list;
  for (int32_t layer_idx = min_fill_layer_idx; layer_idx <= max_fill_layer_idx; ++layer_idx) {
    idb::IdbLayer* idb_layer = idb_routing_layer_list[layer_idx];
    idb::IdbLayerRouting* idb_routing_layer = dynamic_cast<idb::IdbLayerRouting*>(idb_layer);
    if (idb_routing_layer == nullptr) {
      continue;
    }
    mi_layer_list.push_back(initMILayer(idb_routing_layer, geometry_layer_list));
  }
  if (mi_layer_list.empty()) {
    MJLOG.error(Loc::current(), "The iDB routing layer list is empty!");
  }
  mi_model.set_mi_layer_list(mi_layer_list);
}

int32_t MetalInserter::getRoutingLayerIdx(const std::vector<idb::IdbLayer*>& idb_routing_layer_list, const std::string& layer_name)
{
  for (int32_t layer_idx = 0; layer_idx < static_cast<int32_t>(idb_routing_layer_list.size()); ++layer_idx) {
    if (idb_routing_layer_list[layer_idx]->get_name() == layer_name) {
      return layer_idx;
    }
  }
  return -1;
}

MILayer MetalInserter::initMILayer(idb::IdbLayerRouting* idb_routing_layer, const std::vector<ecc::geometry::GeometryLayerMetadata>& geometry_layer_list)
{
  MILayer mi_layer;
  mi_layer.set_layer_name(idb_routing_layer->get_name());
  mi_layer.set_geometry_layer_idx(getGeometryLayerIdx(mi_layer.get_layer_name(), geometry_layer_list));
  mi_layer.set_is_horizontal(idb_routing_layer->is_horizontal());
  mi_layer.set_wire_width(idb_routing_layer->get_min_width());
  mi_layer.set_min_wire_length(std::max(mi_layer.get_wire_width(), getCeilDiv(getMinArea(idb_routing_layer), mi_layer.get_wire_width())));

  idb::IdbTrackGrid* prefer_track_grid = idb_routing_layer->get_prefer_track_grid();
  if (prefer_track_grid != nullptr && prefer_track_grid->get_track() != nullptr && prefer_track_grid->get_track()->get_pitch() > 0) {
    mi_layer.set_track_start(static_cast<int32_t>(prefer_track_grid->get_track()->get_start()));
    mi_layer.set_track_pitch(static_cast<int32_t>(prefer_track_grid->get_track()->get_pitch()));
  } else {
    mi_layer.set_track_start(idb_routing_layer->get_offset_prefer());
    mi_layer.set_track_pitch(idb_routing_layer->get_pitch_prefer());
  }
  mi_layer.set_max_spacing(getMaxSpacing(idb_routing_layer));
  if (mi_layer.get_geometry_layer_idx() < 0 || mi_layer.get_wire_width() <= 0 || mi_layer.get_track_pitch() <= 0) {
    MJLOG.error(Loc::current(), "The routing layer data is invalid: ", mi_layer.get_layer_name());
  }
  return mi_layer;
}

int32_t MetalInserter::getGeometryLayerIdx(const std::string& layer_name, const std::vector<ecc::geometry::GeometryLayerMetadata>& geometry_layer_list)
{
  for (const ecc::geometry::GeometryLayerMetadata& geometry_layer : geometry_layer_list) {
    if (geometry_layer.name == layer_name) {
      return static_cast<int32_t>(geometry_layer.layer_id);
    }
  }
  return -1;
}

int32_t MetalInserter::getMinArea(idb::IdbLayerRouting* idb_routing_layer)
{
  int32_t min_area = idb_routing_layer->get_area();
  idb::IdbMinEncloseAreaList* min_enclose_area_list = idb_routing_layer->get_min_enclose_area_list();
  if (min_enclose_area_list != nullptr) {
    for (const idb::IdbMinEncloseArea& min_enclose_area : min_enclose_area_list->get_min_area_list()) {
      if (min_enclose_area._area > 0 && (min_area <= 0 || min_enclose_area._area < min_area)) {
        min_area = min_enclose_area._area;
      }
    }
  }
  return std::max(min_area, 0);
}

int32_t MetalInserter::getCeilDiv(int32_t dividend, int32_t divisor)
{
  if (dividend <= 0 || divisor <= 0) {
    return 0;
  }
  return (dividend - 1) / divisor + 1;
}

int32_t MetalInserter::getMaxSpacing(idb::IdbLayerRouting* idb_routing_layer)
{
  int32_t max_spacing = 0;
  idb::IdbLayerSpacingList* spacing_list = idb_routing_layer->get_spacing_list();
  if (spacing_list != nullptr) {
    for (idb::IdbLayerSpacing* spacing : spacing_list->get_spacing_list()) {
      if (spacing != nullptr) {
        max_spacing = std::max(max_spacing, spacing->get_min_spacing());
      }
    }
  }
  std::shared_ptr<idb::IdbLayerSpacingTable> spacing_table = idb_routing_layer->get_spacing_table();
  if (spacing_table != nullptr && spacing_table->is_parallel() && spacing_table->get_parallel() != nullptr) {
    for (const std::vector<int32_t>& spacing_row : spacing_table->get_parallel()->get_spacing_table()) {
      for (int32_t spacing : spacing_row) {
        max_spacing = std::max(max_spacing, spacing);
      }
    }
  }
  return std::max(max_spacing, 0);
}

#endif

#if 1  // 构建


namespace {

bool isMetalShape(ecc::geometry::OwnerType owner_type)
{
  return owner_type == ecc::geometry::OwnerType::kNetWireSegment || owner_type == ecc::geometry::OwnerType::kSpecialWireSegment
         || owner_type == ecc::geometry::OwnerType::kVia || owner_type == ecc::geometry::OwnerType::kPinPortShape
         || owner_type == ecc::geometry::OwnerType::kFill || owner_type == ecc::geometry::OwnerType::kObs
         || owner_type == ecc::geometry::OwnerType::kInstancePinPortShape || owner_type == ecc::geometry::OwnerType::kIoPinPortShape;
}

bool isIgnoredShape(ecc::geometry::OwnerType owner_type)
{
  return owner_type == ecc::geometry::OwnerType::kDie || owner_type == ecc::geometry::OwnerType::kCore || owner_type == ecc::geometry::OwnerType::kRow
         || owner_type == ecc::geometry::OwnerType::kTrackGrid || owner_type == ecc::geometry::OwnerType::kGCellGrid;
}

class IdbMetalFillSource final : public MetalFillSource
{
 public:
  using SpacingLookup = std::function<int32_t(const MILayer&, int32_t, int32_t)>;
  IdbMetalFillSource(ecc::geometry::GeometryStore& geometry, SpacingLookup spacing)
      : _geometry(geometry), _spacing(std::move(spacing))
  {
  }

  std::vector<MetalFillOccupancy> query(const MILayer& layer, const MIRect& region) const override
  {
    std::vector<MetalFillOccupancy> result;
    for (const auto id : _geometry.query_intersect(static_cast<ecc::geometry::LayerId>(layer.get_geometry_layer_idx()),
             {region.get_ll_x(), region.get_ll_y(), region.get_ur_x(), region.get_ur_y()})) {
      const auto owner = _geometry.owner_of(id).type;
      if (const auto* shape = _geometry.find_shape(id)) {
        const auto& rect = shape->bbox;
        result.push_back({{rect.lx, rect.ly, rect.hx, rect.hy}, isMetalShape(owner), !isIgnoredShape(owner)});
      }
    }
    return result;
  }

  int32_t spacing(const MILayer& layer, int32_t width, int32_t parallel_length) const override
  {
    return _spacing(layer, width, parallel_length);
  }

 private:
  ecc::geometry::GeometryStore& _geometry;
  SpacingLookup _spacing;
};

}  // namespace

void MetalInserter::buildMetalFill(MIModel& mi_model)
{
  ecc::geometry::GeometryStore geometry_store;
  buildGeometryStore(geometry_store);
  const IdbMetalFillSource source(geometry_store, [&](const MILayer& layer, int32_t width, int32_t parallel_length) {
    auto* routing_layer = getRoutingLayer(layer.get_layer_name());
    return std::max(getDefaultSpacing(routing_layer, width), getPRLSpacing(routing_layer, width, parallel_length));
  });
  MetalFillKernel::build(mi_model, source);
}

void MetalInserter::buildGeometryStore(ecc::geometry::GeometryStore& geometry_store)
{
  idb::IdbDesign* idb_design = dmInst->get_idb_design();
  idb::IdbLayout* idb_layout = dmInst->get_idb_layout();
  if (idb_design == nullptr || idb_layout == nullptr) {
    MJLOG.error(Loc::current(), "The iDB design or layout is null!");
  }
  collectIdbMetalObstacles(*idb_design, geometry_store);
}

idb::IdbLayerRouting* MetalInserter::getRoutingLayer(const std::string& layer_name)
{
  idb::IdbLayout* idb_layout = dmInst->get_idb_layout();
  if (idb_layout == nullptr || idb_layout->get_layers() == nullptr) {
    MJLOG.error(Loc::current(), "The iDB layer list is null!");
  }
  idb::IdbLayer* idb_layer = idb_layout->get_layers()->find_layer(layer_name);
  idb::IdbLayerRouting* idb_routing_layer = dynamic_cast<idb::IdbLayerRouting*>(idb_layer);
  if (idb_routing_layer == nullptr) {
    MJLOG.error(Loc::current(), "The routing layer is null: ", layer_name);
  }
  return idb_routing_layer;
}

int32_t MetalInserter::getDefaultSpacing(idb::IdbLayerRouting* idb_routing_layer, int32_t wire_width)
{
  int32_t default_spacing = 0;
  idb::IdbLayerSpacingList* spacing_list = idb_routing_layer->get_spacing_list();
  if (spacing_list == nullptr) {
    return default_spacing;
  }
  for (idb::IdbLayerSpacing* spacing : spacing_list->get_spacing_list()) {
    if (spacing == nullptr) {
      continue;
    }
    if (spacing->get_spacing_type() == idb::IdbLayerSpacingType::kSpacingDefault) {
      default_spacing = std::max(default_spacing, spacing->get_min_spacing());
    } else if (spacing->get_spacing_type() == idb::IdbLayerSpacingType::kSpacingRange && spacing->get_min_width() <= wire_width
               && wire_width <= spacing->get_max_width()) {
      default_spacing = std::max(default_spacing, spacing->get_min_spacing());
    }
  }
  return default_spacing;
}

int32_t MetalInserter::getPRLSpacing(idb::IdbLayerRouting* idb_routing_layer, int32_t wire_width, int32_t parallel_length)
{
  std::shared_ptr<idb::IdbLayerSpacingTable> spacing_table = idb_routing_layer->get_spacing_table();
  if (spacing_table == nullptr || !spacing_table->is_parallel() || spacing_table->get_parallel() == nullptr) {
    return 0;
  }
  return spacing_table->get_parallel_spacing(wire_width, std::max(parallel_length, 0));
}

void MetalInserter::writeMetalFill(MIModel& mi_model)
{
  idb::IdbDesign* idb_design = dmInst->get_idb_design();
  idb::IdbLayout* idb_layout = dmInst->get_idb_layout();
  if (idb_design == nullptr || idb_design->get_fill_list() == nullptr || idb_layout == nullptr || idb_layout->get_layers() == nullptr) {
    MJLOG.error(Loc::current(), "The iDB metal fill data is null!");
  }

  for (MILayer& mi_layer : mi_model.get_mi_layer_list()) {
    if (mi_layer.get_fill_rect_list().empty()) {
      continue;
    }
    idb::IdbLayer* idb_layer = idb_layout->get_layers()->find_layer(mi_layer.get_layer_name());
    idb::IdbFillLayer* idb_fill_layer = idb_design->get_fill_list()->add_fill_layer(idb_layer);
    for (const MIRect& fill_rect : mi_layer.get_fill_rect_list()) {
      idb_fill_layer->add_rect(fill_rect.get_ll_x(), fill_rect.get_ll_y(), fill_rect.get_ur_x(), fill_rect.get_ur_y());
    }
  }
}

void MetalInserter::printResult(MIModel& mi_model)
{
  MJLOG.info(Loc::current(), MJUTIL.getSpaceByTabNum(0), "MJ insertMetal");
  MJLOG.info(Loc::current(), MJUTIL.getSpaceByTabNum(1), "density_window_size_micron: ", mi_model.get_mi_com_param().get_density_window_size_micron());
  MJLOG.info(Loc::current(), MJUTIL.getSpaceByTabNum(1), "density_window_step_micron: ", mi_model.get_mi_com_param().get_density_window_step_micron());
  MJLOG.info(Loc::current(), MJUTIL.getSpaceByTabNum(1), "min_fill_layer: ", mi_model.get_mi_com_param().get_min_fill_layer());
  MJLOG.info(Loc::current(), MJUTIL.getSpaceByTabNum(1), "max_fill_layer: ", mi_model.get_mi_com_param().get_max_fill_layer());
  MJLOG.info(Loc::current(), MJUTIL.getSpaceByTabNum(1), "inserted_metal_num: ", mi_model.get_inserted_metal_num());
  for (MILayer& mi_layer : mi_model.get_mi_layer_list()) {
    printLayerResult(mi_model, mi_layer);
  }
}

void MetalInserter::printLayerResult(MIModel& mi_model, MILayer& mi_layer)
{
  double min_density = 0.0;
  double max_density = 0.0;
  std::vector<MIDensityWindow>& density_window_list = mi_layer.get_density_window_list();
  if (!density_window_list.empty()) {
    min_density = density_window_list.front().get_density();
  }
  for (const MIDensityWindow& density_window : density_window_list) {
    min_density = std::min(min_density, density_window.get_density());
    max_density = std::max(max_density, density_window.get_density());
  }
  MJLOG.info(Loc::current(), MJUTIL.getSpaceByTabNum(1), mi_layer.get_layer_name(), " inserted_metal_num: ", mi_layer.get_inserted_metal_num(),
             " window_min_density: ", min_density, " window_max_density: ", max_density);
}

#endif

MetalInserter* MetalInserter::_mi_instance = nullptr;

}  // namespace imj
