// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include "RTInterfaceEccdb.h"

#include <algorithm>
#include <cstdint>
#include <entt/container/dense_map.hpp>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "DRCInterface.hpp"
#include "DataManager.hpp"
#include "Logger.hpp"
#include "RTDesignSource.hpp"
#include "RTInterface.hpp"
#include "RTInterfaceEccdbReadDetail.h"
#include "adapters/idrc/DRCInterfaceEccdb.h"
#include "context/DatabaseContext.h"
#include "service/floorplan/FloorplanService.h"
#include "service/routing/RoutingService.h"

namespace irt {

class EccdbRtDesignSource final : public RTDesignSource
{
 public:
  explicit EccdbRtDesignSource(eccdb::DatabaseContext* context);
  EccdbRtDesignSource(eccdb::DesignStore* design, eccdb::TechStore* technology, eccdb::LibraryStore* library);

  void wrapDatabase(Database& database, const Config& config) override;
  void outputTrackGrid(Database& database) override;
  void outputGCellGrid(Database& database) override;
  void outputNetList(DataManager& results) override;

  [[nodiscard]] eccdb::DatabaseContext* context() const noexcept { return _database_context; }

 private:
  [[nodiscard]] eccdb::DatabaseContext& databaseContext() const noexcept;

  std::unique_ptr<eccdb::DatabaseContext> _owned_database_context;
  eccdb::DatabaseContext* _database_context = nullptr;
  eccdb::DesignStore* _design = nullptr;
  eccdb::TechStore* _tech = nullptr;
  eccdb::LibraryStore* _library = nullptr;
};

EccdbRtDesignSource::EccdbRtDesignSource(eccdb::DatabaseContext* context) : _database_context(context)
{
  if (_database_context != nullptr) {
    _design = &_database_context->design();
    _tech = _database_context->technology();
    _library = _database_context->library();
  }
}

EccdbRtDesignSource::EccdbRtDesignSource(eccdb::DesignStore* design, eccdb::TechStore* technology, eccdb::LibraryStore* library)
    : _design(design), _tech(technology), _library(library)
{
  if (_design != nullptr && _tech != nullptr && _library != nullptr) {
    _owned_database_context = std::make_unique<eccdb::DatabaseContext>(*_tech, *_library, *_design);
    _database_context = _owned_database_context.get();
  }
}

eccdb::DatabaseContext& EccdbRtDesignSource::databaseContext() const noexcept
{
  return *_database_context;
}

void EccdbRtDesignSource::wrapDatabase(Database& database, const Config& config)
{
  using namespace eccdb_detail;

  if (_design == nullptr || _tech == nullptr || _library == nullptr) {
    RTLOG.error(Loc::current(), "EccDB design source is incomplete.");
    return;
  }

  const auto& design = *_design;
  const auto& tech = *_tech;
  const auto& library = *_library;
  const eccdb::PhysicalDesignService physical(tech, library, design);
  // The wrapper only reads the imported registries; use direct component views
  // in its hot loops to avoid repeating storage-layer validity checks.
  const auto& design_registry = design.designRegistry().registry();
  const auto& library_registry = library.libraryRegistry().registry();
  const WrapperEntityTables entities{design.netlistStorage(), design_registry, library_registry};
  const EccdbLayerTable layers(tech);
  OrientedGeometryCache<CachedMasterGeometry> term_geometry_cache;
  NetSkipCache skip_cache;
  uint32_t max_net_entity = 0;
  bool has_regular_net = false;
  design.netlistStorage().forEachRegularNet([&](const auto net_id, const auto&) {
    has_regular_net = true;
    max_net_entity = std::max(max_net_entity, static_cast<uint32_t>(entt::to_entity(net_id.entity())));
  });
  skip_cache.values.resize(has_regular_net ? static_cast<size_t>(max_net_entity) + 1u : 0u);
  design.netlistStorage().forEachRegularNet([&](const auto net_id, const auto&) {
    auto& entry = skip_cache.values[static_cast<size_t>(entt::to_entity(net_id.entity()))];
    entry.packed = net_id.packed();
    entry.info = analyzeNetSkip(design, entities, net_id);
    entry.valid = true;
  });

  wrapTechnology(database, design, tech, library, layers);
  wrapObstaclesAndMacros(database, config, design, library, physical, entities, layers, skip_cache, term_geometry_cache);
  wrapNets(database, design, physical, entities, layers, skip_cache, term_geometry_cache);
}

namespace {

eccdb::TechRoutingLayerId findEccdbRoutingLayer(const eccdb::TechStore& tech, const std::string& name)
{
  const auto layer = tech.findLayer(name);
  const eccdb::TechRoutingLayerId routing_layer{layer.entity()};
  return layer && tech.routingLayerStorage().contains(routing_layer) ? routing_layer : eccdb::TechRoutingLayerId{};
}

eccdb::TechRoutingLayerId requireEccdbRoutingLayer(eccdb::TechRoutingLayerId layer, const std::string& name)
{
  if (!layer) {
    throw std::runtime_error("iRT output cannot resolve routing layer: " + name);
  }
  return layer;
}

auto canonicalSegmentKey(const Segment<LayerCoord>* segment)
{
  auto first = std::tuple{segment->get_first().get_layer_idx(), segment->get_first().get_x(), segment->get_first().get_y()};
  auto second = std::tuple{segment->get_second().get_layer_idx(), segment->get_second().get_x(), segment->get_second().get_y()};
  if (second < first) {
    std::swap(first, second);
  }
  return std::tuple{std::get<0>(first),  std::get<1>(first),  std::get<2>(first),
                    std::get<0>(second), std::get<1>(second), std::get<2>(second)};
}

auto canonicalPatchKey(const EXTLayerRect* patch)
{
  return std::tuple{patch->get_layer_idx(), patch->get_real_ll_x(), patch->get_real_ll_y(), patch->get_real_ur_x(), patch->get_real_ur_y()};
}

}  // namespace

void EccdbRtDesignSource::outputTrackGrid(Database& database)
{
  auto& routing_layers = database.get_routing_layer_list();
  std::vector<eccdb::DesignTrackGrid> replacements;
  for (int32_t index = static_cast<int32_t>(routing_layers.size()) - 1; index >= 0; --index) {
    const auto& name = routing_layers[static_cast<std::size_t>(index)].get_layer_name();
    const auto layer = requireEccdbRoutingLayer(findEccdbRoutingLayer(*_tech, name), name);
    auto& axis = routing_layers[static_cast<std::size_t>(index)].get_track_axis();
    for (const ScaleGrid& grid : axis.get_x_grid_list()) {
      replacements.push_back(eccdb::DesignTrackGrid{.axis = eccdb::DesignAxis::kX,
                                                    .start = grid.get_start_line(),
                                                    .track_count = static_cast<uint32_t>(grid.get_step_num() + 1),
                                                    .step = grid.get_step_length(),
                                                    .layers = {layer}});
    }
    for (const ScaleGrid& grid : axis.get_y_grid_list()) {
      replacements.push_back(eccdb::DesignTrackGrid{.axis = eccdb::DesignAxis::kY,
                                                    .start = grid.get_start_line(),
                                                    .track_count = static_cast<uint32_t>(grid.get_step_num() + 1),
                                                    .step = grid.get_step_length(),
                                                    .layers = {layer}});
    }
  }

  static_cast<void>(eccdb::FloorplanService{databaseContext()}.replaceTrackGrids(std::move(replacements)));
}

void EccdbRtDesignSource::outputGCellGrid(Database& database)
{
  auto& axis = database.get_gcell_axis();
  std::vector<eccdb::DesignGCellGrid> replacements;
  for (const ScaleGrid& grid : axis.get_x_grid_list()) {
    replacements.push_back(eccdb::DesignGCellGrid{.axis = eccdb::DesignAxis::kX,
                                                  .start = grid.get_start_line(),
                                                  .line_count = static_cast<uint32_t>(grid.get_step_num() + 1),
                                                  .step = grid.get_step_length()});
  }
  for (const ScaleGrid& grid : axis.get_y_grid_list()) {
    replacements.push_back(eccdb::DesignGCellGrid{.axis = eccdb::DesignAxis::kY,
                                                  .start = grid.get_start_line(),
                                                  .line_count = static_cast<uint32_t>(grid.get_step_num() + 1),
                                                  .step = grid.get_step_length()});
  }

  static_cast<void>(eccdb::FloorplanService{databaseContext()}.replaceGCellGrids(std::move(replacements)));
}

void EccdbRtDesignSource::outputNetList(DataManager& results)
{
  auto& routing_storage = _design->routingStorage();
  auto& netlist = _design->netlistStorage();
  auto& database = results.getDatabase();
  auto& rt_nets = database.get_net_list();
  auto& routing_layers = database.get_routing_layer_list();
  const auto& raw_result_map = database.get_net_detailed_result_map();
  const auto& raw_patch_map = database.get_net_detailed_patch_map();

  std::vector<eccdb::TechRoutingLayerId> layer_ids;
  layer_ids.reserve(routing_layers.size());
  for (auto& layer : routing_layers) {
    layer_ids.push_back(findEccdbRoutingLayer(*_tech, layer.get_layer_name()));
  }
  const auto requireLayer = [&](int32_t layer_idx) {
    if (layer_idx < 0 || layer_idx >= static_cast<int32_t>(layer_ids.size())) {
      throw std::out_of_range("iRT output routing layer index is out of range: " + std::to_string(layer_idx));
    }
    const auto index = static_cast<std::size_t>(layer_idx);
    return requireEccdbRoutingLayer(layer_ids[index], routing_layers[index].get_layer_name());
  };

  // Design VIA definitions stay unchanged throughout this writeback. Build
  // their name index once instead of linearly scanning them for every routed
  // VIA occurrence.
  entt::dense_map<std::string_view, eccdb::DesignViaId> design_vias;
  const auto via_ids = routing_storage.vias();
  design_vias.reserve(via_ids.size());
  for (const auto via_id : via_ids) {
    design_vias.emplace(routing_storage.via(via_id).name, via_id);
  }
  const auto& layer_vias = database.get_layer_via_master_list();
  std::vector<std::vector<std::optional<eccdb::DesignWireVia>>> resolved_vias(layer_vias.size());
  for (std::size_t layer = 0; layer < layer_vias.size(); ++layer) {
    resolved_vias[layer].resize(layer_vias[layer].size());
  }
  const auto requireVia = [&](std::size_t below_layer, std::size_t via_idx) -> const eccdb::DesignWireVia& {
    auto& resolved = resolved_vias[below_layer][via_idx];
    if (!resolved) {
      const std::string& via_name = layer_vias[below_layer][via_idx].get_via_name();
      const auto tech_via = _tech->viaMasterStorage().findViaMaster(via_name);
      const auto found_via = design_vias.find(via_name);
      const auto design_via = found_via != design_vias.end() ? found_via->second : eccdb::DesignViaId{};
      if (static_cast<bool>(tech_via) == static_cast<bool>(design_via)) {
        throw std::runtime_error("iRT output VIA must resolve exactly once in EccDB: " + via_name);
      }
      resolved = eccdb::DesignWireVia{.tech_via = tech_via, .design_via = design_via};
    }
    return *resolved;
  };

  std::vector<int32_t> net_order(rt_nets.size());
  for (int32_t index = 0; index < static_cast<int32_t>(rt_nets.size()); ++index) {
    net_order[static_cast<std::size_t>(index)] = index;
  }
  std::sort(net_order.begin(), net_order.end(), [&](int32_t lhs, int32_t rhs) {
    return rt_nets[static_cast<std::size_t>(lhs)].get_net_name() < rt_nets[static_cast<std::size_t>(rhs)].get_net_name();
  });

  const auto produce = [&](const eccdb::RoutingService::RoutedResultSink& emit) {
    std::vector<eccdb::DesignRouteShape> shapes;
    std::vector<const Segment<LayerCoord>*> segments;
    std::vector<const EXTLayerRect*> patches;
    for (const int32_t net_idx : net_order) {
      const std::string& net_name = rt_nets[static_cast<std::size_t>(net_idx)].get_net_name();
      const auto net = netlist.findRegularNet(net_name);
      if (!net) {
        RTLOG.info(Loc::current(), "The EccDB regular net named ", net_name, " cannot be found!");
        continue;
      }

      shapes.clear();
      uint32_t source_path = 0u;
      const auto nextSourcePath = [&]() {
        if (source_path == std::numeric_limits<uint32_t>::max()) {
          throw std::overflow_error("iRT output source path count exceeds uint32 range");
        }
        return source_path++;
      };
      if (const auto found = raw_result_map.find(net_idx); found != raw_result_map.end()) {
        segments.clear();
        segments.reserve(found->second.size());
        for (const auto& segment : found->second)
          segments.push_back(&segment);
        std::sort(segments.begin(), segments.end(),
                  [](const auto* lhs, const auto* rhs) { return canonicalSegmentKey(lhs) < canonicalSegmentKey(rhs); });
        for (const auto* segment : segments) {
          const LayerCoord& first = segment->get_first();
          const LayerCoord& second = segment->get_second();
          if (first.get_layer_idx() == second.get_layer_idx()) {
            const auto layer = requireLayer(first.get_layer_idx());
            shapes.push_back(
                eccdb::DesignRouteShape{.layer = layer,
                                        .source_path = nextSourcePath(),
                                        .geometry = eccdb::DesignRouteSegment{.begin = {.position = {first.get_x(), first.get_y()}},
                                                                              .end = {.position = {second.get_x(), second.get_y()}}}});
          } else {
            const int32_t below_layer = std::min(first.get_layer_idx(), second.get_layer_idx());
            const int32_t top_layer = std::max(first.get_layer_idx(), second.get_layer_idx());
            if (below_layer < 0 || below_layer >= static_cast<int32_t>(layer_vias.size())
                || layer_vias[static_cast<std::size_t>(below_layer)].empty()) {
              throw std::runtime_error("iRT output cannot resolve a via below routing layer " + std::to_string(below_layer));
            }
            std::size_t via_index = 0;
            if (segment->hasValidViaMaster()) {
              const auto& via_master_idx = segment->get_via_master_idx();
              const int32_t via_idx = via_master_idx.get_via_idx();
              if (via_master_idx.get_below_layer_idx() == below_layer && via_idx >= 0
                  && via_idx < static_cast<int32_t>(layer_vias[static_cast<std::size_t>(below_layer)].size())) {
                via_index = static_cast<std::size_t>(via_idx);
              }
            }
            const auto& via = requireVia(static_cast<std::size_t>(below_layer), via_index);
            // Keep the existing iRT/IDB writeback convention: a via shape is
            // emitted on its top routing layer and exits toward the lower one.
            // The route segment is undirected; choosing this canonical side
            // keeps DEF output stable across the old and Shape-first paths.
            const auto entry_layer = requireLayer(top_layer);
            const auto exit_layer = requireLayer(below_layer);
            shapes.push_back(eccdb::DesignRouteShape{
                .layer = entry_layer,
                .source_path = nextSourcePath(),
                .geometry
                = eccdb::DesignRouteVia{.origin = {.position = {first.get_x(), first.get_y()}}, .via = via, .exit_layer = exit_layer}});
          }
        }
      }
      if (const auto found = raw_patch_map.find(net_idx); found != raw_patch_map.end()) {
        patches.clear();
        patches.reserve(found->second.size());
        for (const auto& patch : found->second)
          patches.push_back(&patch);
        std::sort(patches.begin(), patches.end(),
                  [](const auto* lhs, const auto* rhs) { return canonicalPatchKey(lhs) < canonicalPatchKey(rhs); });
        for (const auto* patch : patches) {
          const auto anchor = eccdb::DesignWirePoint{.position = {patch->get_real_ll_x(), patch->get_real_ll_y()}};
          shapes.push_back(eccdb::DesignRouteShape{.layer = requireLayer(patch->get_layer_idx()),
                                                   .source_path = nextSourcePath(),
                                                   .geometry = eccdb::DesignRoutePatch{.anchor = anchor,
                                                                                       .rectangle = {.ll_x = patch->get_real_ll_x(),
                                                                                                     .ll_y = patch->get_real_ll_y(),
                                                                                                     .ur_x = patch->get_real_ur_x(),
                                                                                                     .ur_y = patch->get_real_ur_y()}}});
        }
      }
      // Omitting a Net with no detailed results preserves its existing routes.
      if (!shapes.empty())
        emit({.net = net, .outcome = eccdb::RoutedResultOutcome::kReplace, .shapes = shapes});
    }
  };
  const auto result_count_hint = std::min(net_order.size(), raw_result_map.size() + raw_patch_map.size());
  static_cast<void>(eccdb::RoutingService{databaseContext()}.commitRoutedResults(result_count_hint, produce));
}

}  // namespace irt

namespace eccdb::adapters {

void bindRtSource(irt::RTInterface& tool, DatabaseContext* context)
{
  if (context == nullptr) {
    bindDrcSource(DRCI, nullptr);
    tool.setDesignSource(nullptr);
    return;
  }

  auto source = std::make_shared<irt::EccdbRtDesignSource>(context);
  bindDrcSource(DRCI, context);
  tool.setDesignSource(std::move(source));
}

void bindRtSource(irt::RTInterface& tool, DesignStore* design, TechStore* technology, LibraryStore* library)
{
  if (design == nullptr && technology == nullptr && library == nullptr) {
    bindRtSource(tool, static_cast<DatabaseContext*>(nullptr));
    return;
  }
  if (design == nullptr || technology == nullptr || library == nullptr) {
    throw std::invalid_argument("EccDB RT source requires Design, Tech, and Library stores");
  }

  auto source = std::make_shared<irt::EccdbRtDesignSource>(design, technology, library);
  bindDrcSource(DRCI, source->context());
  tool.setDesignSource(std::move(source));
}

}  // namespace eccdb::adapters
