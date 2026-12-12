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
#include "PGIntervals.hpp"
#include "Utility.hpp"

namespace ifp {

void PDNGenerator::buildRail(PGModel& pg_model)
{
  Monitor monitor;
  FPLOG.info(Loc::current(), "Starting...");

  Database& database = FPDM.getDatabase();
  for (PGRail& pg_rail : FPDM.getConfig().pg_rail_list) {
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
      for (const auto& [low, high] : rows) {
        int32_t x = low;
        for (auto it = firstOverlappingInterval(covered, low); it != covered.end() && it->first < high; ++it) {
          if (x < it->first) {
            addLineSegment(net, routing_layer->get_name(), PGSegmentType::kFollowPin, width, x, y, it->first, y);
          }
          x = std::max(x, it->second);
        }
        if (x < high) {
          addLineSegment(net, routing_layer->get_name(), PGSegmentType::kFollowPin, width, x, y, high, y);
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

  using RailKey = std::tuple<std::string, std::string, int32_t, int32_t>;
  struct RailGroup
  {
    PGSegment prototype;
    std::vector<std::pair<int32_t, int32_t>> intervals;
  };
  std::map<RailKey, RailGroup> groups;
  std::vector<PGSegment> merged_pg_segment_list;
  merged_pg_segment_list.reserve(segments.size());
  for (const PGSegment& segment : segments) {
    if (segment.get_type() != PGSegmentType::kFollowPin || !segment.is_horizontal()) {
      merged_pg_segment_list.push_back(segment);
      continue;
    }
    const RailKey key{segment.get_net_name(), segment.get_layer_name(), segment.get_width(), segment.get_start_y()};
    auto [iter, inserted] = groups.try_emplace(key);
    if (inserted) {
      iter->second.prototype = segment;
    }
    iter->second.intervals.emplace_back(std::min(segment.get_start_x(), segment.get_end_x()), std::max(segment.get_start_x(), segment.get_end_x()));
  }

  for (auto& [key, group] : groups) {
    mergePGIntervals(group.intervals);
    for (const auto& [low, high] : group.intervals) {
      PGSegment merged = group.prototype;
      merged.set_start_coord(low, group.prototype.get_start_y());
      merged.set_end_coord(high, group.prototype.get_start_y());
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
  for (const PGStripe& pg_stripe : FPDM.getConfig().pg_stripe_list) {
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
        addLineSegment(net, layer->get_name(), PGSegmentType::kStripe, width, core.get_ll_x(), coord, core.get_ur_x(), coord, true);
      } else {
        addLineSegment(net, layer->get_name(), PGSegmentType::kStripe, width, coord, core.get_ll_y(), coord, core.get_ur_y(), true);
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
  for (const PGStripe& pg_stripe : config.pg_stripe_list) {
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
        addLineSegment(net_name, layer_name, PGSegmentType::kStripe, candidate_width, x, core.get_ll_y(), x, core.get_ur_y());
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

}  // namespace ifp
