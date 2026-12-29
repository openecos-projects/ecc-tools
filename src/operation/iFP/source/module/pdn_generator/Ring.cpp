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

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <tuple>
#include <vector>

#include "DataManager.hpp"
#include "FPInterface.hpp"
#include "IOCoreTasks.hpp"
#include "Logger.hpp"
#include "Monitor.hpp"
#include "PDNGenerator.hpp"
#include "PGModel.hpp"
#include "PGGeometry.hpp"
#include "Utility.hpp"

namespace ifp {

namespace {

inline int64_t ceilIntToGrid64(int64_t value, int64_t step)
{
  step = std::max<int64_t>(1, step);
  int64_t rem = value % step;
  if (rem < 0) {
    rem += step;
  }
  return rem == 0 ? value : value + (step - rem);
}

inline int64_t floorIntToGrid64(int64_t value, int64_t step)
{
  step = std::max<int64_t>(1, step);
  int64_t rem = value % step;
  if (rem < 0) {
    rem += step;
  }
  return value - rem;
}

inline int64_t ceilMicronToGrid64(double micron, int32_t dbu, int64_t step)
{
  const double raw = micron * static_cast<double>(dbu);
  const int64_t dbu_val = static_cast<int64_t>(std::ceil(raw - 1e-9));
  return ceilIntToGrid64(dbu_val, step);
}

inline int32_t checkedInt32(int64_t value, const std::string& context)
{
  if (value < std::numeric_limits<int32_t>::min() || value > std::numeric_limits<int32_t>::max()) {
    FPLOG.error(Loc::current(), "Ring coordinate overflow while resolving ", context, ".");
  }
  return static_cast<int32_t>(value);
}

inline const char* ringSideName(RingSide side)
{
  switch (side) {
    case RingSide::kBottom:
      return "bottom";
    case RingSide::kTop:
      return "top";
    case RingSide::kLeft:
      return "left";
    case RingSide::kRight:
      return "right";
  }
  return "unknown";
}

struct RingObstacleContext
{
  PGGeometryIndex metal;
  std::map<std::string, const RoutingLayer*> layers_by_name;
  std::map<std::string, int32_t> layer_order;
  std::vector<std::pair<int32_t, PlanarRect>> macro_halos;  // (top_macro_order, halo_rect)

  explicit RingObstacleContext(const Database& database, const Config& config, const std::set<std::string>& replaced_special_nets)
      : metal(std::max(1, 32 * database.get_micron_dbu()))
  {
    for (const auto& layer : database.get_routing_layer_list()) {
      layers_by_name[layer.get_name()] = &layer;
      layer_order[layer.get_name()] = layer.get_order();
    }
    const auto bindings = pgPinBindings(database);
    const auto& net_map = database.get_pg_net_name_to_idx_map();
    const int32_t dbu = database.get_micron_dbu();

    auto own_spacing = [&](const std::string& layer, const PlanarRect& rect, int32_t explicit_min = 0) {
      const auto it = layers_by_name.find(layer);
      const int32_t base = it == layers_by_name.end() ? 0 : std::max(0, it->second->get_spacing());
      const int32_t w = std::min(rect.get_width(), rect.get_height());
      const int32_t l = std::max(rect.get_width(), rect.get_height());
      return std::max({base, explicit_min, FPI.getRoutingLayerSpacing(layer, w, l)});
    };

    for (const auto& instance : database.get_instance_list()) {
      if (!instance.get_placed() || instance.is_delete_instance()) {
        continue;
      }
      const auto master_it = database.get_cell_master_map().find(instance.get_master_name());
      const CellMaster* master = master_it == database.get_cell_master_map().end() ? nullptr : &master_it->second;
      const bool track_inst
          = instance.get_macro() || (master != nullptr && (master->get_pad() || master->get_pad_filler() || master->get_corner() || master->get_spacer()));
      if (!track_inst) {
        continue;
      }

      std::map<std::string, std::vector<PlanarRect>> own_pins_by_layer;
      int32_t top_macro_order = -1;
      auto record_order = [&](const std::string& lname) {
        if (const auto it = layer_order.find(lname); it != layer_order.end()) {
          top_macro_order = std::max(top_macro_order, it->second);
        }
      };

      if (master != nullptr) {
        for (const auto& shape : FPI.getPlacedShapes(instance, master->get_pg_pin_shapes())) {
          const int32_t net_id = pinNet(bindings, instance, shape);
          metal.addSpaced(shape.get_layer_name(), shape, net_id, -1, own_spacing(shape.get_layer_name(), shape));
          own_pins_by_layer[shape.get_layer_name()].push_back(shape);
          record_order(shape.get_layer_name());
        }
        for (const auto& shape : FPI.getPlacedShapes(instance, master->get_signal_pin_shapes())) {
          metal.addSpaced(shape.get_layer_name(), shape, -1, -1, own_spacing(shape.get_layer_name(), shape));
          own_pins_by_layer[shape.get_layer_name()].push_back(shape);
          record_order(shape.get_layer_name());
        }
        for (const auto& shape : FPI.getPlacedShapes(instance, master->get_obs_only_shapes())) {
          record_order(shape.get_layer_name());
          const auto it = own_pins_by_layer.find(shape.get_layer_name());
          if (it == own_pins_by_layer.end()) {
            metal.addSpaced(shape.get_layer_name(), shape, -1, -1, own_spacing(shape.get_layer_name(), shape, shape.get_obs_spacing()));
          } else {
            for (const auto& piece : subtractPinsFromObstruction(shape, it->second)) {
              metal.addSpaced(shape.get_layer_name(), piece, -1, -1, own_spacing(shape.get_layer_name(), piece, shape.get_obs_spacing()));
            }
          }
        }
      } else if (instance.get_macro()) {
        for (const auto& shape : instance.get_pin_shape_list()) {
          const int32_t net_id = pinNet(bindings, instance, shape);
          metal.addSpaced(shape.get_layer_name(), shape, net_id, -1, own_spacing(shape.get_layer_name(), shape));
          record_order(shape.get_layer_name());
        }
      }

      if (instance.get_macro()) {
        PlanarRect halo = instance.get_routing_halo_rect();
        if (halo.get_ll_x() >= halo.get_ur_x() || halo.get_ll_y() >= halo.get_ur_y()) {
          const int32_t h
              = config.macro_routing_halo > 0.0 ? static_cast<int32_t>(std::llround(config.macro_routing_halo * static_cast<double>(dbu))) : 0;
          const auto& b = instance.get_bounding_rect();
          halo.set_rect(b.get_ll_x() - h, b.get_ll_y() - h, b.get_ur_x() + h, b.get_ur_y() + h);
        }
        if (halo.get_ll_x() < halo.get_ur_x() && halo.get_ll_y() < halo.get_ur_y()) {
          macro_halos.emplace_back(top_macro_order, halo);
        }
      }
    }

    for (const auto& port : collectSurvivingIOPinPorts(database)) {
      metal.addSpaced(port.layer_name, port.rect, -1, -1, own_spacing(port.layer_name, port.rect));
    }

    for (const auto& obs : FPI.getRetainedRoutingObstacles(replaced_special_nets)) {
      if (obs.is_cut) {
        continue;
      }
      const PlanarRect rect(obs.ll_x, obs.ll_y, obs.ur_x, obs.ur_y);
      int32_t net_id = -1;
      if (!obs.net_name.empty()) {
        if (const auto it = net_map.find(obs.net_name); it != net_map.end()) {
          net_id = it->second;
        }
      }
      metal.addSpaced(obs.layer_name, rect, net_id, -1, own_spacing(obs.layer_name, rect, obs.min_spacing));
    }
  }

  int32_t pairSpacing(const std::string& layer, const PlanarRect& query, const PlanarRect& other, int32_t other_req) const
  {
    const auto it = layers_by_name.find(layer);
    const int32_t base = it == layers_by_name.end() ? 0 : std::max(0, it->second->get_spacing());
    const int32_t prl = rectParallelRunLength(query, other);
    const int32_t w_q = std::min(query.get_width(), query.get_height());
    const int32_t w_o = std::min(other.get_width(), other.get_height());
    const int32_t s_q = FPI.getRoutingLayerSpacing(layer, w_q, prl);
    const int32_t s_o = std::max(other_req, FPI.getRoutingLayerSpacing(layer, w_o, prl));
    return std::max({base, s_q, s_o});
  }

