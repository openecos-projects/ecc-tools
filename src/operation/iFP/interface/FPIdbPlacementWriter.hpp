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
#pragma once

#include <algorithm>
#include <array>
#include <limits>
#include <map>
#include <set>

#include "Core.hpp"
#include "IdbDesign.h"
#include "IdbLayout.h"
#include "IdbObs.h"
#include "IdbTrackGrid.h"
#include "Instance.hpp"
#include "Logger.hpp"
#include "Track.hpp"

namespace ifp::detail {

inline void updateAuxiliarySites(idb::IdbSites& sites, const Core& core)
{
  auto select = [&](const std::string& preferred, idb::IdbSite* existing, idb::IdbSiteClass site_class) -> idb::IdbSite* {
    if (auto* site = sites.find_site(preferred); site != nullptr && site->get_site_class() == site_class) {
      return site;
    }
    if (existing != nullptr && existing->get_site_class() == site_class) {
      return existing;
    }
    for (auto* site : sites.get_site_list()) {
      if (site->get_site_class() == site_class) {
        return site;
      }
    }
    return nullptr;
  };
  if (auto* io_site = select(core.get_io_site_name(), sites.get_io_site(), idb::IdbSiteClass::kPad); io_site != nullptr) {
    sites.set_io_site(io_site);
  }
  if (auto* corner = select(core.get_corner_site_name(), sites.get_corner_site(), idb::IdbSiteClass::kCorner); corner != nullptr) {
    sites.set_corener_site(corner);
  }
}

inline idb::IdbSpecialWire* replacementPGWire(idb::IdbSpecialNetList& nets, std::map<std::string, idb::IdbSpecialWire*>& wires, const std::string& name)
{
  if (const auto found = wires.find(name); found != wires.end()) {
    return found->second;
  }
  auto* net = nets.find_net(name);
  if (net == nullptr) {
    FPLOG.error(Loc::current(), "PG geometry references undeclared net '", name, "'.");
  }
  if (wires.empty() && nets.get_segment_array_num() > 0) {
    nets.clear_edge_list();
  }
  net->get_wire_list()->reset();
  return wires.emplace(name, nets.generateWire(name)).first->second;
}

inline void replaceTrackGrids(idb::IdbLayout& layout, const std::vector<Track>& tracks)
{
  struct Grid
  {
    idb::IdbLayerRouting* layer;
    idb::IdbTrackDirection direction;
    int32_t start;
    int32_t pitch;
    uint32_t count;
  };
  std::vector<Grid> replacements;
  std::set<idb::IdbLayer*> replaced_layers;
  auto* die = layout.get_die();
  const int64_t width = static_cast<int64_t>(die->get_urx()) - die->get_llx();
  const int64_t height = static_cast<int64_t>(die->get_ury()) - die->get_lly();
  for (const auto& track : tracks) {
    auto* layer = dynamic_cast<idb::IdbLayerRouting*>(layout.get_layers()->find_layer(track.get_layer_name()));
    if (layer == nullptr) {
      FPLOG.error(Loc::current(), "Cannot regenerate tracks for unknown routing layer '", track.get_layer_name(), "'.");
    }
    auto add_grid = [&](idb::IdbTrackDirection direction, int32_t origin, int64_t span, int32_t offset, int32_t pitch) {
      if (pitch <= 0 || offset < 0 || span < 0) {
        FPLOG.error(Loc::current(), "Invalid track pitch, offset, or die span for '", track.get_layer_name(), "'.");
      }
      const int64_t start = static_cast<int64_t>(origin) + offset;
      const int64_t count = offset < span ? (span - 1 - offset) / pitch + 1 : 0;
      const int64_t last = count > 0 ? start + (count - 1) * pitch : start;
      if (start < std::numeric_limits<int32_t>::min() || last > std::numeric_limits<int32_t>::max() || count > std::numeric_limits<int32_t>::max()) {
        FPLOG.error(Loc::current(), "Tracks on '", track.get_layer_name(), "' exceed the supported DBU range.");
      }
      replacements.push_back({layer, direction, static_cast<int32_t>(start), pitch, static_cast<uint32_t>(count)});
    };
    add_grid(idb::IdbTrackDirection::kDirectionX, die->get_llx(), width, track.get_x_offset(), track.get_x_pitch());
    add_grid(idb::IdbTrackDirection::kDirectionY, die->get_lly(), height, track.get_y_offset(), track.get_y_pitch());
    replaced_layers.insert(layer);
  }
  if (replaced_layers.empty()) {
    return;
  }

  // A DEF TRACKS statement can reference several layers. Keep its untouched layers and their back references.
  auto* track_list = layout.get_track_grid_list();
  auto& existing = track_list->get_track_grid_list();
  for (auto it = existing.begin(); it != existing.end();) {
    auto* grid = *it;
    const auto layers = grid->get_layer_list();
    if (std::none_of(layers.begin(), layers.end(), [&](auto* layer) { return replaced_layers.contains(layer); })) {
      ++it;
      continue;
    }
    for (auto* layer : layers) {
      auto* routing = dynamic_cast<idb::IdbLayerRouting*>(layer);
      if (routing != nullptr) {
        std::erase(routing->get_track_grid_list(), grid);
      }
    }
    auto remaining = layers;
    std::erase_if(remaining, [&](auto* layer) { return replaced_layers.contains(layer); });
    if (remaining.empty()) {
      delete grid;
      it = existing.erase(it);
      continue;
    }
    auto* replacement = new idb::IdbTrackGrid;
    *replacement->get_track() = *grid->get_track();
    replacement->set_track_number(grid->get_track_num());
    for (auto* layer : remaining) {
      replacement->add_layer_list(layer);
      if (auto* routing = dynamic_cast<idb::IdbLayerRouting*>(layer); routing != nullptr) {
        routing->add_track_grid(replacement);
      }
    }
    delete grid;
    *it++ = replacement;
  }
  for (const auto& spec : replacements) {
    auto* grid = track_list->add_track_grid();
    grid->add_layer_list(spec.layer);
    spec.layer->add_track_grid(grid);
    grid->get_track()->set_direction(spec.direction);
    grid->get_track()->set_pitch(spec.pitch);
    grid->get_track()->set_start(spec.start);
    grid->set_track_number(spec.count);
  }
}

inline void bindIOPowerTerminal(idb::IdbDesign& design, idb::IdbInstance& idb_instance, const Instance& instance)
{
  const auto& name = instance.get_io_cell_net_name();
  const auto& term = instance.get_io_cell_pin_name();
  if (name.empty() || term.empty()) {
    return;
  }
  auto* pin = idb_instance.get_pin_by_term(term);
  auto* special = design.get_special_net_list()->find_net(name);
  if (pin == nullptr || (pin->get_net() != nullptr && pin->get_net()->get_net_name() != name)
      || (special != nullptr ? !design.connectPinToSpecialNet(pin, special) : !design.connectInstancePinToNet(instance.get_name(), term, name))) {
    FPLOG.error(Loc::current(), "Cannot bind IO power terminal '", instance.get_name(), "/", term, "' to '", name, "'.");
  }
}

inline void placeIOInstance(idb::IdbDesign& design, Instance& instance, idb::IdbOrient orient)
{
  auto* existing = design.get_instance_list()->find_instance(instance.get_name());
  if (existing == nullptr) {
    FPLOG.error(Loc::current(), "Cannot find IO instance '", instance.get_name(), "'.");
  }
  if (existing->get_cell_master() == nullptr || existing->get_cell_master()->get_name() != instance.get_master_name()) {
    if (instance.is_from_netlist() || !existing->is_physical()) {
      FPLOG.error(Loc::current(), "Cannot replace the master of netlist instance '", instance.get_name(), "'.");
    }
    if (!design.replaceInstanceMaster(instance.get_name(), instance.get_master_name(), /*preserve_connection=*/true)) {
      FPLOG.error(Loc::current(), "Cannot replace master for IO instance '", instance.get_name(), "'.");
    }
  }
  if (orient == idb::IdbOrient::kNone) {
    orient = idb::IdbOrient::kN_R0;
  }
  if (!design.placeInstance(instance.get_name(), instance.get_x(), instance.get_y(), orient,
                            instance.get_fixed() ? idb::IdbPlacementStatus::kFixed : idb::IdbPlacementStatus::kPlaced)) {
    FPLOG.error(Loc::current(), "Cannot place IO instance '", instance.get_name(), "'.");
  }
  if (!instance.is_from_netlist()) {
    bindIOPowerTerminal(design, *existing, instance);
  }
  instance.set_placement_updated(false);
}

inline std::array<int32_t, 4> haloExtensions(const Instance& instance, const PlanarRect& halo)
{
  const auto& bounds = instance.get_bounding_rect();
  const std::array<int64_t, 4> extensions
      = {static_cast<int64_t>(bounds.get_ll_x()) - halo.get_ll_x(), static_cast<int64_t>(bounds.get_ll_y()) - halo.get_ll_y(),
         static_cast<int64_t>(halo.get_ur_x()) - bounds.get_ur_x(), static_cast<int64_t>(halo.get_ur_y()) - bounds.get_ur_y()};
  std::array<int32_t, 4> result{};
  for (size_t index = 0; index < extensions.size(); ++index) {
    if (extensions[index] < 0 || extensions[index] > std::numeric_limits<int32_t>::max()) {
      FPLOG.error(Loc::current(), "Invalid halo for macro '", instance.get_name(), "'.");
    }
    result[index] = static_cast<int32_t>(extensions[index]);
  }
  return result;
}

inline idb::IdbLayer* topMacroRoutingLayer(idb::IdbInstance& instance)
{
  if (instance.get_cell_master() == nullptr) {
    return nullptr;
  }
  idb::IdbLayer* top_layer = nullptr;
  auto update_top_routing_layer = [&](idb::IdbLayer* candidate) {
    if (candidate != nullptr && candidate->is_routing() && (top_layer == nullptr || top_layer->get_order() < candidate->get_order())) {
      top_layer = candidate;
    }
  };
  for (idb::IdbTerm* term : instance.get_cell_master()->get_term_list()) {
    if (term == nullptr) {
      continue;
    }
    for (idb::IdbPort* port : term->get_port_list()) {
      if (port == nullptr) {
        continue;
      }
      for (idb::IdbLayerShape* shape : port->get_layer_shape()) {
        if (shape != nullptr) {
          update_top_routing_layer(shape->get_layer());
        }
      }
    }
  }
  for (idb::IdbObs* obs : instance.get_cell_master()->get_obs_list()) {
    if (obs == nullptr) {
      continue;
    }
    for (idb::IdbObsLayer* obs_layer : obs->get_obs_layer_list()) {
      if (obs_layer != nullptr && obs_layer->get_shape() != nullptr) {
        update_top_routing_layer(obs_layer->get_shape()->get_layer());
      }
    }
  }
  for (idb::IdbLayerShape* obs_shape : instance.get_obs_box_list()) {
    if (obs_shape != nullptr) {
      update_top_routing_layer(obs_shape->get_layer());
    }
  }
  return top_layer;
}

}  // namespace ifp::detail
