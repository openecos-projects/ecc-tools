// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include "DRCInterfaceEccdb.h"
#include "DRCInterface.hpp"
#include "DRCInterfaceEccdbDetail.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <entt/container/dense_map.hpp>

#include "CutLayer.hpp"
#include "DataManager.hpp"
#include "Database.hpp"
#include "Direction.hpp"
#include "EndOfLineSpacingRule.hpp"
#include "RoutingLayer.hpp"
#include "ViolationType.hpp"
#include "context/DatabaseContext.h"
#include "design/DesignStore.h"
#include "design/GeometryTransform.h"
#include "adapters/common/PolygonRectDecomposer.h"
#include "library/LibraryStore.h"
#include "service/geometry/PhysicalDesignService.h"
#include "service/geometry/RouteViaArray.h"
#include "tech/TechStore.h"

namespace idrc {
namespace {

using eccdb_detail::EccdbLayerTable;
using Source = ids::Shape::SourceType;


bool isPadMaster(eccdb::LibraryCellMasterType type)
{
  return type >= eccdb::LibraryCellMasterType::kPad && type <= eccdb::LibraryCellMasterType::kPadAreaIo;
}

bool isBlockMaster(eccdb::LibraryCellMasterType type)
{
  return type == eccdb::LibraryCellMasterType::kBlock || type == eccdb::LibraryCellMasterType::kBlockBlackbox
         || type == eccdb::LibraryCellMasterType::kBlockSoft;
}

eccdb::Rect boundingBox(const std::vector<eccdb::Rect>& rects)
{
  eccdb::Rect box;
  bool first = true;
  for (const auto& rect : rects) {
    box = first ? rect : box.united(rect);
    first = false;
  }
  return box;
}

struct LayeredRect
{
  eccdb::TechLayerId layer;
  eccdb::Rect rect;
};

struct ViaShapes
{
  std::vector<LayeredRect> routing;
  std::vector<LayeredRect> cut;
};

ViaShapes techViaShapes(const eccdb::TechStore& tech, eccdb::TechViaMasterId via_id, eccdb::Point origin)
{
  ViaShapes shapes;
  const auto& geometry = tech.viaMasterStorage().geometry(via_id);
  auto append = [&](eccdb::TechLayerId layer, const std::vector<eccdb::Rect>& rects, bool cut) {
    for (const auto& rect : rects) {
      LayeredRect placed{.layer = layer, .rect = rect.offset(origin.x, origin.y)};
      if (cut) {
        shapes.cut.push_back(placed);
      } else {
        shapes.routing.push_back(placed);
      }
    }
  };
  append(geometry.bottom_layer.layer(), eccdb::geometryRects(geometry.bottom_geometry), false);
  append(eccdb::TechLayerId{geometry.cut_layer.entity()}, eccdb::geometryRects(geometry.cut_geometry), true);
  append(geometry.top_layer.layer(), eccdb::geometryRects(geometry.top_geometry), false);
  return shapes;
}

struct NetSkipInfo
{
  bool skip = false;
  int32_t port_pin_count = 0;
};

using NetSkipCache = entt::dense_map<uint64_t, NetSkipInfo>;
using NetIndexMap = entt::dense_map<uint64_t, int32_t>;

NetSkipInfo analyzeNetSkip(const eccdb::DesignStore& design, const eccdb::LibraryStore& library,
                           eccdb::DesignNetId net)
{
  NetSkipInfo info;
  if (!net) {
    info.skip = true;
    return info;
  }
  const auto& netlist = design.netlistStorage();
  const auto io_pins = netlist.blockTerms(net);
  const auto instance_pins = netlist.instanceTerms(net);
  const bool has_io_pin = io_pins.size() == 1;
  bool has_io_cell = false;
  if (instance_pins.size() == 1) {
    const auto& instance = netlist.instance(netlist.instanceTerm(instance_pins.front()).instance);
    const auto& master = library.cellMasterStorage().cellMaster(instance.master);
    has_io_cell = isPadMaster(master.type);
  }
  if (has_io_pin && has_io_cell) {
    info.skip = true;
    return info;
  }

  for (const auto pin_id : instance_pins) {
    const auto& pin = netlist.instanceTerm(pin_id);
    if (library.masterTermStorage().masterTerm(pin.master_term).ports.empty()) {
      continue;
    }
    ++info.port_pin_count;
  }
  for (const auto pin_id : io_pins) {
    if (netlist.blockPins(pin_id).empty()) {
      continue;
    }
    ++info.port_pin_count;
  }
  info.skip = info.port_pin_count <= 1;
  return info;
}

bool netIsSkipping(const eccdb::DesignStore& design, const eccdb::LibraryStore& library, eccdb::DesignNetId net,
                   NetSkipCache& cache)
{
  if (!net) {
    return true;
  }
  const auto key = net.packed();
  auto it = cache.find(key);
  if (it == cache.end()) {
    it = cache.emplace(key, analyzeNetSkip(design, library, net)).first;
  }
  return it->second.skip;
}

NetIndexMap netIndexMap(const eccdb::DesignStore& design)
{
  NetIndexMap map;
  int32_t index = 0;
  for (const auto net_id : design.netlistStorage().regularNets()) {
    map.emplace(net_id.packed(), index++);
  }
  for (const auto net_id : design.netlistStorage().specialNets()) {
    map.emplace(net_id.packed(), index++);
  }
  return map;
}

int32_t netIndex(eccdb::DesignNetId net, const NetIndexMap& net_index_map)
{
  if (!net) {
    return -1;
  }
  const auto it = net_index_map.find(net.packed());
  return it == net_index_map.end() ? -1 : it->second;
}

eccdb::DesignNetId instancePinNet(const eccdb::DesignInstanceTerm& pin)
{
  return pin.net;
}

eccdb::DesignNetId ioPinNet(const eccdb::DesignBlockTerm& pin)
{
  return pin.net;
}

void appendShape(std::vector<ids::Shape>& shape_list, const EccdbLayerTable& layers, eccdb::TechLayerId layer,
                 eccdb::Rect rect, int32_t net_idx, Source source = Source::kUnknown)
{
  const auto* index = layers.find(layer);
  if (index == nullptr || index->wrap_idx < 0) {
    return;
  }
  ids::Shape shape;
  shape.net_idx = net_idx;
  shape.ll_x = rect.ll_x;
  shape.ll_y = rect.ll_y;
  shape.ur_x = rect.ur_x;
  shape.ur_y = rect.ur_y;
  shape.layer_idx = index->wrap_idx;
  shape.is_routing = index->routing;
  shape.source_type = source;
  shape_list.push_back(shape);
}

// Project the effective path rule onto each emitted metal layer. In
// particular the upper via enclosure need not be on the path entry layer.
void applyRouteSpacing(std::span<ids::Shape> shapes, const eccdb::PhysicalDesignService& physical,
                       const EccdbLayerTable& layers, eccdb::PhysicalNdrReference rule,
                       uint32_t flags, const eccdb::DesignRouteShapeAttributes* attributes)
{
  if ((flags & eccdb::DesignWirePathFlag::kTaper) != 0) {
    return;
  }
  const auto& design = physical.design().routingStorage();
  const auto& tech = physical.tech().nonDefaultRuleStorage();
  if ((flags & eccdb::DesignWirePathFlag::kHasTaperRule) != 0) {
    rule = {};
    rule.design_rule = design.findNonDefaultRule(attributes->taper_rule);
    if (!rule.design_rule) {
      rule.tech_rule = tech.findNonDefaultRule(attributes->taper_rule);
    }
  }

  const auto project = [&](const auto& entries, bool hard, uint32_t has_spacing) {
    for (const auto& entry : entries) {
      const auto layer = layers.routingWrapIdx(eccdb::TechRoutingLayerId{entry.layer.entity()});
      for (auto& shape : shapes) {
        if (shape.is_routing && shape.layer_idx == layer) {
          shape.ndr_spacing = (entry.flags & has_spacing) ? entry.spacing : 0;
          shape.hard_spacing = hard;
        }
      }
    }
  };
  if (rule.design_rule) {
    const auto& ndr = design.nonDefaultRule(rule.design_rule);
    project(ndr.layer_rules, ndr.flags & eccdb::DesignNonDefaultRuleFlag::kHardSpacing, eccdb::DesignNdrLayerRuleFlag::kHasSpacing);
  } else if (rule.tech_rule) {
    project(tech.routingRules(rule.tech_rule), tech.nonDefaultRule(rule.tech_rule).isHardSpacing(), eccdb::TechNdrRoutingRuleFlag::kHasSpacing);
  }
}

void appendViaRoutingBoundingBoxes(std::vector<ids::Shape>& shape_list, const EccdbLayerTable& layers, const ViaShapes& shapes, int32_t net_idx)
{
  std::vector<std::pair<eccdb::TechLayerId, std::vector<eccdb::Rect>>> routing_by_layer;
  for (const auto& shape : shapes.routing) {
    auto it = std::find_if(routing_by_layer.begin(), routing_by_layer.end(),
                           [&](const auto& entry) { return entry.first == shape.layer; });
    if (it == routing_by_layer.end()) {
      routing_by_layer.push_back({shape.layer, {shape.rect}});
    } else {
      it->second.push_back(shape.rect);
    }
  }
  for (const auto& [layer, rects] : routing_by_layer) {
    appendShape(shape_list, layers, layer, boundingBox(rects), net_idx, Source::kInstancePin);
  }
  for (const auto& shape : shapes.cut) {
    appendShape(shape_list, layers, shape.layer, shape.rect, net_idx, Source::kInstancePin);
  }
}

void collectPortGeometry(const eccdb::TechStore& tech,
                         const EccdbLayerTable& layers, const eccdb::LibraryMasterPort& port, eccdb::Point origin,
                         eccdb::DesignOrientation orient, uint32_t width, uint32_t height, std::vector<LayeredRect>& routing,
                         std::vector<LayeredRect>& cut, std::vector<ViaShapes>& vias)
{
  for (const auto& clause : port.layer_clauses) {
    const auto* index = layers.find(clause.layer);
    for (const auto& rect : eccdb::geometryRects(clause.geometry)) {
      LayeredRect placed{.layer = clause.layer, .rect = placeMasterRect(rect, origin, orient, width, height)};
      if (index != nullptr && index->cut) {
        cut.push_back(placed);
      } else {
        routing.push_back(placed);
      }
    }
  }
  for (const auto& via : port.vias) {
    auto shapes = techViaShapes(tech, via.via, via.origin);
    for (auto* side : {&shapes.routing, &shapes.cut}) {
      for (auto& geometry : *side) geometry.rect = placeMasterRect(geometry.rect, origin, orient, width, height);
    }
    vias.push_back(std::move(shapes));
  }
}

using MacroPinRectMap = std::map<std::pair<int32_t, bool>, std::vector<PlanarRect>>;

void appendMacroPinRect(MacroPinRectMap& pin_rects, const EccdbLayerTable& layers, const LayeredRect& shape)
{
  const auto* index = layers.find(shape.layer);
  if (index == nullptr || index->wrap_idx < 0) {
    return;
  }
  pin_rects[{index->wrap_idx, index->routing}].emplace_back(shape.rect.ll_x, shape.rect.ll_y, shape.rect.ur_x,
                                                             shape.rect.ur_y);
}

MacroPinRectMap collectMacroPinRects(const eccdb::DesignStore& design, const eccdb::TechStore& tech,
                                     const eccdb::LibraryStore& library, const EccdbLayerTable& layers,
                                     eccdb::DesignInstanceId instance_id, const eccdb::DesignInstance& instance,
                                     const eccdb::LibraryCellMaster& master)
{
  MacroPinRectMap pin_rects;
  const auto& netlist = design.netlistStorage();
  const auto width = master.width;
  const auto height = master.height;
  for (const auto pin_id : netlist.instanceTerms(instance_id)) {
    const auto& pin = netlist.instanceTerm(pin_id);
    const auto& term = library.masterTermStorage().masterTerm(pin.master_term);
    for (const auto port_id : term.ports) {
      const auto& port = library.masterPortStorage().masterPort(port_id);
      for (const auto& clause : port.layer_clauses) {
        for (const auto local : eccdb::geometryRects(clause.geometry)) {
          appendMacroPinRect(pin_rects, layers,
                             {.layer = clause.layer,
                              .rect = placeMasterRect(local, instance.origin, instance.orientation, width, height)});
        }
      }
      for (const auto& via : port.vias) {
        // Expand in master-local coordinates first, then transform every
        // rectangle. Transforming only the VIA origin loses W/E rotation of
        // non-square metal or cut rectangles.
        const auto local_via = techViaShapes(tech, via.via, via.origin);
        const auto append_placed = [&](const std::vector<LayeredRect>& local_shapes) {
          for (const auto& local : local_shapes) {
            appendMacroPinRect(pin_rects, layers,
                               {.layer = local.layer,
                                .rect = placeMasterRect(local.rect, instance.origin, instance.orientation, width, height)});
          }
        };
        append_placed(local_via.routing);
        append_placed(local_via.cut);
      }
    }
  }
  return pin_rects;
}

PlanarRect planarRect(eccdb::Rect rect)
{
  return PlanarRect{rect.ll_x, rect.ll_y, rect.ur_x, rect.ur_y};
}

void appendMacroObs(std::vector<MacroObs>& macro_obs_list, const eccdb::DesignStore& design,
                    const eccdb::TechStore& tech, const eccdb::LibraryStore& library,
                    const EccdbLayerTable& layers)
{
  const eccdb::PhysicalDesignService physical(tech, library, design);
  const auto& netlist = design.netlistStorage();
  for (const auto instance_id : netlist.instances()) {
    if (!physical.isPlaced(instance_id)) {
      continue;
    }
    const auto& instance = netlist.instance(instance_id);
    const auto& master = library.cellMasterStorage().cellMaster(instance.master);
    if (!isBlockMaster(master.type) || !library.cellMasterStorage().hasObs(instance.master)) {
      continue;
    }

    const auto pin_rects = collectMacroPinRects(design, tech, library, layers, instance_id, instance, master);
    const auto& obs = library.cellMasterStorage().obs(instance.master);
    const auto width = master.width;
    const auto height = master.height;
    MacroObs macro_obs;
    for (const auto& clause : obs.layer_clauses) {
      if ((clause.flags & eccdb::LibraryObsLayerFlag::kHasSpacing) == 0u) {
        continue;
      }
      const auto* index = layers.find(clause.layer);
      if (index == nullptr || index->wrap_idx < 0) {
        continue;
      }

      const auto local_rects = eccdb::geometryRects(clause.geometry);
      if (local_rects.empty()) {
        continue;
      }

      MacroObsLayer layer;
      layer.layer_idx = index->wrap_idx;
      layer.is_routing = index->routing;
      layer.min_spacing = clause.spacing;
      layer.obs_rect_list.reserve(local_rects.size());
      std::vector<eccdb::Rect> placed_rects;
      placed_rects.reserve(local_rects.size());
      for (const auto local : local_rects) {
        const auto placed = placeMasterRect(local, instance.origin, instance.orientation, width, height);
        placed_rects.push_back(placed);
        layer.obs_rect_list.push_back(planarRect(placed));
      }
      layer.bounding_box = planarRect(boundingBox(placed_rects));
      if (const auto found = pin_rects.find({layer.layer_idx, layer.is_routing}); found != pin_rects.end()) {
        layer.pin_rect_list = found->second;
      }
      // Do not coalesce clauses: LEF permits multiple clauses on one layer
      // with distinct spacing semantics.
      macro_obs.obs_layer_list.push_back(std::move(layer));
    }
    if (!macro_obs.obs_layer_list.empty()) {
      macro_obs_list.push_back(std::move(macro_obs));
    }
  }
}


}  // namespace

class EccdbDrcSource final : public DRCDesignSource
{
 public:
  EccdbDrcSource(eccdb::DesignStore& design, eccdb::TechStore& tech, eccdb::LibraryStore& library)
      : _design(&design), _tech(&tech), _library(&library) {}

