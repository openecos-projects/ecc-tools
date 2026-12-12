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
#include "DataManager.hpp"
#include "FPInterface.hpp"
#include "Logger.hpp"
#include "Monitor.hpp"
#include "PDNGenerator.hpp"
#include "PGGeometry.hpp"
#include "PGIntervals.hpp"
#include "Utility.hpp"

namespace ifp {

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

    const PlanarRect pg_blockage_rect = getMacroPGBlockageRect(instance, stripe_spacing);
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