  bool checkBarClear(const std::string& layer, const PlanarRect& rect, int32_t net_id, std::string& reason) const
  {
    const auto ord_it = layer_order.find(layer);
    const int32_t ord = ord_it == layer_order.end() ? -1 : ord_it->second;
    for (const auto& [top_order, halo] : macro_halos) {
      if (ord >= 0 && ord <= top_order && rectsPositiveOverlap(rect, halo)) {
        reason = FPUTIL.getString("overlaps macro routing halo (", halo.get_ll_x(), ",", halo.get_ll_y(), ")-(", halo.get_ur_x(), ",", halo.get_ur_y(), ")");
        return false;
      }
    }

    const int32_t w = std::min(rect.get_width(), rect.get_height());
    const int32_t l = std::max(rect.get_width(), rect.get_height());
    const auto it = layers_by_name.find(layer);
    const int32_t base = it == layers_by_name.end() ? 0 : std::max(0, it->second->get_spacing());
    const int32_t query_margin = std::max(base, FPI.getRoutingLayerSpacing(layer, w, l));
    bool ok = true;
    metal.visitNearby(layer, rect, query_margin, [&](const PGGeometryIndex::Obstacle& obs) {
      if (obs.net == net_id) {
        return true;
      }
      const int32_t req = pairSpacing(layer, rect, obs.rect, obs.required_spacing);
      if (rectsConflictWithSpacing(rect, obs.rect, req)) {
        reason = FPUTIL.getString("violates clearance (", req, " DBU) against obstacle (", obs.rect.get_ll_x(), ",", obs.rect.get_ll_y(), ")-(",
                                  obs.rect.get_ur_x(), ",", obs.rect.get_ur_y(), ")");
        ok = false;
        return false;
      }
      return true;
    });
    return ok;
  }
};

struct PadInnerEnvelope
{
  int32_t ll_x = INT32_MIN;
  int32_t ll_y = INT32_MIN;
  int32_t ur_x = INT32_MAX;
  int32_t ur_y = INT32_MAX;
  bool has_left = false;
  bool has_right = false;
  bool has_bottom = false;
  bool has_top = false;
};

PadInnerEnvelope computePlacedPadInnerEnvelope(const Database& database)
{
  PadInnerEnvelope env;
  const PlanarRect& core = database.get_core();
  for (const auto& instance : database.get_instance_list()) {
    if (!instance.get_placed() || instance.is_delete_instance() || instance.get_macro()) {
      continue;
    }
    const auto m_it = database.get_cell_master_map().find(instance.get_master_name());
    if (m_it == database.get_cell_master_map().end()) {
      continue;
    }
    const CellMaster& master = m_it->second;
    if (!master.get_pad() && !master.get_pad_filler() && !master.get_corner()) {
      continue;
    }
    PlanarRect box = instance.get_bounding_rect();
    auto expand_box = [&](const std::vector<InstancePinShape>& local_shapes) {
      if (local_shapes.empty()) {
        return;
      }
      for (const auto& shape : FPI.getPlacedShapes(instance, local_shapes)) {
        box.set_rect(std::min(box.get_ll_x(), shape.get_ll_x()), std::min(box.get_ll_y(), shape.get_ll_y()), std::max(box.get_ur_x(), shape.get_ur_x()),
                     std::max(box.get_ur_y(), shape.get_ur_y()));
      }
    };
    expand_box(master.get_pg_pin_shapes());
    expand_box(master.get_signal_pin_shapes());
    expand_box(master.get_obs_only_shapes());

    const bool overlaps_core_y = box.get_ll_y() < core.get_ur_y() && core.get_ll_y() < box.get_ur_y();
    const bool overlaps_core_x = box.get_ll_x() < core.get_ur_x() && core.get_ll_x() < box.get_ur_x();
    if (overlaps_core_y && box.get_ur_x() <= core.get_ll_x()) {
      env.ll_x = env.has_left ? std::max(env.ll_x, box.get_ur_x()) : box.get_ur_x();
      env.has_left = true;
    }
    if (overlaps_core_y && box.get_ll_x() >= core.get_ur_x()) {
      env.ur_x = env.has_right ? std::min(env.ur_x, box.get_ll_x()) : box.get_ll_x();
      env.has_right = true;
    }
    if (overlaps_core_x && box.get_ur_y() <= core.get_ll_y()) {
      env.ll_y = env.has_bottom ? std::max(env.ll_y, box.get_ur_y()) : box.get_ur_y();
      env.has_bottom = true;
    }
    if (overlaps_core_x && box.get_ll_y() >= core.get_ur_y()) {
      env.ur_y = env.has_top ? std::min(env.ur_y, box.get_ll_y()) : box.get_ll_y();
      env.has_top = true;
    }
  }
  return env;
}

}  // namespace

void PDNGenerator::resolveAndValidateRingPlans(PGModel& pg_model)
{
  pg_model.get_ring_groups().clear();
  pg_model.get_ring_name_to_idx_map().clear();

  const Config& config = FPDM.getConfig();
  if (config.pg_ring_list.empty()) {
    return;
  }

  Monitor monitor;
  FPLOG.info(Loc::current(), "Resolving and validating ", config.pg_ring_list.size(), " PDN ring group(s)...");

  const Database& database = FPDM.getDatabase();
  const int32_t dbu = std::max(1, database.get_micron_dbu());
  const int64_t grid = std::max<int64_t>(1, database.get_manufacture_grid());
  const int64_t width_step = 2 * grid;
  const PlanarRect& core = database.get_core();
  const PlanarRect& die = database.get_die();

  const std::string& default_power = pg_model.get_default_power_net_name();
  const std::string& default_ground = pg_model.get_default_ground_net_name();
  const auto& net_map = database.get_pg_net_name_to_idx_map();

  std::optional<PadInnerEnvelope> pad_env_cache;
  std::vector<ResolvedRingGroup> resolved_groups;
  resolved_groups.reserve(config.pg_ring_list.size());

  for (size_t group_idx = 0; group_idx < config.pg_ring_list.size(); ++group_idx) {
    const PGRing& ring_cfg = config.pg_ring_list[group_idx];
    ResolvedRingGroup group;
    group.group_idx = static_cast<int32_t>(group_idx);
    group.name = ring_cfg.get_name();
    group.offset_mode = ring_cfg.get_offset_mode();
    group.extend_to_boundary = ring_cfg.get_extend_to_boundary();

    // 1. Resolve ordered concentric nets (inner to outer).
    if (ring_cfg.get_nets().empty()) {
      if (default_power.empty() || default_ground.empty()) {
        FPLOG.error(Loc::current(), "PDN ring '", group.name, "' requires resolved core POWER and GROUND nets when 'nets' is omitted.");
      }
      group.nets.push_back(default_power);
      if (default_ground != default_power) {
        group.nets.push_back(default_ground);
      }
    } else {
      group.nets = ring_cfg.get_nets();
    }
    for (const std::string& net_name : group.nets) {
      const auto it = net_map.find(net_name);
      if (it == net_map.end()) {
        FPLOG.error(Loc::current(), "PDN ring '", group.name, "' references undeclared PG net '", net_name, "'.");
      }
      if (net_name != default_power && net_name != default_ground) {
        FPLOG.error(Loc::current(), "PDN ring '", group.name, "' net '", net_name, "' must be a resolved core POWER/GROUND net.");
      }
      group.net_indices.push_back(it->second);
    }

    // 2. Resolve single-layer or orthogonal dual-layer specification.
    const auto& cfg_layers = ring_cfg.get_layers();
    if (cfg_layers.empty() || cfg_layers.size() > 2) {
      FPLOG.error(Loc::current(), "PDN ring '", group.name, "' requires 1 or 2 layers.");
    }
    const PGRingLayer* h_cfg = nullptr;
    const PGRingLayer* v_cfg = nullptr;
    RoutingLayer* h_layer = nullptr;
    RoutingLayer* v_layer = nullptr;
    if (cfg_layers.size() == 1) {
      group.single_layer = true;
      RoutingLayer* l0 = findRoutingLayer(cfg_layers[0].routing_layer_name);
      if (l0 == nullptr) {
        FPLOG.error(Loc::current(), "PDN ring '", group.name, "' references unknown routing layer '", cfg_layers[0].routing_layer_name, "'.");
      }
      if (group.extend_to_boundary) {
        FPLOG.error(Loc::current(), "PDN ring '", group.name, "' cannot enable extend_to_boundary on a single-layer ring.");
      }
      h_cfg = &cfg_layers[0];
      v_cfg = &cfg_layers[0];
      h_layer = l0;
      v_layer = l0;
    } else {
      group.single_layer = false;
      RoutingLayer* l0 = findRoutingLayer(cfg_layers[0].routing_layer_name);
      RoutingLayer* l1 = findRoutingLayer(cfg_layers[1].routing_layer_name);
      if (l0 == nullptr) {
        FPLOG.error(Loc::current(), "PDN ring '", group.name, "' references unknown routing layer '", cfg_layers[0].routing_layer_name, "'.");
      }
      if (l1 == nullptr) {
        FPLOG.error(Loc::current(), "PDN ring '", group.name, "' references unknown routing layer '", cfg_layers[1].routing_layer_name, "'.");
      }
      if (l0->get_name() == l1->get_name()) {
        FPLOG.error(Loc::current(), "PDN ring '", group.name, "' duplicates routing layer '", l0->get_name(), "'.");
      }
      if (l0->get_prefer_direction() == l1->get_prefer_direction()) {
        FPLOG.error(Loc::current(), "PDN ring '", group.name, "' dual-layer pair (", l0->get_name(), ", ", l1->get_name(),
                    ") must have orthogonal preferred directions.");
      }
      if (l0->get_prefer_direction() == Direction::kHorizontal) {
        h_cfg = &cfg_layers[0];
        v_cfg = &cfg_layers[1];
        h_layer = l0;
        v_layer = l1;
      } else {
        h_cfg = &cfg_layers[1];
        v_cfg = &cfg_layers[0];
        h_layer = l1;
        v_layer = l0;
      }
      if (!isLayerPairConfigured(h_layer->get_name(), v_layer->get_name())) {
        FPLOG.error(Loc::current(), "PDN dual-layer ring '", group.name, "' requires ('", h_layer->get_name(), "', '", v_layer->get_name(),
                    "') in pdn_generator.connect_layers.");
      }
    }
    group.horiz_layer = h_layer->get_name();
    group.vert_layer = v_layer->get_name();

    // 3. Snap widths, spacings, and offsets to manufacturing grid in 64-bit DBU.
    const int64_t wh64 = ceilMicronToGrid64(h_cfg->width_micron, dbu, width_step);
    const int64_t wv64 = ceilMicronToGrid64(v_cfg->width_micron, dbu, width_step);
    auto check_layer_width = [&](const RoutingLayer& layer, int64_t w64) {
      if (w64 <= 0 || w64 < layer.get_min_width()) {
        FPLOG.error(Loc::current(), "PDN ring '", group.name, "' width ", static_cast<double>(w64) / dbu, " um on ", layer.get_name(),
                    " is below min_width ", static_cast<double>(layer.get_min_width()) / dbu, " um.");
      }
      if (layer.get_max_width() > 0 && w64 > layer.get_max_width()) {
        FPLOG.error(Loc::current(), "PDN ring '", group.name, "' width ", static_cast<double>(w64) / dbu, " um on ", layer.get_name(),
                    " exceeds max_width ", static_cast<double>(layer.get_max_width()) / dbu, " um.");
      }
    };
    check_layer_width(*h_layer, wh64);
    check_layer_width(*v_layer, wv64);
    group.horiz_width = checkedInt32(wh64, group.name + " horiz_width");
    group.vert_width = checkedInt32(wv64, group.name + " vert_width");

    const size_t net_count = group.nets.size();
    int64_t sh64 = 0;
    int64_t sv64 = 0;
    if (net_count > 1) {
      if (!h_cfg->has_spacing || !v_cfg->has_spacing) {
        FPLOG.error(Loc::current(), "PDN ring '", group.name, "' requires spacing_micron on all layers for multi-net rings.");
      }
      sh64 = ceilMicronToGrid64(h_cfg->spacing_micron, dbu, grid);
      sv64 = ceilMicronToGrid64(v_cfg->spacing_micron, dbu, grid);
    } else {
      if (h_cfg->has_spacing) {
        sh64 = ceilMicronToGrid64(h_cfg->spacing_micron, dbu, grid);
      }
      if (v_cfg->has_spacing) {
        sv64 = ceilMicronToGrid64(v_cfg->spacing_micron, dbu, grid);
      }
    }
    group.horiz_spacing = checkedInt32(sh64, group.name + " horiz_spacing");
    group.vert_spacing = checkedInt32(sv64, group.name + " vert_spacing");

    const auto& offs_um = ring_cfg.get_offsets_micron();
    const std::array<int64_t, 4> offs = {
        ceilMicronToGrid64(offs_um[0], dbu, grid),
        ceilMicronToGrid64(offs_um[1], dbu, grid),
        ceilMicronToGrid64(offs_um[2], dbu, grid),
        ceilMicronToGrid64(offs_um[3], dbu, grid),
    };

    const int64_t N = static_cast<int64_t>(net_count);
    const int64_t ph = wh64 + sh64;
    const int64_t pv = wv64 + sv64;
    const int64_t band_x = N * wv64 + (N - 1) * sv64;
    const int64_t band_y = N * wh64 + (N - 1) * sh64;

    int64_t inner_lx = 0;
    int64_t inner_ly = 0;
    int64_t inner_ux = 0;
    int64_t inner_uy = 0;
    if (group.offset_mode == PGRingOffsetMode::kCore) {
      inner_lx = floorIntToGrid64(static_cast<int64_t>(core.get_ll_x()) - offs[0], grid);
      inner_ly = floorIntToGrid64(static_cast<int64_t>(core.get_ll_y()) - offs[1], grid);
      inner_ux = ceilIntToGrid64(static_cast<int64_t>(core.get_ur_x()) + offs[2], grid);
      inner_uy = ceilIntToGrid64(static_cast<int64_t>(core.get_ur_y()) + offs[3], grid);
    } else {
      if (!pad_env_cache.has_value()) {
        pad_env_cache = computePlacedPadInnerEnvelope(database);
      }
      const PadInnerEnvelope& env = *pad_env_cache;
      if (!env.has_left || !env.has_right || !env.has_bottom || !env.has_top) {
        FPLOG.error(Loc::current(), "PDN ring '", group.name,
                    "' uses pad_offset_micron, but placed IO ring pads/fillers do not cover all four core-facing sides.");
      }
      const int64_t outer_lx = ceilIntToGrid64(static_cast<int64_t>(env.ll_x) + offs[0], grid);
      const int64_t outer_ly = ceilIntToGrid64(static_cast<int64_t>(env.ll_y) + offs[1], grid);
      const int64_t outer_ux = floorIntToGrid64(static_cast<int64_t>(env.ur_x) - offs[2], grid);
      const int64_t outer_uy = floorIntToGrid64(static_cast<int64_t>(env.ur_y) - offs[3], grid);
      inner_lx = outer_lx + band_x;
      inner_ly = outer_ly + band_y;
      inner_ux = outer_ux - band_x;
      inner_uy = outer_uy - band_y;
      if (inner_lx > core.get_ll_x() || inner_ly > core.get_ll_y() || inner_ux < core.get_ur_x() || inner_uy < core.get_ur_y()) {
        FPLOG.error(Loc::current(), "PDN ring '", group.name, "' with pad_offset_micron intrudes into the core area (need more core-to-IO margin: ",
                    "left_gap=", static_cast<double>(core.get_ll_x() - env.ll_x) / dbu, " um, right_gap=",
                    static_cast<double>(env.ur_x - core.get_ur_x()) / dbu, " um, bottom_gap=",
                    static_cast<double>(core.get_ll_y() - env.ll_y) / dbu, " um, top_gap=",
                    static_cast<double>(env.ur_y - core.get_ur_y()) / dbu, " um; ring bands require X=", static_cast<double>(band_x) / dbu,
                    " um, Y=", static_cast<double>(band_y) / dbu, " um plus pad offsets).");
      }
    }

    const int64_t outer_lx = inner_lx - band_x;
    const int64_t outer_ly = inner_ly - band_y;
    const int64_t outer_ux = inner_ux + band_x;
    const int64_t outer_uy = inner_uy + band_y;
    if (outer_lx < die.get_ll_x() || outer_ly < die.get_ll_y() || outer_ux > die.get_ur_x() || outer_uy > die.get_ur_y()) {
      const double x_over = static_cast<double>(std::max<int64_t>({0, static_cast<int64_t>(die.get_ll_x()) - outer_lx,
                                                                   outer_ux - static_cast<int64_t>(die.get_ur_x())}))
                            / dbu;
      const double y_over = static_cast<double>(std::max<int64_t>({0, static_cast<int64_t>(die.get_ll_y()) - outer_ly,
                                                                   outer_uy - static_cast<int64_t>(die.get_ur_y())}))
                            / dbu;
      FPLOG.error(Loc::current(), "PDN ring '", group.name, "' exceeds die bounds by ", x_over, " um in X and ", y_over,
                  " um in Y; increase die margin or reduce ring width/spacing/offset.");
    }

    group.inner_outline.set_rect(checkedInt32(inner_lx, group.name + " inner_lx"), checkedInt32(inner_ly, group.name + " inner_ly"),
                                 checkedInt32(inner_ux, group.name + " inner_ux"), checkedInt32(inner_uy, group.name + " inner_uy"));
    group.outer_outline.set_rect(checkedInt32(outer_lx, group.name + " outer_lx"), checkedInt32(outer_ly, group.name + " outer_ly"),
                                 checkedInt32(outer_ux, group.name + " outer_ux"), checkedInt32(outer_uy, group.name + " outer_uy"));

    // 4. Construct 4 concentric bars per net + 4 corner specs (dual-layer).
    int64_t max_h_span = 0;
    int64_t max_v_span = 0;
    for (int64_t i = 0; i < N; ++i) {
      const int64_t xl = inner_lx - i * pv;
      const int64_t xr = inner_ux + i * pv;
      const int64_t yb = inner_ly - i * ph;
      const int64_t yt = inner_uy + i * ph;

      const int64_t hx0 = group.extend_to_boundary ? static_cast<int64_t>(die.get_ll_x()) : (xl - wv64);
      const int64_t hx1 = group.extend_to_boundary ? static_cast<int64_t>(die.get_ur_x()) : (xr + wv64);
      const int64_t vy0 = group.extend_to_boundary ? static_cast<int64_t>(die.get_ll_y()) : (yb - wh64);
      const int64_t vy1 = group.extend_to_boundary ? static_cast<int64_t>(die.get_ur_y()) : (yt + wh64);

      max_h_span = std::max(max_h_span, hx1 - hx0);
      max_v_span = std::max(max_v_span, vy1 - vy0);

      const int32_t net_idx = group.net_indices[static_cast<size_t>(i)];
      const std::string& net_name = group.nets[static_cast<size_t>(i)];

      auto make_bar = [&](RingSide side, const std::string& layer_name, int32_t w, int64_t sx, int64_t sy, int64_t ex, int64_t ey, int64_t rlx, int64_t rly,
                          int64_t rux, int64_t ruy) {
        ResolvedRingBar bar;
        bar.group_idx = group.group_idx;
        bar.ring_idx = static_cast<int32_t>(i);
        bar.net_idx = net_idx;
        bar.net_name = net_name;
        bar.layer_name = layer_name;
        bar.side = side;
        bar.width = w;
        bar.start.set_coord(checkedInt32(sx, group.name), checkedInt32(sy, group.name));
        bar.end.set_coord(checkedInt32(ex, group.name), checkedInt32(ey, group.name));
        bar.rect.set_rect(checkedInt32(rlx, group.name), checkedInt32(rly, group.name), checkedInt32(rux, group.name), checkedInt32(ruy, group.name));
        return bar;
      };

      const ResolvedRingBar bottom = make_bar(RingSide::kBottom, group.horiz_layer, group.horiz_width, hx0, yb - wh64 / 2, hx1, yb - wh64 / 2, hx0,
                                              yb - wh64, hx1, yb);
      const ResolvedRingBar top = make_bar(RingSide::kTop, group.horiz_layer, group.horiz_width, hx0, yt + wh64 / 2, hx1, yt + wh64 / 2, hx0, yt, hx1,
                                           yt + wh64);
      const ResolvedRingBar left = make_bar(RingSide::kLeft, group.vert_layer, group.vert_width, xl - wv64 / 2, vy0, xl - wv64 / 2, vy1, xl - wv64, vy0, xl,
                                            vy1);
      const ResolvedRingBar right = make_bar(RingSide::kRight, group.vert_layer, group.vert_width, xr + wv64 / 2, vy0, xr + wv64 / 2, vy1, xr, vy0,
                                             xr + wv64, vy1);

      for (const ResolvedRingBar& bar : {bottom, top, left, right}) {
        const RoutingLayer* rl = findRoutingLayer(bar.layer_name);
        const int64_t area = static_cast<int64_t>(bar.rect.get_width()) * static_cast<int64_t>(bar.rect.get_height());
        if (rl != nullptr && area < rl->get_min_area()) {
          FPLOG.error(Loc::current(), "PDN ring '", group.name, "' ", ringSideName(bar.side), " bar for net '", net_name, "' on ", bar.layer_name,
                      " violates min_area.");
        }
        group.bars.push_back(bar);
      }

      if (!group.single_layer) {
        const bool h_is_lower = h_layer->get_order() < v_layer->get_order();
        const std::string& bot_layer = h_is_lower ? group.horiz_layer : group.vert_layer;
        const std::string& top_layer = h_is_lower ? group.vert_layer : group.horiz_layer;
        auto add_corner = [&](const ResolvedRingBar& h_bar, const ResolvedRingBar& v_bar, const char* label) {
          ResolvedRingCorner corner;
          corner.group_idx = group.group_idx;
          corner.ring_idx = static_cast<int32_t>(i);
          corner.net_idx = net_idx;
          corner.net_name = net_name;
          corner.bottom_layer = bot_layer;
          corner.top_layer = top_layer;
          corner.bottom_rect = h_is_lower ? h_bar.rect : v_bar.rect;
          corner.top_rect = h_is_lower ? v_bar.rect : h_bar.rect;
          corner.overlap = getOverlapRect(h_bar.rect, v_bar.rect);
          corner.corner_label = label;
          group.corners.push_back(std::move(corner));
        };
        add_corner(bottom, left, "BL");
        add_corner(bottom, right, "BR");
        add_corner(top, left, "TL");
        add_corner(top, right, "TR");
      }
    }

    // 5. Enforce PRL spacing between concentric bars of the same group.
    if (net_count > 1) {
      const int32_t req_h
          = std::max(h_layer->get_spacing(), FPI.getRoutingLayerSpacing(h_layer->get_name(), group.horiz_width, checkedInt32(max_h_span, "h_span")));
      const int32_t req_v
          = std::max(v_layer->get_spacing(), FPI.getRoutingLayerSpacing(v_layer->get_name(), group.vert_width, checkedInt32(max_v_span, "v_span")));
      if (group.horiz_spacing < req_h) {
        FPLOG.error(Loc::current(), "PDN ring '", group.name, "' horizontal spacing ", static_cast<double>(group.horiz_spacing) / dbu, " um on ",
                    h_layer->get_name(), " is below required PRL spacing ", static_cast<double>(req_h) / dbu, " um.");
      }
      if (group.vert_spacing < req_v) {
        FPLOG.error(Loc::current(), "PDN ring '", group.name, "' vertical spacing ", static_cast<double>(group.vert_spacing) / dbu, " um on ",
                    v_layer->get_name(), " is below required PRL spacing ", static_cast<double>(req_v) / dbu, " um.");
      }
    }

    FPLOG.info(Loc::current(), "Resolved PDN ring '", group.name, "' (", group.single_layer ? "single-layer " + group.horiz_layer
                                                                                           : group.horiz_layer + "/" + group.vert_layer,
               ", ", group.nets.size(), " net(s), H_w=", static_cast<double>(group.horiz_width) / dbu, "um, V_w=",
               static_cast<double>(group.vert_width) / dbu, "um, outer=(", static_cast<double>(group.outer_outline.get_ll_x()) / dbu, ",",
               static_cast<double>(group.outer_outline.get_ll_y()) / dbu, ")-(", static_cast<double>(group.outer_outline.get_ur_x()) / dbu, ",",
               static_cast<double>(group.outer_outline.get_ur_y()) / dbu, ") um).");
    resolved_groups.push_back(std::move(group));
  }

  // 6. Validate all ring bars against placed obstacles and cross-group ring conflicts (fail-fast).
  const std::set<std::string> replaced_special_nets = replacedPGSpecialNetNames(database, config, &pg_model);
  const RingObstacleContext obs_ctx(database, config, replaced_special_nets);
  std::vector<const ResolvedRingBar*> all_bars;
  for (const auto& group : resolved_groups) {
    for (const auto& bar : group.bars) {
      all_bars.push_back(&bar);
    }
  }
  for (size_t i = 0; i < all_bars.size(); ++i) {
    const ResolvedRingBar& a = *all_bars[i];
    if (!rectContains(die, a.rect)) {
      FPLOG.error(Loc::current(), "PDN ring '", resolved_groups[a.group_idx].name, "' ", ringSideName(a.side), " bar for net '", a.net_name, "' on ",
                  a.layer_name, " extends outside die bounds.");
    }
    std::string reason;
    if (!obs_ctx.checkBarClear(a.layer_name, a.rect, a.net_idx, reason)) {
      FPLOG.error(Loc::current(), "PDN ring '", resolved_groups[a.group_idx].name, "' ", ringSideName(a.side), " bar for net '", a.net_name, "' on ",
                  a.layer_name, " ", reason, ".");
    }
    for (size_t j = i + 1; j < all_bars.size(); ++j) {
      const ResolvedRingBar& b = *all_bars[j];
      if (a.layer_name != b.layer_name) {
        continue;
      }
      if (a.net_idx != b.net_idx) {
        const int32_t req = obs_ctx.pairSpacing(a.layer_name, a.rect, b.rect, 0);
        if (rectsConflictWithSpacing(a.rect, b.rect, req)) {
          FPLOG.error(Loc::current(), "PDN ring '", resolved_groups[a.group_idx].name, "' (", a.net_name, ", ", ringSideName(a.side), ") conflicts with ring '",
                      resolved_groups[b.group_idx].name, "' (", b.net_name, ", ", ringSideName(b.side), ") on ", a.layer_name, " (required spacing ", req,
                      " DBU).");
        }
      } else if (a.group_idx != b.group_idx && a.is_horizontal() == b.is_horizontal() && rectsPositiveOverlap(a.rect, b.rect)) {
        FPLOG.error(Loc::current(), "PDN ring '", resolved_groups[a.group_idx].name, "' overlaps collinear ring '", resolved_groups[b.group_idx].name,
                    "' for net '", a.net_name, "' on ", a.layer_name, ".");
      }
    }
  }

  for (size_t idx = 0; idx < resolved_groups.size(); ++idx) {
    pg_model.get_ring_name_to_idx_map()[resolved_groups[idx].name] = static_cast<int32_t>(idx);
  }
  pg_model.get_ring_groups() = std::move(resolved_groups);

  FPLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

void PDNGenerator::materializeRingBars(PGModel& pg_model)
{
  if (pg_model.get_ring_groups().empty()) {
    return;
  }
  auto& segments = FPDM.getDatabase().get_pg_segment_list();
  size_t emitted = 0;
  for (const auto& group : pg_model.get_ring_groups()) {
    for (const auto& bar : group.bars) {
      PGSegment seg;
      seg.set_net_name(bar.net_name);
      seg.set_layer_name(bar.layer_name);
      seg.set_type(PGSegmentType::kRing);
      seg.set_width(bar.width);
      seg.set_start_coord(bar.start.get_x(), bar.start.get_y());
      seg.set_end_coord(bar.end.get_x(), bar.end.get_y());
      seg.set_generated(true);
      seg.set_ring_group_idx(bar.group_idx);
      segments.push_back(std::move(seg));
      ++emitted;
    }
  }
  FPLOG.info(Loc::current(), "Materialized ", emitted, " PDN ring bar segment(s).");
}

void PDNGenerator::validateRingGeometryAndClosure(PGModel& pg_model)
{
  const auto& groups = pg_model.get_ring_groups();
  if (groups.empty()) {
    return;
  }

  auto& database = FPDM.getDatabase();
  auto& segments = database.get_pg_segment_list();
  const PlanarRect& die = database.get_die();
  const bool technology_rules = hasTechnologyViaRules();
  const auto& net_map = database.get_pg_net_name_to_idx_map();

  // 1. Verify all materialized kRing segments still match their immutable planned geometry.
  std::map<std::tuple<int32_t, std::string, std::string, int32_t, int32_t, int32_t, int32_t, int32_t>, int32_t> expected_bars;
  for (const auto& group : groups) {
    for (const auto& bar : group.bars) {
      ++expected_bars[{bar.group_idx, bar.net_name, bar.layer_name, bar.width, bar.start.get_x(), bar.start.get_y(), bar.end.get_x(), bar.end.get_y()}];
    }
  }
  std::vector<size_t> ring_seg_indices;
  for (size_t idx = 0; idx < segments.size(); ++idx) {
    const auto& seg = segments[idx];
    if (seg.get_type() != PGSegmentType::kRing) {
      continue;
    }
    ring_seg_indices.push_back(idx);
    const auto key = std::make_tuple(seg.get_ring_group_idx(), seg.get_net_name(), seg.get_layer_name(), seg.get_width(), seg.get_start_x(), seg.get_start_y(),
                                     seg.get_end_x(), seg.get_end_y());
    auto it = expected_bars.find(key);
    if (it == expected_bars.end() || it->second <= 0) {
      FPLOG.error(Loc::current(), "PDN ring segment on '", seg.get_net_name(), "' layer ", seg.get_layer_name(), " was mutated after materialization.");
    } else {
      --it->second;
    }
  }
  for (const auto& [key, remaining] : expected_bars) {
    if (remaining != 0) {
      FPLOG.error(Loc::current(), "Missing ", remaining, " PDN ring bar segment(s) on '", std::get<1>(key), "' layer ", std::get<2>(key),
                  " after PDN cleanup.");
    }
  }

  // 2. Final PRL clearance audit on every kRing bar against all foreign PDN geometry and placed obstacles.
  const std::set<std::string> replaced_special_nets = replacedPGSpecialNetNames(database, FPDM.getConfig(), &pg_model);
  RingObstacleContext obs_ctx(database, FPDM.getConfig(), replaced_special_nets);
  for (size_t idx = 0; idx < segments.size(); ++idx) {
    auto& seg = segments[idx];
    const auto nit = net_map.find(seg.get_net_name());
    const int32_t net_id = nit == net_map.end() ? -1 : nit->second;
    if (seg.is_line() && seg.get_type() != PGSegmentType::kRing) {
      const PlanarRect rect = wireRect(seg);
      const int32_t w = std::min(rect.get_width(), rect.get_height());
      const int32_t l = std::max(rect.get_width(), rect.get_height());
      obs_ctx.metal.addSpaced(seg.get_layer_name(), rect, net_id, -1, FPI.getRoutingLayerSpacing(seg.get_layer_name(), w, l));
    } else if (seg.get_type() == PGSegmentType::kVia) {
      for (const auto& shape : viaLayerShapes(seg, technology_rules)) {
        const int32_t w = std::min(shape.get_width(), shape.get_height());
        const int32_t l = std::max(shape.get_width(), shape.get_height());
        obs_ctx.metal.addSpaced(shape.get_layer_name(), shape, net_id, -1, FPI.getRoutingLayerSpacing(shape.get_layer_name(), w, l));
      }
    }
  }
  for (size_t idx : ring_seg_indices) {
    const auto& seg = segments[idx];
    const PlanarRect rect = wireRect(seg);
    const int32_t net_id = net_map.at(seg.get_net_name());
    if (!rectContains(die, rect)) {
      FPLOG.error(Loc::current(), "Final PDN ring bar on '", seg.get_net_name(), "' layer ", seg.get_layer_name(), " falls outside die bounds.");
    }
    std::string reason;
    if (!obs_ctx.checkBarClear(seg.get_layer_name(), rect, net_id, reason)) {
      FPLOG.error(Loc::current(), "Final PDN ring bar on '", seg.get_net_name(), "' layer ", seg.get_layer_name(), " ", reason, ".");
    }
  }

  // 3. Verify every mandatory dual-layer corner still has a legal contained via stack connecting bottom and top bars.
  for (const auto& group : groups) {
    for (const auto& corner : group.corners) {
      bool corner_closed = false;
      for (auto& seg : segments) {
        if (seg.get_type() != PGSegmentType::kVia || seg.get_net_name() != corner.net_name) {
          continue;
        }
        if (seg.get_bottom_layer_name() != corner.bottom_layer || seg.get_top_layer_name() != corner.top_layer) {
          continue;
        }
        const auto shapes = viaLayerShapes(seg, technology_rules);
        if (shapes.empty()) {
          continue;
        }
        bool has_bot = false;
        bool has_top = false;
        bool contained = true;
        for (const auto& shape : shapes) {
          if (!rectContains(die, shape)) {
            contained = false;
            break;
          }
          if (shape.get_layer_name() == corner.bottom_layer) {
            has_bot = true;
            if (!rectContains(corner.bottom_rect, shape) || !rectsPositiveOverlap(shape, corner.overlap)) {
              contained = false;
              break;
            }
          } else if (shape.get_layer_name() == corner.top_layer) {
            has_top = true;
            if (!rectContains(corner.top_rect, shape) || !rectsPositiveOverlap(shape, corner.overlap)) {
              contained = false;
              break;
            }
          }
        }
        if (has_bot && has_top && contained) {
          corner_closed = true;
          break;
        }
      }
      if (!corner_closed) {
        FPLOG.error(Loc::current(), "PDN ring '", group.name, "' net '", corner.net_name, "' corner ", corner.corner_label,
                    " lacks a valid contained via stack between ", corner.bottom_layer, " and ", corner.top_layer, ".");
      }
    }
  }

  // 4. Verify every ring net has a unified physical supply component matching iLVS PDNChecker's
  //    highest-two-via-layer center-nearest supply reference.
  PGConnectivity connectivity = buildPGConnectivity();
  const int32_t center_x = (die.get_ll_x() + die.get_ur_x()) / 2;
  const int32_t center_y = (die.get_ll_y() + die.get_ur_y()) / 2;
  std::set<std::string> ring_nets;
  for (const auto& group : groups) {
    ring_nets.insert(group.nets.begin(), group.nets.end());
  }
  for (const std::string& net_name : ring_nets) {
    std::set<int32_t> via_layer_orders;
    std::vector<std::tuple<int32_t, int32_t, int32_t, PlanarRect>> net_vias;  // (seg_idx, low_ord, high_ord, rect)
    std::set<int32_t> ring_roots;
    std::set<int32_t> stripe_roots;
    for (int32_t idx = 0; idx < static_cast<int32_t>(segments.size()); ++idx) {
      auto& seg = segments[idx];
      if (seg.get_net_name() != net_name) {
        continue;
      }
      if (seg.get_type() == PGSegmentType::kRing) {
        ring_roots.insert(connectivity.getRoot(idx));
      } else if (seg.get_type() == PGSegmentType::kStripe) {
        stripe_roots.insert(connectivity.getRoot(idx));
      } else if (seg.get_type() == PGSegmentType::kVia) {
        const auto shapes = viaLayerShapes(seg, technology_rules);
        int32_t min_ord = INT32_MAX;
        int32_t max_ord = INT32_MIN;
        PlanarRect top_rect;
        for (const auto& s : shapes) {
          if (const auto* rl = findRoutingLayer(s.get_layer_name()); rl != nullptr) {
            via_layer_orders.insert(rl->get_order());
            min_ord = std::min(min_ord, rl->get_order());
            if (rl->get_order() >= max_ord) {
              max_ord = rl->get_order();
              top_rect = s;
            }
          }
        }
        if (min_ord < max_ord) {
          net_vias.emplace_back(idx, min_ord, max_ord, top_rect);
        }
      }
    }
    if (ring_roots.size() > 1) {
      FPLOG.error(Loc::current(), "PDN ring segments for net '", net_name, "' are split across ", ring_roots.size(),
                  " disconnected physical components; connect all ring groups cleanly.");
    }
    if (!stripe_roots.empty() && !ring_roots.empty()) {
      const int32_t rroot = *ring_roots.begin();
      if (!stripe_roots.contains(rroot)) {
        FPLOG.error(Loc::current(), "PDN ring for net '", net_name,
                    "' is physically disconnected from the core stripe mesh (enable extend_to_ring or add connecting layers).");
      }
    }
    if (via_layer_orders.size() < 2) {
      FPLOG.error(Loc::current(), "PDN net '", net_name,
                  "' has no cross-layer via transition; single-layer via-free core PDNs cannot satisfy iLVS supply-reference signoff.");
    } else if (!ring_roots.empty()) {
      const int32_t top_ord = *via_layer_orders.rbegin();
      const int32_t second_ord = *std::next(via_layer_orders.rbegin());
      int32_t best_idx = -1;
      int64_t best_dist = INT64_MAX;
      for (const auto& [vidx, low_ord, high_ord, rect] : net_vias) {
        if (high_ord != top_ord || low_ord > second_ord) {
          continue;
        }
        const int64_t cx = (static_cast<int64_t>(rect.get_ll_x()) + rect.get_ur_x()) / 2;
        const int64_t cy = (static_cast<int64_t>(rect.get_ll_y()) + rect.get_ur_y()) / 2;
        const int64_t dist = std::abs(cx - center_x) + std::abs(cy - center_y);
        if (best_idx < 0 || dist < best_dist) {
          best_idx = vidx;
          best_dist = dist;
        }
      }
      if (best_idx >= 0 && connectivity.getRoot(best_idx) != *ring_roots.begin()) {
        FPLOG.error(Loc::current(), "PDN ring for net '", net_name,
                    "' is not connected to the highest-layer iLVS supply reference component.");
      }
    }
  }
}

namespace {

int32_t ringPairSpacing(const RoutingLayer* layer, const PlanarRect& a, const PlanarRect& b)
{
  const int32_t base = layer == nullptr ? 0 : std::max(0, layer->get_spacing());
  if (layer == nullptr) {
    return base;
  }
  const int32_t prl = rectParallelRunLength(a, b);
  const int32_t wa = std::min(a.get_width(), a.get_height());
  const int32_t wb = std::min(b.get_width(), b.get_height());
  return std::max({base, FPI.getRoutingLayerSpacing(layer->get_name(), wa, prl), FPI.getRoutingLayerSpacing(layer->get_name(), wb, prl)});
}

}  // namespace

void PDNGenerator::extendMeshToRings(PGModel& pg_model)
{
  const auto& groups = pg_model.get_ring_groups();
  if (groups.empty()) {
    return;
  }

  Monitor monitor;
  Database& database = FPDM.getDatabase();
  const Config& config = FPDM.getConfig();
  auto& segments = database.get_pg_segment_list();
  const PlanarRect& die = database.get_die();
  const bool technology_rules = hasTechnologyViaRules();
  const auto& net_map = database.get_pg_net_name_to_idx_map();

  const std::set<std::string> replaced_special_nets = replacedPGSpecialNetNames(database, config, &pg_model);
  PGGeometryIndex foreign_geometry(std::max(1, 16 * database.get_micron_dbu()));
  indexPlacedInstanceGeometry(foreign_geometry, database);
  for (const auto& port : collectSurvivingIOPinPorts(database)) {
    foreign_geometry.add(port.layer_name, port.rect, -1);
  }
  for (const auto& obs : FPI.getRetainedRoutingObstacles(replaced_special_nets)) {
    if (!obs.is_cut) {
      int32_t nid = -1;
      if (!obs.net_name.empty()) {
        if (const auto it = net_map.find(obs.net_name); it != net_map.end()) {
          nid = it->second;
        }
      }
      foreign_geometry.addSpaced(obs.layer_name, PlanarRect(obs.ll_x, obs.ll_y, obs.ur_x, obs.ur_y), nid, -1, std::max(0, obs.min_spacing));
    }
  }
  for (auto& seg : segments) {
    if (seg.get_type() != PGSegmentType::kRing) {
      addPGSegmentGeometry(foreign_geometry, database, seg, technology_rules);
    }
  }

  auto find_target_bar = [&](const ResolvedRingGroup& group, RingSide side, const std::string& net_name) -> const ResolvedRingBar* {
    for (const auto& bar : group.bars) {
      if (bar.side == side && bar.net_name == net_name) {
        return &bar;
      }
    }
    return nullptr;
  };

  int32_t extended_ends = 0;
  for (PGSegment& seg : segments) {
    if (!seg.get_generated() || seg.get_spec_idx() < 0) {
      continue;
    }
    bool extend_enabled = false;
    std::string target_ring_name;
    if (seg.get_type() == PGSegmentType::kStripe) {
      if (static_cast<size_t>(seg.get_spec_idx()) >= config.pg_stripe_list.size()) {
        continue;
      }
      const PGStripe& spec = config.pg_stripe_list[seg.get_spec_idx()];
      extend_enabled = spec.has_extend_to_ring();
      target_ring_name = spec.get_extend_to_ring_name();
    } else if (seg.get_type() == PGSegmentType::kFollowPin) {
      if (static_cast<size_t>(seg.get_spec_idx()) >= config.pg_rail_list.size()) {
        continue;
      }
      const PGRail& spec = config.pg_rail_list[seg.get_spec_idx()];
      extend_enabled = spec.has_extend_to_ring();
      target_ring_name = spec.get_extend_to_ring_name();
    } else {
      continue;
    }
    if (!extend_enabled) {
      continue;
    }

    const int32_t group_idx = pg_model.resolveRingGroupIdx(target_ring_name);
    if (group_idx < 0) {
      FPLOG.error(Loc::current(), "Unable to resolve extend_to_ring target '", target_ring_name, "' for layer '", seg.get_layer_name(), "'.");
    }
    const ResolvedRingGroup& group = groups[group_idx];
    const RoutingLayer* seg_layer = findRoutingLayer(seg.get_layer_name());
    const auto net_it = net_map.find(seg.get_net_name());
    if (seg_layer == nullptr || net_it == net_map.end()) {
      continue;
    }
    const int32_t net_id = net_it->second;
    const bool horiz = seg.is_horizontal();
    if (!horiz && !seg.is_vertical()) {
      continue;
    }

    auto try_extend_end = [&](bool high_side) {
      if (high_side ? !seg.has_core_high_end() : !seg.has_core_low_end()) {
        return;
      }
      const RingSide target_side = horiz ? (high_side ? RingSide::kRight : RingSide::kLeft) : (high_side ? RingSide::kTop : RingSide::kBottom);
      const ResolvedRingBar* target_bar = find_target_bar(group, target_side, seg.get_net_name());
      if (target_bar == nullptr) {
        return;
      }
      const bool same_layer = seg.get_layer_name() == target_bar->layer_name;
      if (!same_layer && !isLayerPairConfigured(seg.get_layer_name(), target_bar->layer_name)) {
        FPLOG.error(Loc::current(), "Layer '", seg.get_layer_name(), "' requests extend_to_ring='", group.name, "' whose ",
                    (horiz ? "vertical" : "horizontal"), " bar is on '", target_bar->layer_name,
                    "', but that layer pair is missing from pdn_generator.connect_layers.");
      }

      const PlanarRect seg_rect = wireRect(seg);
      const bool within_tangent = horiz ? (seg_rect.get_ll_y() >= target_bar->rect.get_ll_y() && seg_rect.get_ur_y() <= target_bar->rect.get_ur_y())
                                        : (seg_rect.get_ll_x() >= target_bar->rect.get_ll_x() && seg_rect.get_ur_x() <= target_bar->rect.get_ur_x());
      if (!within_tangent) {
        return;
      }

      const int32_t old_coord = horiz ? (high_side ? seg.get_ur_x() : seg.get_ll_x()) : (high_side ? seg.get_ur_y() : seg.get_ll_y());
      const int32_t new_coord
          = horiz ? (high_side ? target_bar->rect.get_ur_x() : target_bar->rect.get_ll_x()) : (high_side ? target_bar->rect.get_ur_y() : target_bar->rect.get_ll_y());
      if (high_side ? (new_coord <= old_coord) : (new_coord >= old_coord)) {
        return;
      }

      const PlanarRect ext_rect = horiz ? PlanarRect(high_side ? old_coord : new_coord, seg_rect.get_ll_y(), high_side ? new_coord : old_coord, seg_rect.get_ur_y())
                                        : PlanarRect(seg_rect.get_ll_x(), high_side ? old_coord : new_coord, seg_rect.get_ur_x(), high_side ? new_coord : old_coord);
      if (!rectContains(die, ext_rect)) {
        return;
      }

      // Check every ring bar across all groups on the same layer: a foreign-net
      // same-layer crossing is a hard configuration error (cannot short rings).
      for (const auto& other_group : groups) {
        for (const auto& other_bar : other_group.bars) {
          if (other_bar.layer_name != seg.get_layer_name() || other_bar.net_idx == net_id) {
            continue;
          }
          const int32_t req = ringPairSpacing(seg_layer, ext_rect, other_bar.rect);
          if (rectsConflictWithSpacing(ext_rect, other_bar.rect, req)) {
            FPLOG.error(Loc::current(), "Same-layer ", seg.get_layer_name(), " mesh segment for net '", seg.get_net_name(),
                        "' extending to ring '", group.name, "' conflicts with foreign ring bar for net '", other_bar.net_name, "' in ring '",
                        other_group.name, "'.");
          }
        }
      }

      const int32_t ext_len = std::max(ext_rect.get_width(), ext_rect.get_height());
      const int32_t ext_sp = std::max(seg_layer->get_spacing(), FPI.getRoutingLayerSpacing(seg_layer->get_name(), seg.get_width(), ext_len));
      if (!foreign_geometry.clear(seg.get_layer_name(), ext_rect, net_id, ext_sp)) {
        return;
      }

      if (horiz) {
        if (high_side == (seg.get_start_x() <= seg.get_end_x())) {
          seg.set_end_x(new_coord);
        } else {
          seg.set_start_x(new_coord);
        }
      } else {
        if (high_side == (seg.get_start_y() <= seg.get_end_y())) {
          seg.set_end_y(new_coord);
        } else {
          seg.set_start_y(new_coord);
        }
      }
      ++extended_ends;
    };

    try_extend_end(false);
    try_extend_end(true);
  }

  FPLOG.info(Loc::current(), "Extended ", extended_ends, " mesh endpoint(s) to PDN ring(s).", monitor.getStatsInfo());
}

void PDNGenerator::buildMandatoryRingConnections(PGModel& pg_model)
{
  const auto& groups = pg_model.get_ring_groups();
  if (groups.empty()) {
    return;
  }

  Monitor monitor;
  Database& database = FPDM.getDatabase();
  auto& segments = database.get_pg_segment_list();
  const PlanarRect& die = database.get_die();
  const int32_t grid = std::max(1, database.get_manufacture_grid());
  const bool technology_rules = hasTechnologyViaRules();

  const std::set<std::string> replaced_special_nets = replacedPGSpecialNetNames(database, FPDM.getConfig(), &pg_model);
  PGGeometryIndex geometry(std::max(1, 16 * database.get_micron_dbu()));
  PGCutGeometryIndex cut_geometry(database);
  indexPlacedInstanceGeometry(geometry, database);
  indexPlacedInstanceCutGeometry(cut_geometry, database, &replaced_special_nets);
  for (const auto& port : collectSurvivingIOPinPorts(database)) {
    geometry.add(port.layer_name, port.rect, -1);
  }
  const auto& net_map = database.get_pg_net_name_to_idx_map();
  for (const auto& obs : FPI.getRetainedRoutingObstacles(replaced_special_nets)) {
    if (obs.is_cut) {
      continue;
    }
    int32_t nid = -1;
    if (!obs.net_name.empty()) {
      if (const auto it = net_map.find(obs.net_name); it != net_map.end()) {
        nid = it->second;
      }
    }
    const PlanarRect r(obs.ll_x, obs.ll_y, obs.ur_x, obs.ur_y);
    geometry.addSpaced(obs.layer_name, r, nid, -1, std::max(0, obs.min_spacing));
  }
  for (auto& seg : segments) {
    addPGSegmentGeometry(geometry, database, seg, technology_rules);
    addPGSegmentCutGeometry(cut_geometry, database, seg, technology_rules);
  }

  int32_t placed_corners = 0;
  for (const auto& group : groups) {
    for (const auto& corner : group.corners) {
      if (technology_rules && FPI.getPGViaMinSize(corner.bottom_layer, corner.top_layer) == std::make_pair(0, 0)) {
        FPLOG.error(Loc::current(), "PDN ring '", group.name, "' cannot build corner ", corner.corner_label, " via between ", corner.bottom_layer,
                    " and ", corner.top_layer, ": missing technology via rule.");
      }
      auto legal = [&](PGSegment& via) -> bool {
        const auto shapes = viaLayerShapes(via, technology_rules);
        if (shapes.empty()) {
          return false;
        }
        for (const auto& s : shapes) {
          if (!rectContains(die, s)) {
            return false;
          }
          if (s.get_layer_name() == corner.bottom_layer && !rectContains(corner.bottom_rect, s)) {
            return false;
          }
          if (s.get_layer_name() == corner.top_layer && !rectContains(corner.top_rect, s)) {
            return false;
          }
        }
        return viaClearsGeometry(via, geometry, corner.net_idx, technology_rules, &cut_geometry);
      };
      const auto landing = legalLayerCrossing(corner.bottom_layer, corner.bottom_rect, corner.top_layer, corner.top_rect, corner.overlap, grid, false,
                                              cut_geometry, corner.net_idx, legal);
      if (!landing) {
        FPLOG.error(Loc::current(), "Failed to place mandatory corner via for PDN ring '", group.name, "' net '", corner.net_name, "' corner ",
                    corner.corner_label, " between ", corner.bottom_layer, " and ", corner.top_layer, " at (", corner.overlap.get_ll_x(), ",",
                    corner.overlap.get_ll_y(), ")-(", corner.overlap.get_ur_x(), ",", corner.overlap.get_ur_y(), ").");
      }
      const size_t before = segments.size();
      if (!addViaSegment(pg_model, corner.net_name, corner.bottom_layer, corner.top_layer, "", landing->x, landing->y, landing->width, landing->height,
                         false)) {
        FPLOG.error(Loc::current(), "Failed to commit mandatory corner via for PDN ring '", group.name, "' net '", corner.net_name, "' corner ",
                    corner.corner_label, ".");
      }
      if (segments.size() > before) {
        segments.back().mark_mandatory_ring_via();
        addPGSegmentGeometry(geometry, database, segments.back(), technology_rules);
        addPGSegmentCutGeometry(cut_geometry, database, segments.back(), technology_rules);
      }
      ++placed_corners;
    }
  }

  FPLOG.info(Loc::current(), "Placed ", placed_corners, " mandatory PDN ring corner via stack(s).", monitor.getStatsInfo());
  connectRingMeshCrossings(pg_model);
}

void PDNGenerator::connectRingMeshCrossings(PGModel& pg_model)
{
  if (pg_model.get_ring_groups().empty()) {
    return;
  }

  Database& database = FPDM.getDatabase();
  auto& segments = database.get_pg_segment_list();
  const PlanarRect& die = database.get_die();
  const int32_t grid = std::max(1, database.get_manufacture_grid());
  const bool technology_rules = hasTechnologyViaRules();
  const auto& net_map = database.get_pg_net_name_to_idx_map();

  std::vector<size_t> ring_indices;
  std::vector<size_t> other_indices;
  for (size_t idx = 0; idx < segments.size(); ++idx) {
    const auto& seg = segments[idx];
    if (!seg.is_line() || seg.get_type() == PGSegmentType::kIoWire) {
      continue;
    }
    if (seg.get_type() == PGSegmentType::kRing) {
      ring_indices.push_back(idx);
    } else {
      other_indices.push_back(idx);
    }
  }
  if (ring_indices.empty()) {
    return;
  }

  const std::set<std::string> replaced_special_nets = replacedPGSpecialNetNames(database, FPDM.getConfig(), &pg_model);
  PGGeometryIndex geometry(std::max(1, 16 * database.get_micron_dbu()));
  PGCutGeometryIndex cut_geometry(database);
  indexPlacedInstanceGeometry(geometry, database);
  indexPlacedInstanceCutGeometry(cut_geometry, database, &replaced_special_nets);
  for (const auto& port : collectSurvivingIOPinPorts(database)) {
    geometry.add(port.layer_name, port.rect, -1);
  }
  for (const auto& obs : FPI.getRetainedRoutingObstacles(replaced_special_nets)) {
    if (obs.is_cut) {
      continue;
    }
    int32_t nid = -1;
    if (!obs.net_name.empty()) {
      if (const auto it = net_map.find(obs.net_name); it != net_map.end()) {
        nid = it->second;
      }
    }
    geometry.addSpaced(obs.layer_name, PlanarRect(obs.ll_x, obs.ll_y, obs.ur_x, obs.ur_y), nid, -1, std::max(0, obs.min_spacing));
  }
  for (auto& seg : segments) {
    addPGSegmentGeometry(geometry, database, seg, technology_rules);
    addPGSegmentCutGeometry(cut_geometry, database, seg, technology_rules);
  }

  int32_t added_vias = 0;
  auto connect_pair = [&](size_t idx_a, size_t idx_b, bool a_is_ring, bool b_is_ring) {
    const PGSegment& seg_a = segments[idx_a];
    const PGSegment& seg_b = segments[idx_b];
    if (seg_a.get_net_name() != seg_b.get_net_name() || seg_a.get_layer_name() == seg_b.get_layer_name()) {
      return;
    }
    if (seg_a.is_horizontal() == seg_b.is_horizontal()) {
      return;
    }
    if (a_is_ring && b_is_ring && seg_a.get_ring_group_idx() == seg_b.get_ring_group_idx()) {
      return;  // Already handled as mandatory corners.
    }
    if (!isLayerPairConfigured(seg_a.get_layer_name(), seg_b.get_layer_name())) {
      return;
    }
    const RoutingLayer* la = findRoutingLayer(seg_a.get_layer_name());
    const RoutingLayer* lb = findRoutingLayer(seg_b.get_layer_name());
    if (la == nullptr || lb == nullptr) {
      return;
    }
    const PlanarRect ra = wireRect(seg_a);
    const PlanarRect rb = wireRect(seg_b);
    const PlanarRect overlap = getOverlapRect(ra, rb);
    if (overlap.get_width() <= 0 || overlap.get_height() <= 0) {
      return;
    }

    const bool a_lower = la->get_order() < lb->get_order();
    const std::string& bot_layer = a_lower ? seg_a.get_layer_name() : seg_b.get_layer_name();
    const std::string& top_layer = a_lower ? seg_b.get_layer_name() : seg_a.get_layer_name();
    const PlanarRect& bot_rect = a_lower ? ra : rb;
    const PlanarRect& top_rect = a_lower ? rb : ra;
    const bool bot_is_ring = a_lower ? a_is_ring : b_is_ring;
    const bool top_is_ring = a_lower ? b_is_ring : a_is_ring;
    const bool followpin_crossing = seg_a.get_type() == PGSegmentType::kFollowPin || seg_b.get_type() == PGSegmentType::kFollowPin;
    const int32_t net_id = net_map.at(seg_a.get_net_name());

    auto legal = [&](PGSegment& via) -> bool {
      const auto shapes = viaLayerShapes(via, technology_rules);
      if (shapes.empty()) {
        return false;
      }
      for (const auto& s : shapes) {
        if (!rectContains(die, s)) {
          return false;
        }
        // Keep ring bars strictly immutable: via metal on any ring layer must stay inside the ring bar.
        if (bot_is_ring && s.get_layer_name() == bot_layer && !rectContains(bot_rect, s)) {
          return false;
        }
        if (top_is_ring && s.get_layer_name() == top_layer && !rectContains(top_rect, s)) {
          return false;
        }
      }
      return viaClearsGeometry(via, geometry, net_id, technology_rules, &cut_geometry);
    };
    const auto landing
        = legalLayerCrossing(bot_layer, bot_rect, top_layer, top_rect, overlap, grid, followpin_crossing, cut_geometry, net_id, legal);
    if (!landing) {
      ++_rejected_via_count;
      return;
    }
    const size_t before = segments.size();
    if (addViaSegment(pg_model, seg_a.get_net_name(), bot_layer, top_layer, "", landing->x, landing->y, landing->width, landing->height,
                      followpin_crossing)
        && segments.size() > before) {
      segments.back().mark_mandatory_ring_via();
      addPGSegmentGeometry(geometry, database, segments.back(), technology_rules);
      addPGSegmentCutGeometry(cut_geometry, database, segments.back(), technology_rules);
      ++added_vias;
    }
  };

  // Cross-group perpendicular ring-to-ring crossings.
  for (size_t i = 0; i < ring_indices.size(); ++i) {
    for (size_t j = i + 1; j < ring_indices.size(); ++j) {
      connect_pair(ring_indices[i], ring_indices[j], true, true);
    }
  }
  // Ring-to-mesh (stripe / followpin) crossings.
  for (size_t r_idx : ring_indices) {
    for (size_t o_idx : other_indices) {
      connect_pair(r_idx, o_idx, true, false);
    }
  }
  if (added_vias > 0) {
    FPLOG.info(Loc::current(), "Added ", added_vias, " PDN ring-to-mesh / cross-ring via stack(s).");
  }
}

}  // namespace ifp