  void beginRun() override;
  void endRun() noexcept override;
  void wrapDatabase() override;
  int32_t regularNetCount() const override { return _regular_net_count; }
  std::string netName(int32_t net_idx, bool initialized) const override;
  bool isPgNet(int32_t net_idx) const override
  {
    return net_idx >= 0 && static_cast<size_t>(net_idx) < _pg_nets.size() && _pg_nets[net_idx];
  }
  std::vector<ids::Shape> environmentShapes(std::set<size_t>* obs_shape_idx_set,
                                            std::vector<ExceptPgNetBlockage>* except_pgnet) const override;
  std::vector<ids::Shape> resultShapes() const override;

 private:
  eccdb::DesignStore* _design;
  eccdb::TechStore* _tech;
  eccdb::LibraryStore* _library;
  int32_t _regular_net_count = 0;
  std::vector<std::string> _net_names;
  std::vector<bool> _pg_nets;
};

void EccdbDrcSource::beginRun()
{
  endRun();
  const auto& netlist = _design->netlistStorage();
  const auto regular = netlist.regularNets();
  const auto special = netlist.specialNets();
  _regular_net_count = static_cast<int32_t>(regular.size());
  _net_names.reserve(regular.size() + special.size());
  _pg_nets.reserve(regular.size() + special.size());
  const auto append_net = [&](const eccdb::DesignNet& net, bool is_special) {
    using Use = eccdb::DesignSignalUse;
    _net_names.push_back(net.name);
    _pg_nets.push_back(net.use == Use::kPower || net.use == Use::kGround || (is_special && net.use == Use::kNone));
  };
  for (const auto net : regular) {
    append_net(netlist.net(net), false);
  }
  for (const auto net : special) {
    append_net(netlist.net(net), true);
  }
}

void EccdbDrcSource::endRun() noexcept
{
  _regular_net_count = 0;
  _net_names.clear();
  _pg_nets.clear();
}

std::string EccdbDrcSource::netName(int32_t net_idx, bool initialized) const
{
  if (net_idx == -1) {
    return "obs";
  }
  if (initialized) {
    if (net_idx >= 0 && static_cast<size_t>(net_idx) < _net_names.size()) {
      return _net_names[static_cast<size_t>(net_idx)];
    }
  } else {
    const auto& netlist = _design->netlistStorage();
    const auto regular = netlist.regularNets();
    if (net_idx >= 0 && net_idx < static_cast<int32_t>(regular.size())) {
      return netlist.net(regular[static_cast<size_t>(net_idx)]).name;
    }
    const auto special = netlist.specialNets();
    const auto special_idx = net_idx - static_cast<int32_t>(regular.size());
    if (special_idx >= 0 && special_idx < static_cast<int32_t>(special.size())) {
      return netlist.net(special[static_cast<size_t>(special_idx)]).name;
    }
  }
  return "<invalid_eccdb_net:" + std::to_string(net_idx) + ">";
}

void EccdbDrcSource::wrapDatabase()
{
  if (_design == nullptr || _tech == nullptr || _library == nullptr) {
    DRCLOG.error(Loc::current(), "EccDB design source is incomplete.");
    return;
  }

  const auto& design = *_design;
  const auto& tech = *_tech;
  const EccdbLayerTable layers(tech);

  eccdb_detail::wrapTechnology(design, tech, layers);

  // MacroObs shares the DesignStore coordinate system already consumed by
  // environmentShapes() and resultShapes(). In particular, do not apply an
  // independent DIE-origin translation here.
  appendMacroObs(DRCDM.getDatabase().get_macro_obs_list(), design, tech, *_library, layers);
}

std::vector<ids::Shape> EccdbDrcSource::environmentShapes(std::set<size_t>* obs_shape_idx_set,
                                                           std::vector<ExceptPgNetBlockage>* except_pgnet) const
{
  std::vector<ids::Shape> env_shape_list;
  if (_design == nullptr || _tech == nullptr || _library == nullptr) {
    DRCLOG.error(Loc::current(), "EccDB design source is incomplete.");
    return env_shape_list;
  }

  const auto& design = *_design;
  const auto& tech = *_tech;
  const auto& library = *_library;
  const EccdbLayerTable layers(tech);
  const eccdb::PhysicalDesignService physical(tech, library, design);
  const NetIndexMap net_index_map = netIndexMap(design);
  NetSkipCache skip_cache;

  // Record ranges in the placed pin projection only for components named by a blockage.
  // This reuses the transformed port rectangles and via enclosures, including unconnected pins.
  std::vector<const eccdb::DesignBlockage*> blockages;
  entt::dense_map<uint64_t, std::pair<size_t, size_t>> component_pins;
  const auto collect_blockage = [&](auto, const eccdb::DesignBlockage& blockage) {
    if (blockage.flags & (eccdb::DesignBlockageFlag::kSlots | eccdb::DesignBlockageFlag::kFills)) {
      return;
    }
    blockages.push_back(&blockage);
    if (blockage.component) {
      component_pins.try_emplace(blockage.component.packed());
    }
  };
  physical.forEachRoutingBlockage(collect_blockage);
  physical.forEachCutBlockage(collect_blockage);

  for (const auto instance_id : design.netlistStorage().instances()) {
    if (!physical.isPlaced(instance_id)) {
      continue;
    }
    const auto& instance = design.netlistStorage().instance(instance_id);
    const auto& master = library.cellMasterStorage().cellMaster(instance.master);
    const auto width = master.width;
    const auto height = master.height;

    const auto append_obstruction = [&](eccdb::TechLayerId layer, eccdb::Rect rect) {
      const auto shape_index = env_shape_list.size();
      appendShape(env_shape_list, layers, layer, rect, -1, Source::kInstanceObs);
      if (obs_shape_idx_set != nullptr && env_shape_list.size() != shape_index && env_shape_list.back().is_routing) {
        obs_shape_idx_set->insert(shape_index);
      }
    };
    const eccdb::PhysicalGeometryVisitor obstruction{
        .rectangle = [&](const auto& rect) { append_obstruction(rect.layer, rect.rectangle); },
        .polygon = [&](const auto& polygon) {
          for (const auto& rect : eccdb::decomposePolygonToRectangles(polygon.points)) append_obstruction(polygon.layer, rect);
        }};
    auto master_obstruction = obstruction;
    master_obstruction.via = [&](const auto& via) { eccdb::visitViaPlacement(physical, via, obstruction); };
    physical.forEachPlacedMasterObstructionGeometry(instance_id, master_obstruction);
    const auto pin_begin = env_shape_list.size();

    for (const auto pin_id : design.netlistStorage().instanceTerms(instance_id)) {
      const auto& pin = design.netlistStorage().instanceTerm(pin_id);
      int32_t net_idx = -1;
      const auto pin_net = instancePinNet(pin);
      if (const auto special_net = design.netlistStorage().specialNetForInstanceTerm(pin_id)) {
        net_idx = netIndex(special_net, net_index_map);
      } else if (!netIsSkipping(design, library, pin_net, skip_cache)) {
        net_idx = netIndex(pin_net, net_index_map);
      }

      const auto& term = library.masterTermStorage().masterTerm(pin.master_term);
      for (const auto port_id : term.ports) {
        std::vector<LayeredRect> routing;
        std::vector<LayeredRect> cut;
        std::vector<ViaShapes> vias;
        collectPortGeometry(tech, layers, library.masterPortStorage().masterPort(port_id), instance.origin, instance.orientation, width,
                            height, routing, cut, vias);
        for (const auto& shape : routing) {
          appendShape(env_shape_list, layers, shape.layer, shape.rect, net_idx, Source::kInstancePin);
        }
        for (const auto& shape : cut) {
          appendShape(env_shape_list, layers, shape.layer, shape.rect, net_idx, Source::kInstancePin);
        }
        for (const auto& via : vias) {
          appendViaRoutingBoundingBoxes(env_shape_list, layers, via, net_idx);
        }
      }
    }
    if (auto it = component_pins.find(instance_id.packed()); it != component_pins.end()) {
      it->second = {pin_begin, env_shape_list.size()};
    }
  }

  for (const auto pin_id : design.netlistStorage().blockTerms()) {
    const auto& io_pin = design.netlistStorage().blockTerm(pin_id);
    int32_t net_idx = -1;
    const auto pin_net = ioPinNet(io_pin);
    if (io_pin.special_net) {
      net_idx = netIndex(io_pin.special_net, net_index_map);
    } else if (!netIsSkipping(design, library, pin_net, skip_cache)) {
      net_idx = netIndex(pin_net, net_index_map);
    }
    for (const auto block_pin_id : design.netlistStorage().blockPins(pin_id)) {
      const auto& block_pin = design.netlistStorage().blockPin(block_pin_id);
      if (block_pin.placement_status == eccdb::DesignPlacementStatus::kUnplaced
          && (block_pin.flags & eccdb::DesignBlockPinFlag::kHasPlacement) == 0) {
        continue;
      }
      const eccdb::PhysicalGeometryVisitor shapes{
          .rectangle = [&](const auto& rect) { appendShape(env_shape_list, layers, rect.layer, rect.rectangle, net_idx, Source::kIOPin); },
          .polygon = [&](const auto& polygon) {
            for (const auto& rect : eccdb::decomposePolygonToRectangles(polygon.points)) {
              appendShape(env_shape_list, layers, polygon.layer, rect, net_idx, Source::kIOPin);
            }
          }};
      auto pin_shapes = shapes;
      pin_shapes.via = [&](const auto& via) { eccdb::visitViaPlacement(physical, via, shapes); };
      physical.forEachBlockPinGeometry(block_pin_id, pin_shapes);
    }
  }

  for (const auto* blockage : blockages) {
    const auto* index = layers.find(blockage->layer);
    if (index == nullptr || index->wrap_idx < 0) {
      continue;
    }
    GTLPolySetInt blocked;
    for (const auto& rect : eccdb::geometryRects(blockage->geometry)) {
      blocked += GTLRectInt(rect.ll_x, rect.ll_y, rect.ur_x, rect.ur_y);
    }
    if (blockage->component) {
      const auto [begin, end] = component_pins.at(blockage->component.packed());
      GTLPolySetInt pins;
      for (size_t i = begin; i < end; ++i) {
        const auto& pin = env_shape_list[i];
        if (pin.layer_idx == index->wrap_idx && pin.is_routing == index->routing) {
          pins += GTLRectInt(pin.ll_x, pin.ll_y, pin.ur_x, pin.ur_y);
        }
      }
      blocked -= pins;
    }
    std::vector<GTLRectInt> rectangles;
    gtl::get_max_rectangles(rectangles, blocked);
    for (const auto& rect : rectangles) {
      ids::Shape shape{.ll_x = gtl::xl(rect), .ll_y = gtl::yl(rect), .ur_x = gtl::xh(rect), .ur_y = gtl::yh(rect),
                       .layer_idx = index->wrap_idx, .is_routing = index->routing};
      if (blockage->flags & eccdb::DesignBlockageFlag::kExceptPgNet) {
        if (except_pgnet != nullptr) {
          except_pgnet->push_back({shape, std::max(0, blockage->spacing)});
        }
      } else {
        if (obs_shape_idx_set != nullptr) {
          obs_shape_idx_set->insert(env_shape_list.size());
        }
        env_shape_list.push_back(shape);
      }
    }
  }

  return env_shape_list;
}

std::vector<ids::Shape> EccdbDrcSource::resultShapes() const
{
  std::vector<ids::Shape> result_shape_list;
  if (_design == nullptr || _tech == nullptr || _library == nullptr) {
    DRCLOG.error(Loc::current(), "EccDB design source is incomplete.");
    return result_shape_list;
  }

  const auto& design = *_design;
  const auto& tech = *_tech;
  const auto& library = *_library;
  const EccdbLayerTable layers(tech);
  const eccdb::PhysicalDesignService physical(tech, library, design);
  const NetIndexMap net_index_map = netIndexMap(design);

  const auto append_via = [&](const eccdb::PhysicalViaPlacement& via, int32_t net_idx) {
    eccdb::visitViaPlacement(physical, via, {
        .rectangle = [&](const auto& rect) { appendShape(result_shape_list, layers, rect.layer, rect.rectangle, net_idx); },
        .polygon = [&](const auto& polygon) {
          for (const auto& rect : eccdb::decomposePolygonToRectangles(polygon.points)) {
            appendShape(result_shape_list, layers, polygon.layer, rect, net_idx);
          }
        }});
  };

  const auto appendWireShapes = [&](eccdb::DesignWireId wire_id, int32_t net_idx, Source source, eccdb::PhysicalNdrReference rule) {
    design.routingStorage().forEachShape(
        wire_id, [&](eccdb::DesignRouteShapeId shape_id, const eccdb::DesignRouteShape& shape,
                     const eccdb::DesignRouteShapeAttributes* attributes) {
          const auto begin = result_shape_list.size();
          std::visit(
              [&](const auto& geometry) {
                using Geometry = std::decay_t<decltype(geometry)>;
                const auto layer = eccdb::TechLayerId{shape.layer.entity()};
                if constexpr (std::is_same_v<Geometry, eccdb::DesignRouteSegment>) {
                  appendShape(result_shape_list, layers, layer, design.routingStorage().shapeBoundingBox(shape_id), net_idx);
                } else if constexpr (std::is_same_v<Geometry, eccdb::DesignRouteVia>) {
                  eccdb::forEachRouteViaPlacement(geometry, [&](const auto& via) { append_via(via, net_idx); });
                } else if constexpr (std::is_same_v<Geometry, eccdb::DesignRoutePatch>) {
                  appendShape(result_shape_list, layers, layer, geometry.rectangle, net_idx);
                } else {
                  // Point-only Shapes preserve DEF syntax but do not represent metal.
                }
              },
              shape.geometry);
          auto projected = std::span{result_shape_list}.subspan(begin);
          const bool patch = std::holds_alternative<eccdb::DesignRoutePatch>(shape.geometry);
          for (auto& output : projected) {
            output.source_type = patch && source == Source::kRegularWire ? Source::kPatch : source;
          }
          if (source == Source::kRegularWire && (rule || (shape.flags & eccdb::DesignWirePathFlag::kHasTaperRule))) {
            applyRouteSpacing(projected, physical, layers, rule, shape.flags, attributes);
          }
        });
  };

  const auto appendStandaloneGeometry = [&](eccdb::DesignNetId net_id, int32_t net_idx) {
    const auto begin = result_shape_list.size();
    physical.design().routingStorage().forEachNetGeometry(
        net_id,
        {
            .rectangle = [&](const eccdb::DesignNetRectangle& shape) {
              appendShape(result_shape_list, layers, eccdb::TechLayerId{shape.layer.entity()}, shape.rectangle, net_idx);
            },
            .polygon = [&](const eccdb::DesignNetPolygon& shape) {
              for (const auto& rect : eccdb::decomposePolygonToRectangles(shape.points)) {
                appendShape(result_shape_list, layers, eccdb::TechLayerId{shape.layer.entity()}, rect, net_idx);
              }
            },
            .via = [&](const eccdb::DesignNetVia& shape) {
              for (const auto origin : shape.origins) {
                append_via({.tech_via = shape.tech_via, .design_via = shape.design_via, .origin = origin,
                            .orientation = shape.orientation}, net_idx);
              }
            }});
    for (auto& output : std::span{result_shape_list}.subspan(begin)) {
      output.source_type = design.netlistStorage().isSpecialNet(net_id) ? Source::kSpecialWire : Source::kRegularWire;
    }
  };

  for (const auto net_id : design.netlistStorage().regularNets()) {
    const int32_t net_idx = netIndex(net_id, net_index_map);
    for (const auto wire_id : design.routingStorage().wires(net_id)) {
      appendWireShapes(wire_id, net_idx, Source::kRegularWire, physical.nonDefaultRule(net_id));
    }
    appendStandaloneGeometry(net_id, net_idx);
  }

  for (const auto net_id : design.netlistStorage().specialNets()) {
    const int32_t net_idx = netIndex(net_id, net_index_map);
    for (const auto wire_id : design.routingStorage().wires(net_id)) {
      appendWireShapes(wire_id, net_idx, Source::kSpecialWire, {});
    }
    appendStandaloneGeometry(net_id, net_idx);
  }

  return result_shape_list;
}

}  // namespace idrc

namespace eccdb::adapters {

std::shared_ptr<idrc::DRCDesignSource> makeDrcSource(DesignStore& design, TechStore& tech, LibraryStore& library)
{
  return std::make_shared<idrc::EccdbDrcSource>(design, tech, library);
}

void bindDrcSource(idrc::DRCInterface& tool, DesignStore* design, TechStore* tech, LibraryStore* library)
{
  if (design == nullptr && tech == nullptr && library == nullptr) {
    tool.setDesignSource(nullptr);
    return;
  }
  if (design == nullptr || tech == nullptr || library == nullptr) {
    throw std::invalid_argument("EccDB DRC source requires Design, Tech, and Library stores");
  }
  tool.setDesignSource(makeDrcSource(*design, *tech, *library));
}

void bindDrcSource(idrc::DRCInterface& tool, DatabaseContext* context)
{
  if (context == nullptr) {
    tool.setDesignSource(nullptr);
    return;
  }
  bindDrcSource(tool, &context->design(), context->technology(), context->library());
}

}  // namespace eccdb::adapters
