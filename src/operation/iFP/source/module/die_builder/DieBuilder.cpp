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
#include "DieBuilder.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <set>
#include <string>
#include <vector>

#include "DataManager.hpp"
#include "FPInterface.hpp"
#include "Logger.hpp"
#include "MPPlacementUtil.hpp"
#include "Monitor.hpp"
#include "ReplayCapture.hpp"
#include "Utility.hpp"

namespace ifp {

// public

void DieBuilder::initInst()
{
  if (_db_instance == nullptr) {
    _db_instance = new DieBuilder();
  }
}

DieBuilder& DieBuilder::getInst()
{
  if (_db_instance == nullptr) {
    FPLOG.error(Loc::current(), "The instance not initialized!");
  }
  return *_db_instance;
}

void DieBuilder::destroyInst()
{
  if (_db_instance != nullptr) {
    delete _db_instance;
    _db_instance = nullptr;
  }
}

// function

namespace {

int32_t checkedDBU(double value)
{
  if (!std::isfinite(value) || value < 0 || value > INT32_MAX) {
    FPLOG.error(Loc::current(), "Die or core dimension is outside the supported DBU range.");
  }
  return static_cast<int32_t>(value);
}

int32_t alignUpChecked(int64_t value, int32_t step)
{
  const int64_t aligned = (value + step - 1) / step * step;
  if (aligned > INT32_MAX) {
    FPLOG.error(Loc::current(), "Aligned core dimension is outside the supported DBU range.");
  }
  return static_cast<int32_t>(aligned);
}

int32_t ioTrackPitch(const RoutingLayer& layer)
{
  const auto pitch = layer.get_prefer_direction() == Direction::kHorizontal ? layer.get_pitch_y() : layer.get_pitch_x();
  return pitch > 0 ? pitch : layer.get_prefer_track_pitch();
}

int64_t ioSnapTrack(int64_t value, const RoutingLayer& layer, bool up)
{
  const int64_t pitch = ioTrackPitch(layer);
  const auto offset = layer.get_prefer_direction() == Direction::kHorizontal ? layer.get_offset_y() : layer.get_offset_x();
  const auto origin = offset < 0 ? std::max(layer.get_prefer_track_offset(), 0) : offset;
  const int64_t mod = ((value - origin) % pitch + pitch) % pitch;
  return value - mod + (up && mod ? pitch : 0);
}

// Mirrors IOPlacer::makeTracks() capacity calculation for a single (edge, layer) pair.
// Returns -1 when the die span cannot fit the layer's minimum IO pin depth.
int64_t ioEdgeLayerCapacity(const RoutingLayer& layer, const RoutingLayer& access, bool increasing, int64_t along_lo, int64_t along_hi,
                            int64_t perp_lo, int64_t perp_hi, int64_t die_along_lo, int64_t die_along_hi, int64_t* out_stride = nullptr,
                            int64_t* out_guard = nullptr)
{
  const int32_t width = layer.get_min_width();
  const int64_t pitch = ioTrackPitch(layer);
  const int64_t access_pitch = ioTrackPitch(access);
  if (width <= 0 || pitch <= 0 || access_pitch <= 0) {
    return -1;
  }
  const int64_t half = (int64_t{width} + 1) / 2;
  const int64_t min_depth = (int64_t{layer.get_min_area()} + width - 1) / width;
  const int64_t distance = std::max(half, min_depth - half);
  const int64_t boundary = increasing ? perp_lo : perp_hi;
  const int64_t track = ioSnapTrack(boundary + (increasing ? distance : -distance), access, increasing);
  const int64_t depth = std::abs(track - boundary) + half;
  if (depth > INT32_MAX || depth > perp_hi - perp_lo) {
    return -1;
  }
  const int32_t spacing = std::max(layer.get_spacing(), FPI.getRoutingLayerSpacing(layer.get_name(), width, static_cast<int32_t>(depth)));
  const int64_t stride = (int64_t{width} + spacing + pitch - 1) / pitch * pitch;
  if (stride <= 0) {
    return -1;
  }
  if (out_stride != nullptr) {
    *out_stride = stride;
  }
  if (out_guard != nullptr) {
    *out_guard = access_pitch;
  }
  const int64_t lo = std::max(along_lo, die_along_lo + access_pitch);
  const int64_t hi = std::min(along_hi, die_along_hi - access_pitch);
  const int64_t first = ioSnapTrack(lo + width / 2, layer, true);
  const int64_t last = ioSnapTrack(hi - half, layer, false);
  if (first < INT32_MIN || first > INT32_MAX || last < INT32_MIN || last > INT32_MAX) {
    return -1;
  }
  return last < first ? 0 : (last - first) / stride + 1;
}
}  // namespace

void DieBuilder::build()
{
  Monitor monitor;
  FPLOG.info(Loc::current(), "Starting...");

  buildFloorplan();
  captureReplay("die_core_rows", "init floorplan");
  buildTrackList();

  FPLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

void DieBuilder::buildFloorplan()
{
  const Config& config = FPDM.getConfig();
  if (config.die_mode != DieMode::kDieUtil && config.die_mode != DieMode::kDieSize) {
    return;
  }
  Database& database = FPDM.getDatabase();
  const int32_t dbu = database.get_micron_dbu();
  const auto site = database.get_site_map().find(config.die_site_name);
  if (dbu <= 0 || site == database.get_site_map().end() || site->second.get_width() <= 0 || site->second.get_height() <= 0) {
    FPLOG.error(Loc::current(), "Invalid micron DBU or site dimensions for '", config.die_site_name, "'.");
  }
  auto to_dbu = [dbu](double micron) {
    if (micron < 0) {
      FPLOG.error(Loc::current(), "Die dimensions and margins must be nonnegative.");
    }
    return checkedDBU(std::round(micron * dbu));
  };
  const int32_t left = to_dbu(config.die_margin_left_micron);
  const int32_t bottom = to_dbu(config.die_margin_bottom_micron);
  const int32_t right = to_dbu(config.die_margin_right_micron);
  const int32_t top = to_dbu(config.die_margin_top_micron);
  int32_t width, height, ux, uy;
  if (config.die_mode == DieMode::kDieUtil) {
    const double utilization = config.die_utilization;
    const double aspect = config.die_aspect_ratio;
    if (!(utilization > 0 && utilization <= 1) || !std::isfinite(aspect) || aspect <= 0) {
      FPLOG.error(Loc::current(), "Expected die utilization in (0, 1] and a finite positive aspect ratio.");
    }
    const double area = database.get_cell_area() / utilization;
    if (!std::isfinite(area) || area <= 0) {
      FPLOG.errorWithCode(Logger::kInfeasible, Loc::current(), "Invalid core area for the requested die utilization.");
    }
    const double h = std::sqrt(area / aspect);
    if (!std::isfinite(h) || h <= 0) {
      FPLOG.error(Loc::current(), "Invalid core height for the requested aspect ratio.");
    }
    const double w = area / h;
    int64_t core_width = alignUpChecked(checkedDBU(std::ceil(w * dbu)), site->second.get_width());
    int64_t core_height = alignUpChecked(checkedDBU(std::ceil(h * dbu)), site->second.get_height());

    // Ensure auto-sized die_util cores always fit all in-core hard macros
    // (including placement halo clearance and multi-macro packing), whether unplaced
    // (pre-floorplan) or already fixed/placed (post-floorplan), while leaving cores
    // that already comfortably fit every macro bit-identical.
    std::vector<mp::Point> in_core_macros;
    double max_macro_w_um = 0.0;
    double max_macro_h_um = 0.0;
    double total_macro_body_um2 = 0.0;
    int32_t max_placed_x = left, max_placed_y = bottom;
    auto include = [&](const PlanarRect& rect) {
      max_placed_x = std::max(max_placed_x, rect.get_ur_x());
      max_placed_y = std::max(max_placed_y, rect.get_ur_y());
    };
    const auto& masters = database.get_cell_master_map();
    for (const auto& cell : database.get_instance_list()) {
      if (cell.is_delete_instance() || (!cell.get_macro() && !cell.get_placed())) {
        continue;
      }
      const auto master_it = masters.find(cell.get_master_name());
      if (master_it != masters.end() && mp::isPeripheral(master_it->second)) {
        continue;
      }
      const auto& body = cell.get_bounding_rect();
      if (cell.get_placed()) {
        include(body);
        if (cell.has_imported_placement_halo()) {
          include(cell.get_imported_placement_halo_rect());
        }
      }
      if (!cell.get_macro() || master_it == masters.end()) {
        continue;
      }
      const auto& master = master_it->second;
      const bool oriented = cell.get_placed() && body.get_width() > 0 && body.get_height() > 0;
      const double mw = static_cast<double>(oriented ? body.get_width() : master.get_width()) / dbu;
      const double mh = static_cast<double>(oriented ? body.get_height() : master.get_height()) / dbu;
      if (mw <= 0.0 || mh <= 0.0) {
        continue;
      }
      in_core_macros.push_back({mw, mh});
      max_macro_w_um = std::max(max_macro_w_um, mw);
      max_macro_h_um = std::max(max_macro_h_um, mh);
      total_macro_body_um2 += mw * mh;
    }
    const int32_t grid = std::max(1, database.get_manufacture_grid());
    const int32_t lx = alignUpChecked(left, grid), ly = alignUpChecked(bottom, grid);
    const bool multi = in_core_macros.size() > 1;
    const bool dense_multi_macro = multi && area > 0.0 && total_macro_body_um2 / area > 0.35;
    const int64_t initial_width = core_width, initial_height = core_height;
    if (multi) {
      // Evaluate the actual available length after snapping the lower corner.
      core_width = FPUTIL.alignDown(std::max<int64_t>(0, core_width - (lx - left)), site->second.get_width());
      core_height = FPUTIL.alignDown(std::max<int64_t>(0, core_height - (ly - bottom)), site->second.get_height());
    }
    // Re-evaluate congestion after growth, since the adaptive halo can increase with free area.
    while (!in_core_macros.empty()) {
      double halo_um = std::max(0.0, config.macro_placement_halo);
      double spacing_um = 0.0;
      double pin_halo_ref_um = 0.0;
      mp::ArrayChannels channels;
      if (multi) {
        Core trial;
        trial.set_core_site_name(config.die_site_name);
        trial.set_rect(lx, ly, checkedDBU(lx + core_width), checkedDBU(ly + core_height));
        const auto plan = mp::deriveAdaptiveHaloAndSpacing(database, config, &trial);
        mp::DrcAwareOptions opts;
        mp::configureMacroSpacing(opts, plan, config);
        halo_um = std::max(opts.halo_um, opts.edge_inset_um);
        spacing_um = opts.spacing_um;
        opts.spacing_explicit = config.macro_spacing_micron >= 0;
        if (dense_multi_macro) {
          pin_halo_ref_um = plan.pin_halo_ref_um;
          if (!opts.spacing_explicit)
            spacing_um = std::max(spacing_um, plan.nonpin_halo_um + pin_halo_ref_um);
        }
        opts.buffer_reach_um = mp::resolveBufferReach(config, plan);
        if (opts.buffer_reach_um && (in_core_macros.size() > 4 || std::max(max_macro_w_um, max_macro_h_um) > *opts.buffer_reach_um)) {
          const auto access = mp::buildBufferAccessContext(database, config, plan, mp::minPGChannelWidth(database, config), &trial);
          opts.buffer_access = access.get();
          channels = mp::arrayChannels(opts);
        }
      }
      auto shelfExtent = [&](double limit, bool vertical) {
        const auto layout = mp::macroShelf(in_core_macros, limit - 2 * halo_um, vertical, spacing_um, channels);
        return 2 * halo_um + (vertical ? layout.width : layout.height);
      };
      const double min_single_w_um = max_macro_w_um + 2.0 * halo_um;
      const double min_single_h_um = max_macro_h_um + 2.0 * halo_um;
      const double init_core_w_um = static_cast<double>(core_width) / dbu;
      const double init_core_h_um = static_cast<double>(core_height) / dbu;
      constexpr double kEps = 1e-9;
      const bool single_fits = init_core_w_um + kEps >= min_single_w_um && init_core_h_um + kEps >= min_single_h_um;
      const bool multi_fits = !multi || shelfExtent(init_core_w_um, false) <= init_core_h_um + kEps
                              || shelfExtent(init_core_h_um, true) <= init_core_w_um + kEps;
      const bool reserve_pin_area = dense_multi_macro && (pin_halo_ref_um > 0.0 || config.macro_adaptive_halo_spacing);
      const double pin_halo_um = std::max(halo_um, pin_halo_ref_um);
      double macro_halo_area_um2 = 0.0;
      for (const auto& [mw, mh] : in_core_macros) {
        macro_halo_area_um2 += reserve_pin_area ? (mw + halo_um + pin_halo_um) * (mh + halo_um + pin_halo_um)
                                                : (mw + 2.0 * halo_um) * (mh + 2.0 * halo_um);
      }
      const double stdcell_area_um2 = std::max(0.0, database.get_cell_area() - total_macro_body_um2);
      const double eff_area = std::max(area, macro_halo_area_um2 + stdcell_area_um2 / utilization);
      if (single_fits && multi_fits && (!reserve_pin_area || init_core_w_um * init_core_h_um + kEps >= eff_area)) {
        break;
      }
      double adj_w = w;
      double adj_h = h;
      if (min_single_w_um > adj_w && min_single_h_um <= adj_h) {
        adj_w = min_single_w_um;
        adj_h = std::max(min_single_h_um, eff_area / adj_w);
      } else if (min_single_h_um > adj_h && min_single_w_um <= adj_w) {
        adj_h = min_single_h_um;
        adj_w = std::max(min_single_w_um, eff_area / adj_h);
      } else {
        adj_w = std::max(adj_w, min_single_w_um);
        adj_h = std::max(adj_h, min_single_h_um);
        if (adj_w * adj_h < eff_area) {
          const double scale = std::sqrt(eff_area / (adj_w * adj_h));
          adj_w *= scale;
          adj_h *= scale;
        }
      }
      if (multi) {
        adj_w = std::max(adj_w, init_core_w_um);
        adj_h = std::max(adj_h, init_core_h_um);
        const double cand_h = std::max(adj_h, shelfExtent(adj_w, false));
        const double cand_w = std::max(adj_w, shelfExtent(adj_h, true));
        if (adj_w * cand_h <= cand_w * adj_h) {
          adj_h = cand_h;
        } else {
          adj_w = cand_w;
        }
      }
      core_width = alignUpChecked(checkedDBU(std::ceil(adj_w * dbu)), site->second.get_width());
      core_height = alignUpChecked(checkedDBU(std::ceil(adj_h * dbu)), site->second.get_height());
      FPLOG.info(Loc::current(), "Expanded die_util core for ", in_core_macros.size(), " hard macro(s) (max=", max_macro_w_um, "x",
                 max_macro_h_um, " um, halo=", halo_um, " um): ", init_core_w_um, "x", init_core_h_um, " um -> ",
                 static_cast<double>(core_width) / dbu, "x", static_cast<double>(core_height) / dbu, " um.");
      if (!multi || !config.macro_adaptive_halo_spacing) {
        break;
      }
    }
    if (multi) {
      core_width = std::max(initial_width, core_width + lx - left);
      core_height = std::max(initial_height, core_height + ly - bottom);
    }
    // buildCore snaps the lower corner up before rounding the available length down.
    auto coverPlaced = [](int64_t length, int32_t origin, int32_t snapped, int32_t upper, int32_t pitch) {
      const int64_t required = alignUpChecked(std::max(0, upper - snapped), pitch);
      return std::max(length, required + snapped - origin);
    };
    core_width = coverPlaced(core_width, left, lx, max_placed_x, site->second.get_width());
    core_height = coverPlaced(core_height, bottom, ly, max_placed_y, site->second.get_height());

    // Ensure auto-sized die_util cores have enough perimeter IO track slots for all signal IO pins
    // when auto IO pin placement is active, while leaving cores that already fit bit-identical.
    if (config.io_placer_mode == IOPlacerMode::kIOPin && config.io_pin_placement_mode != PlacementMode::kFile
        && !config.io_pin_layer_name_list.empty()) {
      int64_t signal_io_count = 0;
      for (const auto& pin : database.get_io_pin_list()) {
        if (!pin.get_special_net()) {
          ++signal_io_count;
        }
      }
      if (signal_io_count > 0) {
        std::vector<const RoutingLayer*> horizontal;
        std::vector<const RoutingLayer*> vertical;
        std::set<std::string> seen_layers;
        const auto& layer_map = database.get_routing_layer_name_to_idx_map();
        const auto& layer_list = database.get_routing_layer_list();
        for (const auto& name : config.io_pin_layer_name_list) {
          const auto it = layer_map.find(name);
          if (!seen_layers.insert(name).second || it == layer_map.end()) {
            continue;
          }
          const auto& layer = layer_list.at(it->second);
          if (layer.get_min_width() <= 0 || ioTrackPitch(layer) <= 0 || layer.get_prefer_direction() == Direction::kNone) {
            continue;
          }
          (layer.get_prefer_direction() == Direction::kHorizontal ? horizontal : vertical).push_back(&layer);
        }
        if (!horizontal.empty() && !vertical.empty()) {
          const int32_t site_w = site->second.get_width();
          const int32_t site_h = site->second.get_height();
          const int32_t grid = std::max(1, database.get_manufacture_grid());
          const int64_t core_lx = alignUpChecked(left, grid);
          const int64_t core_ly = alignUpChecked(bottom, grid);

          auto compute_io_slots = [&](int64_t cand_w, int64_t cand_h, double* out_rate_w = nullptr, double* out_rate_h = nullptr,
                                      double* out_loss_slots = nullptr) -> int64_t {
            if (left + cand_w + right > INT32_MAX || bottom + cand_h + top > INT32_MAX) {
              return -1;
            }
            const int64_t die_w = left + cand_w + right;
            const int64_t die_h = bottom + cand_h + top;
            const int64_t eff_w = FPUTIL.alignDown(std::max<int64_t>(0, left + cand_w - core_lx), site_w);
            const int64_t eff_h = FPUTIL.alignDown(std::max<int64_t>(0, bottom + cand_h - core_ly), site_h);
            if (eff_w < site_w || eff_h < site_h) {
              return -1;
            }
            const int64_t core_ux = core_lx + eff_w;
            const int64_t core_uy = core_ly + eff_h;

            int64_t total_slots = 0;
            double rate_w = 0.0;
            double rate_h = 0.0;
            double loss_slots = 0.0;
            // LEFT & RIGHT (vertical edges, horizontal pin layers, vertical access layer)
            for (const bool increasing : {true, false}) {
              for (const auto* layer : horizontal) {
                int64_t stride = 0;
                int64_t guard = 0;
                const int64_t cap =
                    ioEdgeLayerCapacity(*layer, *vertical.front(), increasing, core_ly, core_uy, 0, die_w, 0, die_h, &stride, &guard);
                if (cap < 0) {
                  return -1;
                }
                total_slots += cap;
                if (stride > 0) {
                  rate_h += 1.0 / static_cast<double>(stride);
                  const int64_t loss_dbu = std::max<int64_t>(0, guard - core_ly) + std::max<int64_t>(0, guard - (die_h - core_uy))
                                           + layer->get_min_width() + stride;
                  loss_slots += static_cast<double>(loss_dbu) / static_cast<double>(stride);
                }
              }
            }
            // BOTTOM & TOP (horizontal edges, vertical pin layers, horizontal access layer)
            for (const bool increasing : {true, false}) {
              for (const auto* layer : vertical) {
                int64_t stride = 0;
                int64_t guard = 0;
                const int64_t cap =
                    ioEdgeLayerCapacity(*layer, *horizontal.front(), increasing, core_lx, core_ux, 0, die_h, 0, die_w, &stride, &guard);
                if (cap < 0) {
                  return -1;
                }
                total_slots += cap;
                if (stride > 0) {
                  rate_w += 1.0 / static_cast<double>(stride);
                  const int64_t loss_dbu = std::max<int64_t>(0, guard - core_lx) + std::max<int64_t>(0, guard - (die_w - core_ux))
                                           + layer->get_min_width() + stride;
                  loss_slots += static_cast<double>(loss_dbu) / static_cast<double>(stride);
                }
              }
            }
            if (out_rate_w != nullptr) {
              *out_rate_w = rate_w;
            }
            if (out_rate_h != nullptr) {
              *out_rate_h = rate_h;
            }
            if (out_loss_slots != nullptr) {
              *out_loss_slots = loss_slots;
            }
            return total_slots;
          };

          double rate_w = 0.0;
          double rate_h = 0.0;
          double loss_slots = 0.0;
          const int64_t init_slots = compute_io_slots(core_width, core_height, &rate_w, &rate_h, &loss_slots);
          if (init_slots < signal_io_count) {
            const int64_t base_w = core_width;
            const int64_t base_h = core_height;
            // Fallback analytical rate if the initial die was too tiny to fit minimum pin depth.
            if (rate_w <= 0.0 || rate_h <= 0.0) {
              rate_w = 0.0;
              rate_h = 0.0;
              loss_slots = 0.0;
              for (const auto* layer : horizontal) {
                const int64_t pitch = ioTrackPitch(*layer);
                const int64_t stride = (int64_t{layer->get_min_width()} + std::max(0, layer->get_spacing()) + pitch - 1) / pitch * pitch;
                if (stride > 0) {
                  rate_h += 2.0 / static_cast<double>(stride);
                  loss_slots += 4.0;
                }
              }
              for (const auto* layer : vertical) {
                const int64_t pitch = ioTrackPitch(*layer);
                const int64_t stride = (int64_t{layer->get_min_width()} + std::max(0, layer->get_spacing()) + pitch - 1) / pitch * pitch;
                if (stride > 0) {
                  rate_w += 2.0 / static_cast<double>(stride);
                  loss_slots += 4.0;
                }
              }
            }

            const double rate_per_scale = static_cast<double>(base_w) * rate_w + static_cast<double>(base_h) * rate_h;
            double scale = 1.0;
            if (rate_per_scale > 0.0) {
              scale = std::max(scale, (static_cast<double>(signal_io_count) + loss_slots) / rate_per_scale);
            } else if (init_slots > 0) {
              scale = std::max(scale, static_cast<double>(signal_io_count) / static_cast<double>(init_slots));
            }
            const int64_t max_access_pitch = std::max<int64_t>(ioTrackPitch(*horizontal.front()), ioTrackPitch(*vertical.front()));
            int64_t cand_w = std::max<int64_t>(base_w, alignUpChecked(checkedDBU(std::ceil(static_cast<double>(base_w) * scale)), site_w));
            int64_t cand_h = std::max<int64_t>(base_h, alignUpChecked(checkedDBU(std::ceil(static_cast<double>(base_h) * scale)), site_h));
            int64_t final_slots = init_slots;
            for (int iter = 0; iter < 16; ++iter) {
              double iter_rate_w = 0.0;
              double iter_rate_h = 0.0;
              const int64_t slots = compute_io_slots(cand_w, cand_h, &iter_rate_w, &iter_rate_h);
              if (slots >= signal_io_count) {
                final_slots = slots;
                break;
              }
              if (slots < 0) {
                const int64_t bump = std::max<int64_t>(max_access_pitch * 4, std::max(site_w, site_h));
                cand_w = alignUpChecked(cand_w + bump, site_w);
                cand_h = alignUpChecked(cand_h + bump, site_h);
                continue;
              }
              final_slots = slots;
              const int64_t deficit = signal_io_count - slots;
              const double iter_rate = static_cast<double>(base_w) * iter_rate_w + static_cast<double>(base_h) * iter_rate_h;
              const double delta_s = iter_rate > 0.0 ? (static_cast<double>(deficit) / iter_rate) : 0.05;
              const int64_t step_w
                  = std::max<int64_t>(site_w, alignUpChecked(checkedDBU(std::ceil(static_cast<double>(base_w) * delta_s)), site_w));
              const int64_t step_h
                  = std::max<int64_t>(site_h, alignUpChecked(checkedDBU(std::ceil(static_cast<double>(base_h) * delta_s)), site_h));
              cand_w = alignUpChecked(cand_w + step_w, site_w);
              cand_h = alignUpChecked(cand_h + step_h, site_h);
            }
            if (final_slots >= signal_io_count) {
              FPLOG.info(Loc::current(), "Expanded die_util core for ", signal_io_count, " signal IO pin(s) (", init_slots, " -> ",
                         final_slots, " legal slots): ", static_cast<double>(base_w) / dbu, "x", static_cast<double>(base_h) / dbu,
                         " um -> ", static_cast<double>(cand_w) / dbu, "x", static_cast<double>(cand_h) / dbu, " um.");
              core_width = cand_w;
              core_height = cand_h;
            }
          }
        }
      }
    }
    if (left + core_width + right > INT32_MAX || bottom + core_height + top > INT32_MAX) {
      FPLOG.error(Loc::current(), "Die size including margins exceeds the supported DBU range.");
    }
    ux = left + core_width;
    uy = bottom + core_height;
    width = ux + right;
    height = uy + top;
  } else {
    width = to_dbu(config.die_width_micron);
    height = to_dbu(config.die_height_micron);
    ux = to_dbu(config.die_width_micron - config.die_margin_right_micron);
    uy = to_dbu(config.die_height_micron - config.die_margin_top_micron);
  }
  buildCore(left, bottom, ux, uy);
  database.get_die().set_rect(0, 0, width, height);
  database.set_die_updated(true);
}

void DieBuilder::buildCore(int32_t requested_lx, int32_t requested_ly, int32_t requested_ux, int32_t requested_uy)
{
  Database& database = FPDM.getDatabase();
  const auto& site_name = FPDM.getConfig().die_site_name;
  const auto& site = database.get_site_map().at(site_name);
  const int32_t grid = std::max(1, database.get_manufacture_grid());
  const int32_t core_lx_int = alignUpChecked(requested_lx, grid);
  const int32_t core_ly_int = alignUpChecked(requested_ly, grid);
  const int32_t site_width = site.get_width();
  const int32_t site_height = site.get_height();
  const int32_t core_width = FPUTIL.alignDown(std::max(0, requested_ux - core_lx_int), site_width);
  const int32_t core_height = FPUTIL.alignDown(std::max(0, requested_uy - core_ly_int), site_height);
  if (core_width < site_width || core_height < site_height) {
    FPLOG.errorWithCode(Logger::kInfeasible, Loc::current(), "Die size leaves less than one site after alignment!");
  }
  if (core_height > site_height && site_height % grid != 0) {
    FPLOG.error(Loc::current(), "Site height would put row origins off the manufacturing grid.");
  }

  Core& core = database.get_core();
  core.set_rect(core_lx_int, core_ly_int, core_lx_int + core_width, core_ly_int + core_height);
  core.set_core_site_name(site_name);
  core.set_io_site_name(site_name);
  core.set_corner_site_name(site_name);
  database.set_core_updated(true);
  buildRowList();
}

void DieBuilder::buildRowList()
{
  Database& database = FPDM.getDatabase();
  Core& core = database.get_core();
  Site& core_site = database.get_site_map()[core.get_core_site_name()];
  std::vector<Row>& new_row_list = database.get_new_row_list();
  std::vector<Row>& row_list = database.get_row_list();

  new_row_list.clear();
  row_list.clear();

  int32_t site_height = core_site.get_height();
  int32_t row_num = std::abs(core.get_height()) / site_height;
  for (int32_t row_idx = 0; row_idx < row_num; row_idx++) {
    int32_t y_coord = core.get_ll_y() + row_idx * site_height;
    Row row;
    row.set_name("ROW_" + std::to_string(row_idx));
    row.set_site_name(core.get_core_site_name());
    row.set_site_origin_x(core.get_ll_x());
    row.set_y(y_coord);
    row.set_orient(row_idx % 2 == 0 ? PlacementOrientation::kFS : PlacementOrientation::kN);
    row.set_rect(core.get_ll_x(), y_coord, core.get_ur_x(), y_coord + site_height);
    new_row_list.push_back(row);
    row_list.push_back(row);
  }
}

void DieBuilder::buildTrackList()
{
  Database& database = FPDM.getDatabase();
  database.get_new_track_list().clear();
  for (RoutingLayer& routing_layer : database.get_routing_layer_list()) {
    int32_t x_pitch = routing_layer.get_pitch_x() > 0 ? routing_layer.get_pitch_x() : routing_layer.get_prefer_track_pitch();
    int32_t y_pitch = routing_layer.get_pitch_y() > 0 ? routing_layer.get_pitch_y() : routing_layer.get_prefer_track_pitch();
    if (x_pitch <= 0 || y_pitch <= 0) {
      continue;
    }

    int32_t fallback_offset = std::max(routing_layer.get_prefer_track_offset(), 0);
    int32_t x_offset = routing_layer.get_offset_x() >= 0 ? routing_layer.get_offset_x() : fallback_offset;
    int32_t y_offset = routing_layer.get_offset_y() >= 0 ? routing_layer.get_offset_y() : fallback_offset;
    buildTrack(routing_layer.get_name(), x_offset, x_pitch, y_offset, y_pitch);
  }
}

void DieBuilder::buildTrack(std::string layer_name, int32_t x_offset, int32_t x_pitch, int32_t y_offset, int32_t y_pitch)
{
  Track track;
  track.set_layer_name(layer_name);
  track.set_x_offset(x_offset);
  track.set_x_pitch(x_pitch);
  track.set_y_offset(y_offset);
  track.set_y_pitch(y_pitch);
  FPDM.getDatabase().get_new_track_list().push_back(track);
  FPDM.getDatabase().set_track_updated(true);
}

// private

DieBuilder* DieBuilder::_db_instance = nullptr;

}  // namespace ifp
