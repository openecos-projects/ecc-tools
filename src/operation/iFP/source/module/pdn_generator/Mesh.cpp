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

#include <numeric>

#include "DataManager.hpp"
#include "FPInterface.hpp"
#include "Logger.hpp"
#include "Monitor.hpp"
#include "PDNGenerator.hpp"
#include "PGGeometry.hpp"
#include "Utility.hpp"

namespace ifp {

void PDNGenerator::buildRail(PGModel& pg_model)
{
  Monitor monitor;
  FPLOG.info(Loc::current(), "Starting...");

  Database& database = FPDM.getDatabase();
  const auto& pg_rail_list = FPDM.getConfig().pg_rail_list;
  for (size_t rail_spec_idx = 0; rail_spec_idx < pg_rail_list.size(); ++rail_spec_idx) {
    const PGRail& pg_rail = pg_rail_list[rail_spec_idx];
    RoutingLayer* routing_layer = findRoutingLayer(pg_rail.get_layer_name());
    if (routing_layer == nullptr || routing_layer->get_prefer_direction() != Direction::kHorizontal) {
      continue;
    }

    int32_t width = FPUTIL.transMicronToDBU(pg_rail.get_width_micron(), database.get_micron_dbu());
    if (width <= 0) {
      continue;
    }
    // Via enclosures are sized per axis at each connection, not by widening the entire rail.
    width = FPUTIL.alignUp(width, std::max(1, database.get_manufacture_grid()));

    using Edge = std::pair<std::string, int32_t>;
    std::map<Edge, PGIntervals> covered_by_edge, rows_by_edge;
    for (const PGSegment& segment : database.get_pg_segment_list()) {
      if (segment.get_type() == PGSegmentType::kFollowPin && segment.is_horizontal() && segment.get_layer_name() == routing_layer->get_name()) {
        covered_by_edge[{segment.get_net_name(), segment.get_start_y()}].emplace_back(segment.get_ll_x(), segment.get_ur_x());
      }
    }
    for (const Row& row : database.get_row_list()) {
      rows_by_edge[{rowRailNet(pg_model, row, false), row.get_y()}].emplace_back(row.get_ll_x(), row.get_ur_x());
      rows_by_edge[{rowRailNet(pg_model, row, true), row.get_ur_y()}].emplace_back(row.get_ll_x(), row.get_ur_x());
    }
    for (auto& [edge, rows] : rows_by_edge) {
      const auto& [net, y] = edge;
      auto& covered = covered_by_edge[edge];
      mergePGIntervals(rows);
      mergePGIntervals(covered);
      if (rows.empty()) {
        continue;
      }
      const int32_t edge_min_x = rows.front().first;
      const int32_t edge_max_x = rows.back().second;
      for (const auto& [low, high] : rows) {
        int32_t x = low;
        for (auto it = firstOverlappingInterval(covered, low); it != covered.end() && it->first < high; ++it) {
          if (x < it->first) {
            const size_t before = database.get_pg_segment_list().size();
            addLineSegment(net, routing_layer->get_name(), PGSegmentType::kFollowPin, width, x, y, it->first, y, false,
                           static_cast<int32_t>(rail_spec_idx));
            for (size_t k = before; k < database.get_pg_segment_list().size(); ++k) {
              auto& seg = database.get_pg_segment_list()[k];
              seg.mark_core_low_end(seg.has_core_low_end() && seg.get_ll_x() == edge_min_x);
              seg.mark_core_high_end(seg.has_core_high_end() && seg.get_ur_x() == edge_max_x);
            }
          }
          x = std::max(x, it->second);
        }
        if (x < high) {
          const size_t before = database.get_pg_segment_list().size();
          addLineSegment(net, routing_layer->get_name(), PGSegmentType::kFollowPin, width, x, y, high, y, false, static_cast<int32_t>(rail_spec_idx));
          for (size_t k = before; k < database.get_pg_segment_list().size(); ++k) {
            auto& seg = database.get_pg_segment_list()[k];
            seg.mark_core_low_end(seg.has_core_low_end() && seg.get_ll_x() == edge_min_x);
            seg.mark_core_high_end(seg.has_core_high_end() && seg.get_ur_x() == edge_max_x);
          }
        }
      }
    }
  }
  mergeRailSegmentList();

  FPLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

void PDNGenerator::mergeRailSegmentList()
{
  Database& database = FPDM.getDatabase();
  auto& segments = database.get_pg_segment_list();
  if (segments.empty()) {
    return;
  }

  using RailKey = std::tuple<std::string, std::string, int32_t, int32_t, int32_t>;
  struct RailGroup
  {
    PGSegment prototype;
    std::vector<std::pair<int32_t, int32_t>> intervals;
    std::set<int32_t> core_low_coords;
    std::set<int32_t> core_high_coords;
  };
  std::map<RailKey, RailGroup> groups;
  std::vector<PGSegment> merged_pg_segment_list;
  merged_pg_segment_list.reserve(segments.size());
  for (const PGSegment& segment : segments) {
    if (segment.get_type() != PGSegmentType::kFollowPin || !segment.is_horizontal()) {
      merged_pg_segment_list.push_back(segment);
      continue;
    }
    const RailKey key{segment.get_net_name(), segment.get_layer_name(), segment.get_width(), segment.get_start_y(), segment.get_spec_idx()};
    auto [iter, inserted] = groups.try_emplace(key);
    if (inserted) {
      iter->second.prototype = segment;
      iter->second.prototype.mark_core_low_end(false);
      iter->second.prototype.mark_core_high_end(false);
    }
    const int32_t lo = std::min(segment.get_start_x(), segment.get_end_x());
    const int32_t hi = std::max(segment.get_start_x(), segment.get_end_x());
    iter->second.intervals.emplace_back(lo, hi);
    if (segment.has_core_low_end()) {
      iter->second.core_low_coords.insert(lo);
    }
    if (segment.has_core_high_end()) {
      iter->second.core_high_coords.insert(hi);
    }
  }

  for (auto& [key, group] : groups) {
    mergePGIntervals(group.intervals);
    for (const auto& [low, high] : group.intervals) {
      PGSegment merged = group.prototype;
      merged.set_start_coord(low, group.prototype.get_start_y());
      merged.set_end_coord(high, group.prototype.get_start_y());
      merged.mark_core_low_end(group.core_low_coords.contains(low));
      merged.mark_core_high_end(group.core_high_coords.contains(high));
      merged_pg_segment_list.push_back(merged);
    }
  }
  segments = std::move(merged_pg_segment_list);
}

void PDNGenerator::buildStripe(PGModel& pg_model)
{
  Monitor monitor;
  FPLOG.info(Loc::current(), "Starting...");

  auto& database = FPDM.getDatabase();
  const size_t first_stripe = database.get_pg_segment_list().size();
  const int32_t grid = std::max(1, database.get_manufacture_grid());
  const Core& core = database.get_core();
  const auto& pg_stripe_list = FPDM.getConfig().pg_stripe_list;
  for (size_t stripe_spec_idx = 0; stripe_spec_idx < pg_stripe_list.size(); ++stripe_spec_idx) {
    const PGStripe& pg_stripe = pg_stripe_list[stripe_spec_idx];
    RoutingLayer* layer = findRoutingLayer(pg_stripe.get_layer_name());
    if (layer == nullptr) {
      continue;
    }

    int32_t width = FPUTIL.transMicronToDBU(pg_stripe.get_width_micron(), database.get_micron_dbu());
    const int32_t pitch = FPUTIL.transMicronToDBU(pg_stripe.get_pitch_micron(), database.get_micron_dbu());
    const int32_t offset = FPUTIL.transMicronToDBU(pg_stripe.get_offset_micron(), database.get_micron_dbu());
    if (width <= 0 || pitch <= 0) {
      continue;
    }
    if (grid > 1) {
      width = FPUTIL.alignUp(width, 2 * grid);
    }

    const bool horizontal = layer->get_prefer_direction() == Direction::kHorizontal;
    const int32_t low = horizontal ? core.get_ll_y() : core.get_ll_x();
    const int32_t high = horizontal ? core.get_ur_y() : core.get_ur_x();
    const int32_t span = horizontal ? core.get_width() : core.get_height();
    const int32_t separation = width + std::max(layer->get_spacing(), FPI.getRoutingLayerSpacing(layer->get_name(), width, span));
    const int32_t track_pitch = layer->get_prefer_track_pitch();
    int32_t step = grid;
    int32_t origin = 0;
    if (track_pitch > 0 && width <= track_pitch) {
      step = std::lcm(grid, track_pitch);
      const int32_t offset = layer->get_prefer_track_offset();
      origin = offset - FPUTIL.alignDown(offset, track_pitch);
      while (origin % grid != 0 && origin < step) {
        origin += track_pitch;
      }
      if (origin >= step) {
        FPLOG.error(Loc::current(), "Preferred stripe tracks cannot align to the manufacturing grid on ", layer->get_name(), ".");
      }
    }
    auto snap = [&](int32_t coord) { return origin + FPUTIL.alignDown(coord - origin, step); };
    auto add_stripe = [&](const std::string& net, int32_t coord) {
      if (coord - width / 2 < low || coord + width / 2 > high) {
        return;
      }
      if (horizontal) {
        addLineSegment(net, layer->get_name(), PGSegmentType::kStripe, width, core.get_ll_x(), coord, core.get_ur_x(), coord, true,
                       static_cast<int32_t>(stripe_spec_idx));
      } else {
        addLineSegment(net, layer->get_name(), PGSegmentType::kStripe, width, coord, core.get_ll_y(), coord, core.get_ur_y(), true,
                       static_cast<int32_t>(stripe_spec_idx));
      }
    };

    const int32_t start = low + offset + width / 2;
    for (int32_t coord = start; coord - width / 2 <= high; coord += pitch) {
      const int32_t power = snap(coord);
      const int32_t ground = snap(coord + pitch / 2);
      if (ground - power < separation || snap(coord + pitch) - ground < separation) {
        FPLOG.error(Loc::current(), "PDN stripe pitch does not fit VDD/VSS width and spacing on ", layer->get_name(), " at ", coord,
                    " DBU. Required center separation is ", separation, " DBU.");
      }
      add_stripe(pg_model.get_default_power_net_name(), power);
      add_stripe(pg_model.get_default_ground_net_name(), ground);
    }
  }

  reserveRailChannels(first_stripe);
  FPLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

void PDNGenerator::reserveRailChannels(size_t first_stripe)
{
  auto& database = FPDM.getDatabase();
  auto& segments = database.get_pg_segment_list();
  const auto layer_name = getRepairStripeLayerName();
  const auto* layer = findRoutingLayer(layer_name);
  if (!layer || layer->get_prefer_direction() != Direction::kVertical || first_stripe == segments.size()) {
    return;
  }
  const int32_t width = getRepairStripeWidth(layer_name);
  const int32_t spacing = std::max(0, layer->get_spacing());
  const int32_t separation = 2 * (width / 2) + spacing;
  const int32_t grid = std::max(1, database.get_manufacture_grid());
  const int32_t step = width <= layer->get_prefer_track_pitch() ? layer->get_prefer_track_pitch() : grid;
  const auto& core = database.get_core();
  for (size_t index = first_stripe; index < segments.size(); ++index) {
    auto& trunk = segments[index];
    if (trunk.get_layer_name() != layer_name || !trunk.is_vertical() || trunk.get_width() != width) {
      continue;
    }
    const int32_t original = trunk.get_start_x();
    const int32_t origin = width <= layer->get_prefer_track_pitch() ? original : 0;
    std::set<std::pair<int32_t, int32_t>> corridors, shifts;
    for (size_t rail_index = 0; rail_index < first_stripe; ++rail_index) {
      const auto& rail = segments[rail_index];
      if (rail.get_type() != PGSegmentType::kFollowPin || !rail.is_horizontal() || rail.get_net_name() == trunk.get_net_name()
          || rail.get_ll_y() >= trunk.get_ur_y() || trunk.get_ll_y() >= rail.get_ur_y() || !isLayerPairConfigured(rail.get_layer_name(), layer_name)) {
        continue;
      }
      const int32_t low = FPUTIL.alignUp(rail.get_ll_x() + width / 2, grid);
      const int32_t high = FPUTIL.alignDown(rail.get_ur_x() - width / 2, grid);
      if (high - low < separation || high - low >= 2 * separation || low > original + separation || high < original - separation) {
        continue;
      }
      // Only reserve a second lane for rails without their own crossing.
      if (std::any_of(segments.begin(), segments.end(), [&](const PGSegment& other) {
            if (other.get_type() != PGSegmentType::kStripe || other.get_layer_name() != layer_name || other.get_net_name() != rail.get_net_name()
                || !other.is_vertical()) {
              return false;
            }
            const auto landing = getOverlapRect(wireRect(rail), wireRect(other));
            return viaFits(rail.get_layer_name(), layer_name, landing.get_width(), landing.get_height());
          })) {
        continue;
      }
      corridors.emplace(low, high);
      if (low <= original && original <= high && original - low < separation && high - original < separation) {
        for (int32_t center : {origin + FPUTIL.alignDown(high - separation - origin, step), origin + FPUTIL.alignUp(low + separation - origin, step)}) {
          if (low <= center && center <= high && center % grid == 0 && core.get_ll_x() <= center - width / 2 && center + width / 2 <= core.get_ur_x()) {
            shifts.emplace(std::abs(center - original), center);
          }
        }
      }
    }
    // Try the smallest move that leaves a lane in every corridor crossed by this trunk.
    for (const auto& [distance, center] : shifts) {
      if (std::any_of(corridors.begin(), corridors.end(),
                      [&](auto limits) { return center - limits.first < separation && limits.second - center < separation; })
          || !isRepairSegmentLegal(trunk.get_net_name(), layer_name, width, center, trunk.get_ll_y(), trunk.get_ur_y())) {
        continue;
      }
      const PlanarRect swept(std::min(original, center) - width / 2, trunk.get_ll_y(), std::max(original, center) + width / 2, trunk.get_ur_y());
      const auto keeps_contact = [&](const PGSegment& other) {
        if (other.get_type() == PGSegmentType::kVia) {
          const int32_t half_x = other.get_via_width() / 2, half_y = other.get_via_height() / 2;
          const PlanarRect pad(other.get_start_x() - half_x, other.get_start_y() - half_y, other.get_start_x() + half_x, other.get_start_y() + half_y);
          return !isRepairRectConflict(swept, pad, spacing);
        }
        if (&other == &trunk || other.get_net_name() != trunk.get_net_name() || !other.is_line()
            || (other.get_layer_name() != layer_name && !isLayerPairConfigured(other.get_layer_name(), layer_name)) || other.get_ur_y() < trunk.get_ll_y()
            || trunk.get_ur_y() < other.get_ll_y()) {
          return true;
        }
        auto overlap = [&](int32_t coord) { return std::min(coord + width / 2, other.get_ur_x()) - std::max(coord - width / 2, other.get_ll_x()); };
        return overlap(original) < 0 || overlap(center) >= overlap(original);
      };
      if (std::all_of(segments.begin(), segments.end(), keeps_contact)) {
        trunk.set_start_x(center);
        trunk.set_end_x(center);
        FPLOG.info(Loc::current(), "Reserved rail access on ", layer_name, ": moved generated ", trunk.get_net_name(), " stripe from x=", original, " to ",
                   center, " DBU.");
        break;
      }
    }
  }
}

void PDNGenerator::addUncoveredEdgeStripes(PGModel& pg_model)
{
  Monitor monitor;
  FPLOG.info(Loc::current(), "Starting...");

  Database& database = FPDM.getDatabase();
  const Config& config = FPDM.getConfig();
  std::vector<PGSegment>& segments = database.get_pg_segment_list();
  const Core& core = database.get_core();
  const int32_t grid = std::max(1, database.get_manufacture_grid());
  const int32_t dbu = std::max(1, database.get_micron_dbu());

  std::vector<std::string> net_names;
  for (const std::string* net_name : {&pg_model.get_default_power_net_name(), &pg_model.get_default_ground_net_name()}) {
    if (!net_name->empty() && std::find(net_names.begin(), net_names.end(), *net_name) == net_names.end()) {
      net_names.push_back(*net_name);
    }
  }
  if (net_names.empty()) {
    FPLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
    return;
  }

  PGModel mesh;
  initPowerLayerPair(mesh);
  const auto& supply_layer = mesh.get_power_layer_pair().get_second_layer_name();
  SupplyStripes supplies;
  for (const auto& stripe : segments) {
    if (stripe.get_type() == PGSegmentType::kStripe && stripe.get_layer_name() == supply_layer) {
      supplies[stripe.get_net_name()].push_back(wireRect(stripe));
    }
  }
  std::map<size_t, bool> fed_stripes;
  auto has_feed = [&](const PGSegment& stripe) {
    if (!isLayerPairConfigured(stripe.get_layer_name(), supply_layer)) {
      return true;
    }
    auto [entry, inserted] = fed_stripes.try_emplace(&stripe - segments.data(), false);
    if (inserted) {
      const auto& targets = supplies[stripe.get_net_name()];
      entry->second = std::any_of(targets.begin(), targets.end(), [&](const PlanarRect& target) {
        const auto overlap = getOverlapRect(wireRect(stripe), target);
        return viaFits(stripe.get_layer_name(), supply_layer, overlap.get_width(), overlap.get_height());
      });
    }
    return entry->second;
  };
  int32_t added = 0;
  for (size_t stripe_spec_idx = 0; stripe_spec_idx < config.pg_stripe_list.size(); ++stripe_spec_idx) {
    const PGStripe& pg_stripe = config.pg_stripe_list[stripe_spec_idx];
    RoutingLayer* routing_layer = findRoutingLayer(pg_stripe.get_layer_name());
    if (routing_layer == nullptr || routing_layer->get_prefer_direction() != Direction::kVertical) {
      continue;
    }
    const std::string& layer_name = routing_layer->get_name();
    const int32_t width = FPUTIL.transMicronToDBU(pg_stripe.get_width_micron(), dbu);
    const int32_t pitch = FPUTIL.transMicronToDBU(pg_stripe.get_pitch_micron(), dbu);
    if (width <= 0 || pitch <= 0) {
      continue;
    }
    const int32_t band = std::max(1, pitch / 2);
    const int32_t spacing = std::max(0, routing_layer->get_spacing());
    const int32_t min_width = std::max(1, routing_layer->get_min_width());

    std::set<std::string> reachable_layers{layer_name};
    int32_t via_span = 0;
    for (const PGLayerPair& layer_pair : config.pg_layer_pair_list) {
      std::string other_layer_name;
      if (layer_pair.get_first_layer_name() == layer_name) {
        other_layer_name = layer_pair.get_second_layer_name();
      } else if (layer_pair.get_second_layer_name() == layer_name) {
        other_layer_name = layer_pair.get_first_layer_name();
      } else {
        continue;
      }
      reachable_layers.insert(other_layer_name);
      via_span = std::max(via_span, FPI.getPGViaMinSpan(layer_name, other_layer_name));
    }
    const int32_t required_width = std::max(min_width, via_span);

    for (const bool left_edge : {true, false}) {
      const int32_t band_low = left_edge ? core.get_ll_x() : core.get_ur_x() - band;
      const int32_t band_high = left_edge ? core.get_ll_x() + band : core.get_ur_x();
      for (const std::string& net_name : net_names) {
        std::vector<const PGSegment*> uncovered_rails;
        for (const PGSegment& rail : segments) {
          if (rail.get_type() != PGSegmentType::kFollowPin || rail.get_net_name() != net_name || !reachable_layers.contains(rail.get_layer_name())) {
            continue;
          }
          if (rail.get_ur_x() <= band_low || rail.get_ll_x() >= band_high) {
            continue;
          }
          bool covered = false;
          for (const PGSegment& stripe : segments) {
            if (stripe.get_type() != PGSegmentType::kStripe || stripe.get_net_name() != net_name || !stripe.is_vertical()
                || !isLayerPairConfigured(rail.get_layer_name(), stripe.get_layer_name())) {
              continue;
            }
            const PlanarRect overlap = getOverlapRect(segmentRect(rail), segmentRect(stripe));
            if (viaFits(rail.get_layer_name(), stripe.get_layer_name(), overlap.get_width(), overlap.get_height()) && has_feed(stripe)) {
              covered = true;
              break;
            }
          }
          if (!covered) {
            uncovered_rails.push_back(&rail);
          }
        }
        if (uncovered_rails.empty()) {
          continue;
        }

        int32_t nearest_other_edge = left_edge ? INT32_MAX : INT32_MIN;
        for (const PGSegment& other : segments) {
          if (other.get_layer_name() != layer_name || !other.is_vertical() || other.get_net_name() == net_name) {
            continue;
          }
          nearest_other_edge = left_edge ? std::min(nearest_other_edge, other.get_ll_x()) : std::max(nearest_other_edge, other.get_ur_x());
        }
        int32_t available = width;
        if (left_edge && nearest_other_edge != INT32_MAX) {
          available = nearest_other_edge - core.get_ll_x() - spacing;
        } else if (!left_edge && nearest_other_edge != INT32_MIN) {
          available = core.get_ur_x() - nearest_other_edge - spacing;
        }
        int32_t candidate_width = std::min(std::max(width, required_width), available);
        candidate_width = FPUTIL.alignDown(candidate_width, grid > 1 ? 2 * grid : grid);
        if (candidate_width < required_width) {
          FPLOG.warn(Loc::current(), "Cannot add uncovered ", net_name, " edge stripe on ", layer_name, " at ", (left_edge ? "left" : "right"),
                     " core edge: available width ", available, " < required ", required_width, " DBU.");
          continue;
        }

        const int32_t x
            = left_edge ? FPUTIL.alignUp(core.get_ll_x() + candidate_width / 2, grid) : FPUTIL.alignDown(core.get_ur_x() - candidate_width / 2, grid);
        const PlanarRect candidate(x - candidate_width / 2, core.get_ll_y(), x + candidate_width / 2, core.get_ur_y());
        if (std::none_of(uncovered_rails.begin(), uncovered_rails.end(), [&](const PGSegment* rail) {
              const auto landing = getOverlapRect(wireRect(*rail), candidate);
              return viaFits(rail->get_layer_name(), layer_name, landing.get_width(), landing.get_height())
                     && getMacroBlockageIntervalList(layer_name, candidate_width, x, landing.get_ll_y(), x, landing.get_ur_y()).empty();
            })) {
          continue;
        }
        bool clear = true;
        for (const PGSegment& other : segments) {
          if (other.get_layer_name() != layer_name || !other.is_line() || other.get_net_name() == net_name) {
            continue;
          }
          const PlanarRect other_rect = wireRect(other);
          if (candidate.get_ll_x() - spacing < other_rect.get_ur_x() && other_rect.get_ll_x() < candidate.get_ur_x() + spacing
              && candidate.get_ll_y() < other_rect.get_ur_y() && other_rect.get_ll_y() < candidate.get_ur_y()) {
            clear = false;
            break;
          }
        }
        if (!clear) {
          FPLOG.warn(Loc::current(), "Cannot add uncovered ", net_name, " edge stripe on ", layer_name, " at ", (left_edge ? "left" : "right"),
                     " core edge: no legal spacing against existing stripes.");
          continue;
        }

        const size_t before = segments.size();
        addLineSegment(net_name, layer_name, PGSegmentType::kStripe, candidate_width, x, core.get_ll_y(), x, core.get_ur_y(), false,
                       static_cast<int32_t>(stripe_spec_idx));
        if (segments.size() == before) {
          FPLOG.warn(Loc::current(), "Uncovered ", net_name, " edge stripe on ", layer_name, " at ", (left_edge ? "left" : "right"),
                     " core edge was fully blocked by placements.");
          continue;
        }
        ++added;
        FPLOG.info(Loc::current(), "Added uncovered ", net_name, " edge stripe on ", layer_name, " at ", (left_edge ? "left" : "right"), " core edge: x=", x,
                   " width=", candidate_width, " DBU.");
      }
    }
  }

  FPLOG.info(Loc::current(), "Added ", added, " uncovered core-edge stripe(s).");
  FPLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

void PDNGenerator::addLineSegment(std::string net_name, std::string layer_name, PGSegmentType segment_type, int32_t width, int32_t start_x, int32_t start_y,
                                  int32_t end_x, int32_t end_y, bool mark_macro_cut_candidates, int32_t spec_idx)
{
  if (width <= 0 || (start_x == end_x && start_y == end_y)) {
    return;
  }

  const bool allow_perimeter_channel = segment_type == PGSegmentType::kStripe;
  std::vector<std::pair<int32_t, int32_t>> blockage_interval_list
      = getMacroBlockageIntervalList(layer_name, width, start_x, start_y, end_x, end_y, allow_perimeter_channel);
  if (blockage_interval_list.empty()) {
    addUnblockedLineSegment(net_name, layer_name, segment_type, width, start_x, start_y, end_x, end_y, false, spec_idx, true, true);
    return;
  }

  const bool macro_cut_candidate = mark_macro_cut_candidates && segment_type == PGSegmentType::kStripe;
  bool horizontal = start_y == end_y;
  int32_t line_begin = horizontal ? std::min(start_x, end_x) : std::min(start_y, end_y);
  int32_t line_end = horizontal ? std::max(start_x, end_x) : std::max(start_y, end_y);
  int32_t current_coord = line_begin;
  for (std::pair<int32_t, int32_t>& blockage_interval : blockage_interval_list) {
    if (blockage_interval.second <= current_coord) {
      continue;
    }
    if (blockage_interval.first > current_coord) {
      const int32_t sx = horizontal ? current_coord : start_x;
      const int32_t sy = horizontal ? start_y : current_coord;
      const int32_t ex = horizontal ? blockage_interval.first : start_x;
      const int32_t ey = horizontal ? start_y : blockage_interval.first;
      addUnblockedLineSegment(net_name, layer_name, segment_type, width, sx, sy, ex, ey, macro_cut_candidate, spec_idx, current_coord == line_begin,
                              blockage_interval.first == line_end);
    }
    current_coord = std::max(current_coord, blockage_interval.second);
    if (current_coord >= line_end) {
      return;
    }
  }
  if (current_coord < line_end) {
    const int32_t sx = horizontal ? current_coord : start_x;
    const int32_t sy = horizontal ? start_y : current_coord;
    const int32_t ex = horizontal ? line_end : start_x;
    const int32_t ey = horizontal ? start_y : line_end;
    addUnblockedLineSegment(net_name, layer_name, segment_type, width, sx, sy, ex, ey, macro_cut_candidate, spec_idx, current_coord == line_begin, true);
  }
}

void PDNGenerator::addUnblockedLineSegment(std::string net_name, std::string layer_name, PGSegmentType segment_type, int32_t width, int32_t start_x,
                                           int32_t start_y, int32_t end_x, int32_t end_y, bool macro_cut_candidate, int32_t spec_idx, bool core_low_end,
                                           bool core_high_end)
{
  if (start_x == end_x && start_y == end_y) {
    return;
  }
  PGSegment pg_segment;
  pg_segment.set_net_name(net_name);
  pg_segment.set_layer_name(layer_name);
  pg_segment.set_type(segment_type);
  pg_segment.set_width(width);
  pg_segment.set_start_coord(start_x, start_y);
  pg_segment.set_end_coord(end_x, end_y);
  pg_segment.set_generated(true);
  pg_segment.set_spec_idx(spec_idx);
  pg_segment.mark_core_low_end(core_low_end);
  pg_segment.mark_core_high_end(core_high_end);
  if (macro_cut_candidate) {
    pg_segment.mark_macro_cut_stripe();
  }
  FPDM.getDatabase().get_pg_segment_list().push_back(pg_segment);
}

std::vector<std::pair<int32_t, int32_t>> PDNGenerator::getMacroBlockageIntervalList(std::string layer_name, int32_t width, int32_t start_x, int32_t start_y,
                                                                                    int32_t end_x, int32_t end_y, bool allow_perimeter_channel)
{
  RoutingLayer* routing_layer = findRoutingLayer(layer_name);
  std::vector<std::pair<int32_t, int32_t>> blockage_interval_list;
  bool horizontal = start_y == end_y;
  int32_t line_begin = horizontal ? std::min(start_x, end_x) : std::min(start_y, end_y);
  int32_t line_end = horizontal ? std::max(start_x, end_x) : std::max(start_y, end_y);
  const int32_t layer_spacing = FPI.getRoutingLayerSpacing(layer_name, width, line_end - line_begin);
  int32_t line_coord = horizontal ? start_y : start_x;
  int32_t half_width = width / 2;
  for (Instance* instance_ptr : _placed_macro_list) {
    Instance& instance = *instance_ptr;
    if (routing_layer != nullptr && routing_layer->get_order() > getMacroTopLayerOrder(instance)) {
      continue;
    }
    const PlanarRect pg_blockage_rect = getMacroPGBlockageRect(instance, layer_spacing, allow_perimeter_channel, layer_name);
    if (horizontal) {
      if (line_coord + half_width <= pg_blockage_rect.get_ll_y() || pg_blockage_rect.get_ur_y() <= line_coord - half_width) {
        continue;
      }
      int32_t start_coord = std::max(line_begin, pg_blockage_rect.get_ll_x());
      int32_t end_coord = std::min(line_end, pg_blockage_rect.get_ur_x());
      if (start_coord < end_coord) {
        blockage_interval_list.emplace_back(start_coord, end_coord);
      }
    } else {
      if (line_coord + half_width <= pg_blockage_rect.get_ll_x() || pg_blockage_rect.get_ur_x() <= line_coord - half_width) {
        continue;
      }
      int32_t start_coord = std::max(line_begin, pg_blockage_rect.get_ll_y());
      int32_t end_coord = std::min(line_end, pg_blockage_rect.get_ur_y());
      if (start_coord < end_coord) {
        blockage_interval_list.emplace_back(start_coord, end_coord);
      }
    }
  }
  std::sort(blockage_interval_list.begin(), blockage_interval_list.end(),
            [](const std::pair<int32_t, int32_t>& first, const std::pair<int32_t, int32_t>& second) { return first.first < second.first; });
  return blockage_interval_list;
}

PlanarRect PDNGenerator::getMacroPGBlockageRect(Instance& instance, int32_t layer_spacing, bool allow_perimeter_channel, const std::string& layer_name)
{
  Database& database = FPDM.getDatabase();
  const PlanarRect& body = instance.get_bounding_rect();
  PlanarRect obs_bounds = body;
  int32_t macro_obs_spacing = 0;
  if (!layer_name.empty()) {
    const auto master_it = database.get_cell_master_map().find(instance.get_master_name());
    if (master_it != database.get_cell_master_map().end()) {
      const CellMaster& master = master_it->second;
      bool protrudes = false;
      for (const auto& shape : master.get_obstruction_shapes()) {
        if (shape.get_layer_name() != layer_name) {
          continue;
        }
        macro_obs_spacing = std::max(macro_obs_spacing, shape.get_obs_spacing());
        if (shape.get_ll_x() < 0 || shape.get_ll_y() < 0 || shape.get_ur_x() > master.get_width() || shape.get_ur_y() > master.get_height()) {
          protrudes = true;
        }
      }
      if (protrudes) {
        for (const auto& placed : FPI.getPlacedShapes(instance, master.get_obstruction_shapes())) {
          if (placed.get_layer_name() != layer_name) {
            continue;
          }
          obs_bounds.set_rect(std::min(obs_bounds.get_ll_x(), placed.get_ll_x()), std::min(obs_bounds.get_ll_y(), placed.get_ll_y()),
                              std::max(obs_bounds.get_ur_x(), placed.get_ur_x()), std::max(obs_bounds.get_ur_y(), placed.get_ur_y()));
        }
      }
    } else {
      for (const auto& shape : instance.get_pin_shape_list()) {
        if (shape.get_layer_name() == layer_name) {
          macro_obs_spacing = std::max(macro_obs_spacing, shape.get_obs_spacing());
        }
      }
    }
  }

  PlanarRect rect = instance.get_placement_halo_rect();
  if (macro_obs_spacing > 0) {
    rect.set_rect(std::min(rect.get_ll_x(), obs_bounds.get_ll_x() - macro_obs_spacing),
                  std::min(rect.get_ll_y(), obs_bounds.get_ll_y() - macro_obs_spacing),
                  std::max(rect.get_ur_x(), obs_bounds.get_ur_x() + macro_obs_spacing),
                  std::max(rect.get_ur_y(), obs_bounds.get_ur_y() + macro_obs_spacing));
  }
  const Config& config = FPDM.getConfig();
  if (!allow_perimeter_channel || !config.pg_io_core_connect.enabled) {
    return rect;
  }

  const Core& core = database.get_core();
  auto valid_routing_halo = [](const Instance& inst) {
    const PlanarRect& b = inst.get_bounding_rect();
    const PlanarRect& r = inst.get_routing_halo_rect();
    if ((r.get_width() <= 0 && r.get_height() <= 0) || r.get_ll_x() > b.get_ll_x() || r.get_ur_x() < b.get_ur_x() || r.get_ll_y() > b.get_ll_y()
        || r.get_ur_y() < b.get_ur_y()) {
      return b;
    }
    return r;
  };
  PlanarRect routing_rect = valid_routing_halo(instance);
  const int32_t spacing = std::max({0, layer_spacing, macro_obs_spacing});
  routing_rect.set_rect(std::clamp(std::min(routing_rect.get_ll_x(), obs_bounds.get_ll_x() - spacing), rect.get_ll_x(), rect.get_ur_x()),
                        std::clamp(std::min(routing_rect.get_ll_y(), obs_bounds.get_ll_y() - spacing), rect.get_ll_y(), rect.get_ur_y()),
                        std::clamp(std::max(routing_rect.get_ur_x(), obs_bounds.get_ur_x() + spacing), rect.get_ll_x(), rect.get_ur_x()),
                        std::clamp(std::max(routing_rect.get_ur_y(), obs_bounds.get_ur_y() + spacing), rect.get_ll_y(), rect.get_ur_y()));

  const int32_t dbu = std::max(1, database.get_micron_dbu());
  const int32_t top_macro_order = getMacroTopLayerOrder(instance);
  int32_t perimeter_band = 20 * dbu;
  for (const PGStripe& pg_stripe : config.pg_stripe_list) {
    RoutingLayer* stripe_layer = findRoutingLayer(pg_stripe.get_layer_name());
    if (stripe_layer == nullptr || stripe_layer->get_order() > top_macro_order) {
      continue;
    }
    const int32_t offset = std::max(0, FPUTIL.transMicronToDBU(pg_stripe.get_offset_micron(), dbu));
    const int32_t pitch = FPUTIL.transMicronToDBU(pg_stripe.get_pitch_micron(), dbu);
    const int32_t width = FPUTIL.transMicronToDBU(pg_stripe.get_width_micron(), dbu);
    perimeter_band = std::max(perimeter_band, offset + pitch + width);
  }

  bool blocked_left = false, blocked_right = false, blocked_bottom = false, blocked_top = false;
  for (const Instance* other_ptr : _placed_macro_list) {
    if (other_ptr == &instance) {
      continue;
    }
    const PlanarRect other = valid_routing_halo(*other_ptr);
    if (other.get_ur_y() > routing_rect.get_ll_y() && routing_rect.get_ur_y() > other.get_ll_y()) {
      blocked_left |= other.get_ll_x() < routing_rect.get_ll_x();
      blocked_right |= other.get_ur_x() > routing_rect.get_ur_x();
    }
    if (other.get_ur_x() > routing_rect.get_ll_x() && routing_rect.get_ur_x() > other.get_ll_x()) {
      blocked_bottom |= other.get_ll_y() < routing_rect.get_ll_y();
      blocked_top |= other.get_ur_y() > routing_rect.get_ur_y();
    }
  }

  const int32_t ll_x = (!blocked_left && rect.get_ll_x() - core.get_ll_x() < perimeter_band) ? routing_rect.get_ll_x() : rect.get_ll_x();
  const int32_t ur_x = (!blocked_right && core.get_ur_x() - rect.get_ur_x() < perimeter_band) ? routing_rect.get_ur_x() : rect.get_ur_x();
  const int32_t ll_y = (!blocked_bottom && rect.get_ll_y() - core.get_ll_y() < perimeter_band) ? routing_rect.get_ll_y() : rect.get_ll_y();
  const int32_t ur_y = (!blocked_top && core.get_ur_y() - rect.get_ur_y() < perimeter_band) ? routing_rect.get_ur_y() : rect.get_ur_y();
  return PlanarRect(ll_x, ll_y, ur_x, ur_y);
}

int32_t PDNGenerator::getMacroTopLayerOrder(Instance& instance)
{
  auto iter = _macro_top_layer_order.find(&instance);
  if (iter != _macro_top_layer_order.end()) {
    return iter->second;
  }
  int32_t top_layer_order = -1;
  auto update_top = [&](const auto& shapes) {
    for (const auto& shape : shapes) {
      const auto* layer = findRoutingLayer(shape.get_layer_name());
      if (layer != nullptr) {
        top_layer_order = std::max(top_layer_order, layer->get_order());
      }
    }
  };
  update_top(instance.get_pin_shape_list());
  const auto& masters = FPDM.getDatabase().get_cell_master_map();
  const auto master = masters.find(instance.get_master_name());
  if (master != masters.end()) {
    update_top(master->second.get_pg_pin_shapes());
    update_top(master->second.get_obstruction_shapes());
  }
  _macro_top_layer_order[&instance] = top_layer_order;
  return top_layer_order;
}

struct PGAlignmentIndex
{
  using Edges = std::multimap<int32_t, const PGSegment*>;
  struct Axis
  {
    Edges low, high;
  };
  struct Net
  {
    Axis horizontal, vertical;
    Axis horizontal_stripes, vertical_stripes;
    PGIntervals x_projection;
    int32_t max_half_width = 0;
  };
  std::map<std::string, Net> nets;

  explicit PGAlignmentIndex(const std::vector<PGSegment>& segments)
  {
    for (const auto& segment : segments) {
      if ((!segment.is_horizontal() && !segment.is_vertical())
          || (segment.get_type() != PGSegmentType::kFollowPin && segment.get_type() != PGSegmentType::kStripe)) {
        continue;
      }
      auto& net = nets[segment.get_net_name()];
      const bool horizontal = segment.is_horizontal();
      const bool rail = segment.get_type() == PGSegmentType::kFollowPin;
      Axis& axis = rail ? (horizontal ? net.horizontal : net.vertical) : (horizontal ? net.horizontal_stripes : net.vertical_stripes);
      axis.low.emplace(horizontal ? segment.get_ll_y() : segment.get_ll_x(), &segment);
      axis.high.emplace(horizontal ? segment.get_ur_y() : segment.get_ur_x(), &segment);
      if (rail) {
        net.x_projection.emplace_back(segment.get_ll_x(), segment.get_ur_x());
        net.max_half_width = std::max(net.max_half_width, segment.get_width() / 2);
      }
    }
    for (auto& [name, net] : nets) {
      mergePGIntervals(net.x_projection);
    }
  }
};

void PDNGenerator::alignStripeSegmentList()
{
  Monitor monitor;
  FPLOG.info(Loc::current(), "Starting...");

  auto& segments = FPDM.getDatabase().get_pg_segment_list();
  const PGAlignmentIndex rails(segments);
  for (PGSegment& pg_segment : segments) {
    if (pg_segment.get_type() != PGSegmentType::kStripe) {
      continue;
    }
    alignStripeSegment(pg_segment, rails);
    extendStripeToRail(pg_segment, rails);
  }

  FPLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

void PDNGenerator::alignStripeSegment(PGSegment& stripe_segment, const PGAlignmentIndex& rails)
{
  RoutingLayer* routing_layer = findRoutingLayer(stripe_segment.get_layer_name());
  if (routing_layer == nullptr) {
    return;
  }

  bool vertical = stripe_segment.is_vertical();
  const int32_t min_length = std::max(routing_layer->get_min_width(), 1);
  const std::string repair_top_layer = vertical ? std::string() : getRepairTopLayerName(getRepairStripeLayerName());
  const int32_t stripe_length
      = std::abs(stripe_segment.get_end_x() - stripe_segment.get_start_x()) + std::abs(stripe_segment.get_end_y() - stripe_segment.get_start_y());
  const int32_t stripe_spacing = FPI.getRoutingLayerSpacing(stripe_segment.get_layer_name(), stripe_segment.get_width(), stripe_length);
  auto has_deferred_horizontal_contact = [&](int32_t span_low, int32_t span_high) {
    if (span_low >= span_high) {
      return false;
    }
    Database& database = FPDM.getDatabase();
    if (stripe_segment.get_generated() && stripe_segment.get_layer_name() == repair_top_layer) {
      const auto net = rails.nets.find(stripe_segment.get_net_name());
      if (net != rails.nets.end()) {
        const auto& projection = net->second.x_projection;
        const auto span = firstOverlappingInterval(projection, span_low);
        if (span != projection.end() && span->first < span_high) {
          return true;
        }
      }
    }
    for (const IOPin& io_pin : database.get_io_pin_list()) {
      if (!io_pin.get_placed()) {
        continue;
      }
      for (const IOPort& port : io_pin.get_port_list()) {
        if (port.get_layer_name() == stripe_segment.get_layer_name() && port.get_ll_x() < span_high && span_low < port.get_ur_x()
            && port.get_ll_y() < stripe_segment.get_ur_y() && stripe_segment.get_ll_y() < port.get_ur_y()) {
          return true;
        }
      }
    }
    for (const Instance& inst : database.get_instance_list()) {
      if (!inst.get_placed() || inst.is_delete_instance()) {
        continue;
      }
      const PlanarRect& box = inst.get_bounding_rect();
      if (box.get_ur_x() <= span_low || span_high <= box.get_ll_x() || box.get_ur_y() <= stripe_segment.get_ll_y()
          || stripe_segment.get_ur_y() <= box.get_ll_y()) {
        continue;
      }
      return true;
    }
    return false;
  };
  for (Instance* instance_ptr : _placed_macro_list) {
    Instance& instance = *instance_ptr;
    if (routing_layer->get_order() > getMacroTopLayerOrder(instance)) {
      continue;
    }

    const PlanarRect pg_blockage_rect = getMacroPGBlockageRect(instance, stripe_spacing, true, stripe_segment.get_layer_name());
    if (vertical) {
      if (stripe_segment.get_ur_x() <= pg_blockage_rect.get_ll_x() || pg_blockage_rect.get_ur_x() <= stripe_segment.get_ll_x()) {
        continue;
      }
      if (stripe_segment.get_start_y() == pg_blockage_rect.get_ur_y()) {
        int32_t rail_coord = getClosestRailEdgeCoord(stripe_segment, pg_blockage_rect, true, rails);
        int32_t target_coord = rail_coord;
        if (rail_coord != INT32_MAX && rail_coord <= stripe_segment.get_end_y()) {
          int32_t cross_stripe_coord = getClosestCrossStripeEdgeCoord(stripe_segment, pg_blockage_rect, rail_coord, true, rails);
          if (cross_stripe_coord != INT32_MAX) {
            target_coord = cross_stripe_coord;
          }
        } else if (rail_coord == INT32_MAX && !stripe_segment.get_generated()) {
          target_coord = getClosestCrossStripeEdgeCoord(stripe_segment, pg_blockage_rect, INT32_MAX, true, rails);
        }
        if (target_coord != INT32_MAX && target_coord <= stripe_segment.get_end_y()) {
          const int32_t max_start = stripe_segment.get_end_y() - min_length;
          if (max_start >= stripe_segment.get_start_y()) {
            stripe_segment.set_start_y(std::min(target_coord, max_start));
          }
        }
      }
      if (stripe_segment.get_end_y() == pg_blockage_rect.get_ll_y()) {
        int32_t rail_coord = getClosestRailEdgeCoord(stripe_segment, pg_blockage_rect, false, rails);
        int32_t target_coord = rail_coord;
        if (rail_coord != INT32_MAX && stripe_segment.get_start_y() <= rail_coord) {
          int32_t cross_stripe_coord = getClosestCrossStripeEdgeCoord(stripe_segment, pg_blockage_rect, rail_coord, false, rails);
          if (cross_stripe_coord != INT32_MAX) {
            target_coord = cross_stripe_coord;
          }
        } else if (rail_coord == INT32_MAX && !stripe_segment.get_generated()) {
          target_coord = getClosestCrossStripeEdgeCoord(stripe_segment, pg_blockage_rect, INT32_MAX, false, rails);
        }
        if (target_coord != INT32_MAX && stripe_segment.get_start_y() <= target_coord) {
          const int32_t min_end = stripe_segment.get_start_y() + min_length;
          if (min_end <= stripe_segment.get_end_y()) {
            stripe_segment.set_end_y(std::max(target_coord, min_end));
          }
        }
      }
    } else {
      if (stripe_segment.get_ur_y() <= pg_blockage_rect.get_ll_y() || pg_blockage_rect.get_ur_y() <= stripe_segment.get_ll_y()) {
        continue;
      }
      if (stripe_segment.get_start_x() == pg_blockage_rect.get_ur_x()) {
        int32_t rail_coord = getClosestRailEdgeCoord(stripe_segment, pg_blockage_rect, true, rails);
        int32_t target_coord = rail_coord;
        if (rail_coord != INT32_MAX && rail_coord <= stripe_segment.get_end_x()) {
          int32_t cross_stripe_coord = getClosestCrossStripeEdgeCoord(stripe_segment, pg_blockage_rect, rail_coord, true, rails);
          if (cross_stripe_coord != INT32_MAX) {
            target_coord = cross_stripe_coord;
          }
        } else if (rail_coord == INT32_MAX) {
          int32_t cross_stripe_coord = getClosestCrossStripeEdgeCoord(stripe_segment, pg_blockage_rect, INT32_MAX, true, rails);
          if (cross_stripe_coord != INT32_MAX && !has_deferred_horizontal_contact(pg_blockage_rect.get_ur_x(), cross_stripe_coord)) {
            target_coord = cross_stripe_coord;
          }
        }
        if (target_coord != INT32_MAX && target_coord <= stripe_segment.get_end_x()) {
          const int32_t max_start = stripe_segment.get_end_x() - min_length;
          if (max_start >= stripe_segment.get_start_x()) {
            stripe_segment.set_start_x(std::min(target_coord, max_start));
          }
        }
      }
      if (stripe_segment.get_end_x() == pg_blockage_rect.get_ll_x()) {
        int32_t rail_coord = getClosestRailEdgeCoord(stripe_segment, pg_blockage_rect, false, rails);
        int32_t target_coord = rail_coord;
        if (rail_coord != INT32_MAX && stripe_segment.get_start_x() <= rail_coord) {
          int32_t cross_stripe_coord = getClosestCrossStripeEdgeCoord(stripe_segment, pg_blockage_rect, rail_coord, false, rails);
          if (cross_stripe_coord != INT32_MAX) {
            target_coord = cross_stripe_coord;
          }
        } else if (rail_coord == INT32_MAX) {
          int32_t cross_stripe_coord = getClosestCrossStripeEdgeCoord(stripe_segment, pg_blockage_rect, INT32_MAX, false, rails);
          if (cross_stripe_coord != INT32_MAX && !has_deferred_horizontal_contact(cross_stripe_coord, pg_blockage_rect.get_ll_x())) {
            target_coord = cross_stripe_coord;
          }
        }
        if (target_coord != INT32_MAX && stripe_segment.get_start_x() <= target_coord) {
          const int32_t min_end = stripe_segment.get_start_x() + min_length;
          if (min_end <= stripe_segment.get_end_x()) {
            stripe_segment.set_end_x(std::max(target_coord, min_end));
          }
        }
      }
    }
  }
}

int32_t PDNGenerator::getClosestRailEdgeCoord(const PGSegment& stripe, const PlanarRect& blockage, bool high_side, const PGAlignmentIndex& rails)
{
  const auto net = rails.nets.find(stripe.get_net_name());
  if (net == rails.nets.end()) {
    return INT32_MAX;
  }
  const bool vertical = stripe.is_vertical();
  const auto& axis = vertical ? net->second.horizontal : net->second.vertical;
  const int32_t boundary = vertical ? (high_side ? blockage.get_ur_y() : blockage.get_ll_y()) : (high_side ? blockage.get_ur_x() : blockage.get_ll_x());
  auto overlaps_tangent = [&](const PGSegment& rail) {
    return vertical ? stripe.get_ll_x() < rail.get_ur_x() && rail.get_ll_x() < stripe.get_ur_x()
                    : stripe.get_ll_y() < rail.get_ur_y() && rail.get_ll_y() < stripe.get_ur_y();
  };
  int32_t closest = INT32_MAX;
  if (high_side) {
    for (auto it = axis.low.lower_bound(boundary); it != axis.low.end(); ++it) {
      if (overlaps_tangent(*it->second)) {
        closest = it->first;
        break;
      }
    }
  } else {
    for (auto it = axis.high.upper_bound(boundary); it != axis.high.begin();) {
      --it;
      if (overlaps_tangent(*it->second)) {
        closest = it->first;
        break;
      }
    }
  }
  if (vertical) {
    return closest;
  }

  // A horizontal stripe may also land along an overlapping horizontal rail.
  const auto& edges = net->second.horizontal.low;
  const int32_t max_width = 2 * net->second.max_half_width;
  for (auto it = edges.upper_bound(stripe.get_ll_y() - max_width); it != edges.end() && it->first < stripe.get_ur_y(); ++it) {
    const auto& rail = *it->second;
    if (!overlaps_tangent(rail)
        || (stripe.get_layer_name() != rail.get_layer_name() && !isLayerPairConfigured(stripe.get_layer_name(), rail.get_layer_name()))) {
      continue;
    }
    if (high_side && rail.get_ur_x() > boundary) {
      closest = std::min(closest, std::max(boundary, rail.get_ll_x()));
    } else if (!high_side && rail.get_ll_x() < boundary) {
      const int32_t edge = std::min(boundary, rail.get_ur_x());
      closest = closest == INT32_MAX ? edge : std::max(closest, edge);
    }
  }
  return closest;
}

int32_t PDNGenerator::getClosestCrossStripeEdgeCoord(const PGSegment& stripe, const PlanarRect& blockage, int32_t rail_coord, bool high_side,
                                                     const PGAlignmentIndex& alignment)
{
  const auto net = alignment.nets.find(stripe.get_net_name());
  if (net == alignment.nets.end()) {
    return INT32_MAX;
  }

  const bool vertical = stripe.is_vertical();
  const auto& axis = vertical ? net->second.horizontal_stripes : net->second.vertical_stripes;
  const int32_t stripe_start = vertical ? stripe.get_start_y() : stripe.get_start_x();
  const int32_t stripe_end = vertical ? stripe.get_end_y() : stripe.get_end_x();
  const int32_t min_edge = std::min(stripe_start, stripe_end);
  const int32_t max_edge = std::max(stripe_start, stripe_end);
  const int32_t side_low = vertical ? blockage.get_ll_y() : blockage.get_ll_x();
  const int32_t side_high = vertical ? blockage.get_ur_y() : blockage.get_ur_x();
  const int32_t low = high_side ? side_high : (rail_coord == INT32_MAX ? min_edge : std::max(rail_coord, min_edge));
  const int32_t high = high_side ? std::min(rail_coord, max_edge) : side_low;
  if (low > high) {
    return INT32_MAX;
  }

  auto covers_stripe = [&](const PGSegment& cross) {
    return isLayerPairConfigured(stripe.get_layer_name(), cross.get_layer_name())
           && (vertical ? cross.get_ll_x() <= stripe.get_ll_x() && stripe.get_ur_x() <= cross.get_ur_x()
                        : cross.get_ll_y() <= stripe.get_ll_y() && stripe.get_ur_y() <= cross.get_ur_y());
  };
  if (high_side) {
    for (auto it = axis.low.lower_bound(low); it != axis.low.end() && it->first <= high; ++it) {
      if (covers_stripe(*it->second)) {
        return it->first;
      }
    }
  } else {
    for (auto it = axis.high.upper_bound(high); it != axis.high.begin();) {
      --it;
      if (it->first < low) {
        break;
      }
      if (covers_stripe(*it->second)) {
        return it->first;
      }
    }
  }
  return INT32_MAX;
}

void PDNGenerator::extendStripeToRail(PGSegment& stripe, const PGAlignmentIndex& rails)
{
  const auto net = rails.nets.find(stripe.get_net_name());
  if (net == rails.nets.end()) {
    return;
  }
  const bool vertical = stripe.is_vertical();
  const auto& axis = vertical ? net->second.horizontal : net->second.vertical;
  const int32_t max_width = 2 * net->second.max_half_width;
  auto extend_end = [&](bool high_side) {
    const auto& edges = high_side ? axis.low : axis.high;
    int32_t edge = vertical ? (high_side ? stripe.get_ur_y() : stripe.get_ll_y()) : (high_side ? stripe.get_ur_x() : stripe.get_ll_x());
    const int32_t low = high_side ? edge - max_width : edge;
    const int32_t high = high_side ? edge : edge + max_width;
    for (auto it = edges.upper_bound(low); it != edges.end() && it->first < high; ++it) {
      const PGSegment& rail = *it->second;
      if (!isLayerPairConfigured(stripe.get_layer_name(), rail.get_layer_name())) {
        continue;
      }
      const auto overlap = getOverlapRect(wireRect(stripe), wireRect(rail));
      if (overlap.get_width() <= 0 || overlap.get_height() <= 0) {
        continue;
      }

      const int32_t rail_edge = vertical ? (high_side ? rail.get_ur_y() : rail.get_ll_y()) : (high_side ? rail.get_ur_x() : rail.get_ll_x());
      if (high_side ? rail_edge <= edge : rail_edge >= edge) {
        continue;
      }
      PGSegment extended = stripe;
      if (vertical) {
        if (high_side == (stripe.get_start_y() < stripe.get_end_y())) {
          extended.set_end_y(rail_edge);
        } else {
          extended.set_start_y(rail_edge);
        }
      } else if (high_side == (stripe.get_start_x() < stripe.get_end_x())) {
        extended.set_end_x(rail_edge);
      } else {
        extended.set_start_x(rail_edge);
      }
      if (getMacroBlockageIntervalList(extended.get_layer_name(), extended.get_width(), extended.get_start_x(), extended.get_start_y(), extended.get_end_x(),
                                       extended.get_end_y())
              .empty()) {
        stripe = extended;
        edge = rail_edge;
      }
    }
  };
  extend_end(false);
  extend_end(true);
}

}  // namespace ifp
