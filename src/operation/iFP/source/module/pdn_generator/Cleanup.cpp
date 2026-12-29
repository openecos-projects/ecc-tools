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
#include <deque>
#include <fstream>
#include <numeric>
#include <set>

#include "DataManager.hpp"
#include "FPInterface.hpp"
#include "Logger.hpp"
#include "Monitor.hpp"
#include "PDNGenerator.hpp"
#include "PGGeometry.hpp"
#include "Utility.hpp"

namespace ifp {

void PDNGenerator::trimStripeEnds(bool preserve_io_core_ends, const std::string& report_name)
{
  auto& database = FPDM.getDatabase();
  auto& segments = database.get_pg_segment_list();
  struct Candidate
  {
    size_t index;
    bool start = false;
    bool end = false;
    int32_t first_contact = INT32_MAX;
    int32_t last_contact = INT32_MIN;
  };
  std::vector<Candidate> candidates;
  using Key = std::tuple<std::string, std::string, bool>;
  std::map<Key, std::map<int32_t, std::vector<size_t>>> by_coord;
  int32_t max_half_width = 0;
  // Keep core-boundary stripe ends reachable for IO power cells.  Otherwise
  // trimStripeEnds can move the end to a macro pin via, and the IO-core
  // connector is then forced to land on the macro edge.
  const Config& config = FPDM.getConfig();
  const bool keep_io_core_ends = preserve_io_core_ends && config.pg_io_core_connect.enabled;
  struct IoExtent
  {
    int32_t low;
    int32_t high;
  };
  std::vector<IoExtent> left_io_extents, right_io_extents, bottom_io_extents, top_io_extents;
  if (keep_io_core_ends) {
    const auto& die = database.get_die();
    for (const Instance& instance : database.get_instance_list()) {
      if (!instance.get_placed() || instance.is_delete_instance() || instance.get_io_cell_net_name().empty()) {
        continue;
      }
      const auto& box = instance.get_bounding_rect();
      const int32_t left = std::abs(box.get_ll_x() - die.get_ll_x());
      const int32_t right = std::abs(die.get_ur_x() - box.get_ur_x());
      const int32_t bottom = std::abs(box.get_ll_y() - die.get_ll_y());
      const int32_t top = std::abs(die.get_ur_y() - box.get_ur_y());
      const int32_t min_distance = std::min({left, right, bottom, top});
      if (min_distance == left) {
        left_io_extents.push_back({box.get_ll_y(), box.get_ur_y()});
      } else if (min_distance == right) {
        right_io_extents.push_back({box.get_ll_y(), box.get_ur_y()});
      } else if (min_distance == bottom) {
        bottom_io_extents.push_back({box.get_ll_x(), box.get_ur_x()});
      } else {
        top_io_extents.push_back({box.get_ll_x(), box.get_ur_x()});
      }
    }
  }
  auto has_io_overlap = [](const std::vector<IoExtent>& extents, int32_t coordinate, int32_t half) {
    for (const auto& extent : extents) {
      if (coordinate + half > extent.low && extent.high > coordinate - half) {
        return true;
      }
    }
    return false;
  };
  const int32_t dbu = std::max(1, database.get_micron_dbu());
  int32_t perimeter_band = 20 * dbu;
  for (const PGStripe& pg_stripe : config.pg_stripe_list) {
    perimeter_band = std::max(perimeter_band, FPUTIL.transMicronToDBU(pg_stripe.get_pitch_micron() + pg_stripe.get_width_micron(), dbu));
  }
  for (size_t i = 0; i < segments.size(); ++i) {
    const auto& stripe = segments[i];
    if (!stripe.get_generated() || stripe.get_type() != PGSegmentType::kStripe || stripe.is_rail_repair()) {
      continue;
    }
    const bool horizontal = stripe.is_horizontal();
    const int32_t half = stripe.get_width() / 2;
    Candidate candidate{i};
    if (!preserve_io_core_ends) {
      // Final cleanup pass: every generated stripe end is a candidate.  All
      // real contacts, including IO wires and vias, are frozen below, so this
      // only removes tails that no connection uses.
      candidate.start = true;
      candidate.end = true;
    } else {
      const auto& core = database.get_core();
      bool core_start = horizontal ? stripe.get_start_x() == core.get_ll_x() : stripe.get_start_y() == core.get_ll_y();
      bool core_end = horizontal ? stripe.get_end_x() == core.get_ur_x() : stripe.get_end_y() == core.get_ur_y();
      const bool layer_allowed = config.pg_io_core_connect.pin_layers.empty()
                                 || std::find(config.pg_io_core_connect.pin_layers.begin(), config.pg_io_core_connect.pin_layers.end(), stripe.get_layer_name())
                                        != config.pg_io_core_connect.pin_layers.end();
      if (keep_io_core_ends && layer_allowed) {
        const int32_t tangent = horizontal ? stripe.get_start_y() : stripe.get_start_x();
        if (horizontal) {
          core_start = core_start && !has_io_overlap(left_io_extents, tangent, half);
          core_end = core_end && !has_io_overlap(right_io_extents, tangent, half);
        } else {
          core_start = core_start && !has_io_overlap(bottom_io_extents, tangent, half);
          core_end = core_end && !has_io_overlap(top_io_extents, tangent, half);
        }
      }
      if (keep_io_core_ends) {
        auto protect_parallel_io_span = [&](const std::vector<IoExtent>& extents) {
          const int32_t min_c = horizontal ? core.get_ll_x() : core.get_ll_y();
          const int32_t max_c = horizontal ? core.get_ur_x() : core.get_ur_y();
          for (const auto& extent : extents) {
            const int32_t low = std::max(min_c, extent.low);
            const int32_t high = std::min(max_c, extent.high);
            if (low < high) {
              candidate.first_contact = std::min(candidate.first_contact, low);
              candidate.last_contact = std::max(candidate.last_contact, high);
            }
          }
        };
        if (horizontal) {
          if (stripe.get_ll_y() - core.get_ll_y() <= perimeter_band)
            protect_parallel_io_span(bottom_io_extents);
          if (core.get_ur_y() - stripe.get_ur_y() <= perimeter_band)
            protect_parallel_io_span(top_io_extents);
        } else {
          if (stripe.get_ll_x() - core.get_ll_x() <= perimeter_band)
            protect_parallel_io_span(left_io_extents);
          if (core.get_ur_x() - stripe.get_ur_x() <= perimeter_band)
            protect_parallel_io_span(right_io_extents);
        }
      }
      candidate.start = core_start;
      candidate.end = core_end;
    }
    auto* stripe_layer = findRoutingLayer(stripe.get_layer_name());
    const int32_t stripe_length = std::abs(stripe.get_end_x() - stripe.get_start_x()) + std::abs(stripe.get_end_y() - stripe.get_start_y());
    const int32_t stripe_spacing = FPI.getRoutingLayerSpacing(stripe.get_layer_name(), stripe.get_width(), stripe_length);
    for (auto* instance : _placed_macro_list) {
      if (stripe_layer != nullptr && stripe_layer->get_order() > getMacroTopLayerOrder(*instance)) {
        continue;
      }
      const PlanarRect halo = getMacroPGBlockageRect(*instance, stripe_spacing, true, stripe.get_layer_name());
      if (horizontal ? (stripe.get_ur_y() <= halo.get_ll_y() || halo.get_ur_y() <= stripe.get_ll_y())
                     : (stripe.get_ur_x() <= halo.get_ll_x() || halo.get_ur_x() <= stripe.get_ll_x())) {
        continue;
      }
      candidate.start |= horizontal ? (stripe.get_start_x() == halo.get_ur_x() || stripe.get_start_x() == halo.get_ur_x() + half)
                                    : (stripe.get_start_y() == halo.get_ur_y() || stripe.get_start_y() == halo.get_ur_y() + half);
      candidate.end |= horizontal ? (stripe.get_end_x() == halo.get_ll_x() || stripe.get_end_x() == halo.get_ll_x() - half)
                                  : (stripe.get_end_y() == halo.get_ll_y() || stripe.get_end_y() == halo.get_ll_y() - half);
    }
    if (candidate.start || candidate.end) {
      by_coord[{stripe.get_net_name(), stripe.get_layer_name(), horizontal}][horizontal ? stripe.get_start_y() : stripe.get_start_x()].push_back(
          candidates.size());
      candidates.push_back(candidate);
      max_half_width = std::max(max_half_width, half);
    }
  }
  if (candidates.empty()) {
    return;
  }
  // A terminal only matters when a candidate stripe coordinate lies near the
  // instance.  This avoids transforming every PG pin shape in the design.
  auto near_candidate = [&](const std::string& net_name, const std::string& layer_name, const PlanarRect& box) {
    for (const bool horizontal : {true, false}) {
      auto found = by_coord.find({net_name, layer_name, horizontal});
      if (found == by_coord.end()) {
        continue;
      }
      const int32_t low = horizontal ? box.get_ll_y() : box.get_ll_x();
      const int32_t high = horizontal ? box.get_ur_y() : box.get_ur_x();
      auto it = found->second.lower_bound(low - max_half_width);
      if (it != found->second.end() && it->first <= high + max_half_width) {
        return true;
      }
    }
    return false;
  };

  // Freeze contacts before editing geometry, preserving same-net joins on both axes.
  auto contact = [&](const std::string& net, const std::string& layer, const PlanarRect& rect, size_t source, const PGSegment* via) {
    for (bool horizontal : {true, false}) {
      auto found = by_coord.find({net, layer, horizontal});
      if (found == by_coord.end()) {
        continue;
      }
      const int32_t low = horizontal ? rect.get_ll_y() : rect.get_ll_x();
      const int32_t high = horizontal ? rect.get_ur_y() : rect.get_ur_x();
      for (auto it = found->second.lower_bound(low - max_half_width); it != found->second.end() && it->first <= high + max_half_width; ++it) {
        for (size_t id : it->second) {
          auto& candidate = candidates[id];
          const auto& stripe = segments[candidate.index];
          const int32_t dx = std::min(stripe.get_ur_x(), rect.get_ur_x()) - std::max(stripe.get_ll_x(), rect.get_ll_x());
          const int32_t dy = std::min(stripe.get_ur_y(), rect.get_ur_y()) - std::max(stripe.get_ll_y(), rect.get_ll_y());
          if (candidate.index == source || dx < 0 || dy < 0 || (dx == 0 && dy == 0)) {
            continue;
          }
          const int32_t tangential = horizontal ? dx : dy;
          const int32_t cross = horizontal ? dy : dx;
          if (cross <= 0) {
            continue;
          }
          if (tangential == 0) {
            // End-to-end touch is a real connection with no overlap interval
            // (common for stripe -> IOWIRE extensions); keep the endpoint attached.
            if (horizontal) {
              if (rect.get_ur_x() <= stripe.get_ll_x()) {
                candidate.first_contact = std::min(candidate.first_contact, stripe.get_ll_x());
              } else {
                candidate.last_contact = std::max(candidate.last_contact, stripe.get_ur_x());
              }
            } else {
              if (rect.get_ur_y() <= stripe.get_ll_y()) {
                candidate.first_contact = std::min(candidate.first_contact, stripe.get_ll_y());
              } else {
                candidate.last_contact = std::max(candidate.last_contact, stripe.get_ur_y());
              }
            }
            continue;
          }
          int32_t first = horizontal ? std::max(stripe.get_ll_x(), rect.get_ll_x()) : std::max(stripe.get_ll_y(), rect.get_ll_y());
          int32_t last = horizontal ? std::min(stripe.get_ur_x(), rect.get_ur_x()) : std::min(stripe.get_ur_y(), rect.get_ur_y());
          if (via != nullptr) {
            // Retain both the via center and its full metal enclosure; DEF
            // SPECIALNETS stripes have flat ends without half-width extension.
            const int32_t center = horizontal ? via->get_start_x() : via->get_start_y();
            first = std::min(first, center);
            last = std::max(last, center);
          }
          candidate.first_contact = std::min(candidate.first_contact, first);
          candidate.last_contact = std::max(candidate.last_contact, last);
        }
      }
    }
  };
  for (size_t i = 0; i < segments.size(); ++i) {
    auto& segment = segments[i];
    if (segment.is_line()) {
      contact(segment.get_net_name(), segment.get_layer_name(), segmentRect(segment), i, nullptr);
    } else if (segment.get_type() == PGSegmentType::kVia) {
      for (const auto& shape : FPI.getPGViaShapes(segment)) {
        contact(segment.get_net_name(), shape.get_layer_name(), shape, i, &segment);
      }
    }
  }
  for (const auto& net : database.get_pg_net_list()) {
    for (const auto& [instance_name, pin_name] : net.get_instance_pins()) {
      const auto& instance = database.get_instance_list()[database.get_instance_name_to_idx_map().at(instance_name)];
      if (!instance.get_placed() || instance.is_delete_instance()) {
        continue;
      }
      // IO power pins are handled by buildIOCoreConnect.  Do not let an
      // unselected package-facing PORT keep a stripe endpoint alive after the
      // dedicated same-layer connector has decided that it is inaccessible.
      if (FPDM.getConfig().pg_io_core_connect.enabled && instance.get_io_cell_net_name() == net.get_name() && instance.get_io_cell_pin_name() == pin_name
          && std::find(FPDM.getConfig().pg_io_core_connect.nets.begin(), FPDM.getConfig().pg_io_core_connect.nets.end(), net.get_name())
                 != FPDM.getConfig().pg_io_core_connect.nets.end()) {
        continue;
      }
      auto master_iter = database.get_cell_master_map().find(instance.get_master_name());
      if (master_iter == database.get_cell_master_map().end()) {
        for (const auto& shape : instance.get_pin_shape_list()) {
          if (shape.get_pin_name() == pin_name && near_candidate(net.get_name(), shape.get_layer_name(), instance.get_bounding_rect())) {
            contact(net.get_name(), shape.get_layer_name(), shape, segments.size(), nullptr);
          }
        }
        continue;
      }
      std::vector<InstancePinShape> shapes;
      const PlanarRect& instance_box = instance.get_bounding_rect();
      for (const auto& shape : master_iter->second.get_pg_pin_shapes()) {
        if (shape.get_pin_name() != pin_name || !near_candidate(net.get_name(), shape.get_layer_name(), instance_box)) {
          continue;
        }
        shapes.push_back(shape);
      }
      if (shapes.empty()) {
        continue;
      }
      for (const auto& shape : FPI.getPlacedShapes(instance, shapes)) {
        contact(net.get_name(), shape.get_layer_name(), shape, segments.size(), nullptr);
      }
    }
  }
  for (const auto& net : database.get_pg_net_list()) {
    for (const auto& [name, direction] : net.get_io_pin_name_to_direction_map()) {
      auto found = database.get_io_pin_name_to_idx_map().find(name);
      if (found == database.get_io_pin_name_to_idx_map().end()) {
        continue;
      }
      const auto& pin = database.get_io_pin_list()[found->second];
      if (!pin.get_placed()) {
        continue;
      }
      if (pin.is_updated()) {
        // Both IO placers emit N-oriented, relative new ports. Imported port_list
        // rectangles are already absolute (including the original orientation).
        for (const auto& port : pin.get_new_port_list()) {
          const int32_t x = port.get_placed() ? port.get_x() : pin.get_x();
          const int32_t y = port.get_placed() ? port.get_y() : pin.get_y();
          contact(net.get_name(), port.get_layer_name(), PlanarRect(port.get_ll_x() + x, port.get_ll_y() + y, port.get_ur_x() + x, port.get_ur_y() + y),
                  segments.size(), nullptr);
        }
      } else {
        for (const auto& port : pin.get_port_list()) {
          contact(net.get_name(), port.get_layer_name(), port, segments.size(), nullptr);
        }
      }
    }
  }
  int32_t trimmed = 0;
  std::ofstream report;
  if (!FPDM.getConfig().pg_temp_directory_path.empty()) {
    report.open(FPDM.getConfig().pg_temp_directory_path + "/" + report_name);
    report << "net layer direction fixed_coord old_begin old_end new_begin new_end (DBU)\n";
  }
  const int32_t grid = std::max(1, database.get_manufacture_grid());
  for (const auto& candidate : candidates) {
    if (candidate.first_contact == INT32_MAX) {
      if (preserve_io_core_ends || !segments[candidate.index].is_macro_cut_stripe()) {
        FPLOG.warn(Loc::current(), "PG stripe has no physical contact; retained on '", segments[candidate.index].get_net_name(), "'.");
      }
      continue;
    }
    auto& stripe = segments[candidate.index];
    const bool horizontal = stripe.is_horizontal();
    const int32_t begin = horizontal ? stripe.get_start_x() : stripe.get_start_y();
    const int32_t end = horizontal ? stripe.get_end_x() : stripe.get_end_y();
    int32_t new_begin = candidate.start ? std::max(begin, FPUTIL.alignDown(candidate.first_contact, grid)) : begin;
    int32_t new_end = candidate.end ? std::min(end, FPUTIL.alignUp(candidate.last_contact, grid)) : end;
    if (new_begin >= new_end) {
      continue;
    }
    // A legal wire may need more metal than its contacts alone.  Grow the
    // trimmed span just enough to satisfy the layer minimum width, using the
    // room left by the original segment instead of retaining the whole stripe.
    const RoutingLayer* stripe_layer = findRoutingLayer(stripe.get_layer_name());
    const int32_t min_length = stripe_layer != nullptr ? std::max(stripe_layer->get_min_width(), 1) : 1;
    if (new_end - new_begin < min_length) {
      int32_t remaining = min_length - (new_end - new_begin);
      const int32_t use_after = std::min(remaining, end - new_end);
      new_end += use_after;
      remaining -= use_after;
      if (remaining > 0) {
        const int32_t use_before = std::min(remaining, new_begin - begin);
        new_begin -= use_before;
        remaining -= use_before;
      }
      if (remaining > 0) {
        FPLOG.warn(Loc::current(), "Retained PG stripe on '", stripe.get_net_name(), "' to preserve minimum width.");
        continue;
      }
    }
    const int64_t area = int64_t(new_end - new_begin) * stripe.get_width();
    if (stripe_layer != nullptr && area < stripe_layer->get_min_area()) {
      FPLOG.warn(Loc::current(), "Retained PG stripe on '", stripe.get_net_name(), "' to preserve minimum area.");
      continue;
    }
    trimmed += (new_begin != begin) + (new_end != end);
    if (report && (new_begin != begin || new_end != end)) {
      report << stripe.get_net_name() << ' ' << stripe.get_layer_name() << ' ' << (horizontal ? "H" : "V") << ' '
             << (horizontal ? stripe.get_start_y() : stripe.get_start_x()) << ' ' << begin << ' ' << end << ' ' << new_begin << ' ' << new_end << '\n';
    }
    if (horizontal) {
      stripe.set_start_x(new_begin);
      stripe.set_end_x(new_end);
    } else {
      stripe.set_start_y(new_begin);
      stripe.set_end_y(new_end);
    }
  }
  if (trimmed > 0) {
    // Existing vias must be re-checked against the moved stripe endpoints.
    FPI.resetPGViaAdjustment();
  }
  FPLOG.info(Loc::current(), "Trimmed ", trimmed, " stripe ends while preserving physical PG contacts.");
}

void PDNGenerator::mergeIoWireSegmentList()
{
  Database& database = FPDM.getDatabase();
  std::vector<PGSegment>& segments = database.get_pg_segment_list();
  std::vector<size_t> io_indices;
  io_indices.reserve(segments.size());
  for (size_t index = 0; index < segments.size(); ++index) {
    if (segments[index].get_type() == PGSegmentType::kIoWire && segments[index].is_line()) {
      io_indices.push_back(index);
    }
  }
  if (io_indices.size() < 2) {
    return;
  }

  // A direct IO extension is emitted as start->io_inner->end.  Merge the
  // collinear pieces so the DEF carries one wire per connection.
  using IoKey = std::tuple<std::string, std::string, int32_t, bool, int32_t>;
  struct IoGroup
  {
    PGSegment prototype;
    bool horizontal = false;
    std::vector<std::pair<int32_t, int32_t>> intervals;
  };
  std::map<IoKey, IoGroup> groups;
  for (size_t index : io_indices) {
    const PGSegment& segment = segments[index];
    const bool horizontal = segment.is_horizontal();
    const int32_t fixed = horizontal ? segment.get_start_y() : segment.get_start_x();
    const IoKey key{segment.get_net_name(), segment.get_layer_name(), segment.get_width(), horizontal, fixed};
    auto [iter, inserted] = groups.try_emplace(key);
    if (inserted) {
      iter->second.prototype = segment;
      iter->second.horizontal = horizontal;
    }
    iter->second.intervals.emplace_back(
        horizontal ? std::min(segment.get_start_x(), segment.get_end_x()) : std::min(segment.get_start_y(), segment.get_end_y()),
        horizontal ? std::max(segment.get_start_x(), segment.get_end_x()) : std::max(segment.get_start_y(), segment.get_end_y()));
  }

  std::vector<PGSegment> merged;
  merged.reserve(io_indices.size());
  for (auto& [key, group] : groups) {
    auto& intervals = group.intervals;
    std::sort(intervals.begin(), intervals.end(),
              [](const std::pair<int32_t, int32_t>& first, const std::pair<int32_t, int32_t>& second) { return first.first < second.first; });
    int32_t low = intervals.front().first;
    int32_t high = intervals.front().second;
    auto emit = [&](int32_t begin, int32_t end) {
      PGSegment segment = group.prototype;
      if (group.horizontal) {
        segment.set_start_coord(begin, group.prototype.get_start_y());
        segment.set_end_coord(end, group.prototype.get_start_y());
      } else {
        segment.set_start_coord(group.prototype.get_start_x(), begin);
        segment.set_end_coord(group.prototype.get_start_x(), end);
      }
      merged.push_back(segment);
    };
    for (size_t index = 1; index < intervals.size(); ++index) {
      const auto [next_low, next_high] = intervals[index];
      if (next_low <= high) {
        high = std::max(high, next_high);
      } else {
        emit(low, high);
        low = next_low;
        high = next_high;
      }
    }
    emit(low, high);
  }

  std::vector<bool> erased(segments.size(), false);
  for (size_t index : io_indices) {
    erased[index] = true;
  }
  std::vector<PGSegment> rebuilt;
  rebuilt.reserve(segments.size() - io_indices.size() + merged.size());
  for (size_t index = 0; index < segments.size(); ++index) {
    if (!erased[index]) {
      rebuilt.push_back(std::move(segments[index]));
    }
  }
  for (PGSegment& segment : merged) {
    rebuilt.push_back(std::move(segment));
  }
  segments = std::move(rebuilt);
}

namespace {

template <typename Visit>
void forEachPlacedPGPin(const Database& database, Visit visit)
{
  for (const PGNet& net : database.get_pg_net_list()) {
    auto net_iter = database.get_pg_net_name_to_idx_map().find(net.get_name());
    if (net_iter == database.get_pg_net_name_to_idx_map().end()) {
      continue;
    }
    const int32_t net_index = net_iter->second;
    for (const auto& [instance_name, pin_name] : net.get_instance_pins()) {
      auto instance_iter = database.get_instance_name_to_idx_map().find(instance_name);
      if (instance_iter == database.get_instance_name_to_idx_map().end()) {
        continue;
      }
      const Instance& instance = database.get_instance_list()[instance_iter->second];
      if (!instance.get_placed() || instance.is_delete_instance()) {
        continue;
      }
      auto master_iter = database.get_cell_master_map().find(instance.get_master_name());
      if (master_iter == database.get_cell_master_map().end()) {
        for (const auto& shape : instance.get_pin_shape_list()) {
          if (shape.get_pin_name() == pin_name) {
            visit(shape.get_layer_name(), shape, net_index);
          }
        }
      } else {
        std::vector<InstancePinShape> pin_shapes;
        for (const auto& shape : master_iter->second.get_pg_pin_shapes()) {
          if (shape.get_pin_name() == pin_name) {
            pin_shapes.push_back(shape);
          }
        }
        for (const auto& shape : FPI.getPlacedShapes(instance, pin_shapes)) {
          visit(shape.get_layer_name(), shape, net_index);
        }
      }
    }
    for (const auto& [pin_name, direction] : net.get_io_pin_name_to_direction_map()) {
      auto pin_iter = database.get_io_pin_name_to_idx_map().find(pin_name);
      if (pin_iter == database.get_io_pin_name_to_idx_map().end()) {
        continue;
      }
      const IOPin& pin = database.get_io_pin_list()[pin_iter->second];
      if (!pin.get_placed()) {
        continue;
      }
      if (pin.is_updated()) {
        for (const auto& port : pin.get_new_port_list()) {
          const int32_t x = port.get_placed() ? port.get_x() : pin.get_x();
          const int32_t y = port.get_placed() ? port.get_y() : pin.get_y();
          const PlanarRect rect(port.get_ll_x() + x, port.get_ll_y() + y, port.get_ur_x() + x, port.get_ur_y() + y);
          visit(port.get_layer_name(), rect, net_index);
        }
      } else {
        for (const auto& port : pin.get_port_list()) {
          visit(port.get_layer_name(), port, net_index);
        }
      }
    }
  }
}

}  // namespace

void PDNGenerator::trimDanglingFollowPins()
{
  Database& database = FPDM.getDatabase();
  std::vector<PGSegment>& segments = database.get_pg_segment_list();
  const int32_t grid = std::max(1, database.get_manufacture_grid());

  std::map<int32_t, PGIntervals> row_intervals;
  for (const Row& row : database.get_row_list()) {
    for (int32_t y : {row.get_y(), row.get_ur_y()}) {
      row_intervals[y].emplace_back(row.get_ll_x(), row.get_ur_x());
    }
  }
  for (auto& [y, intervals] : row_intervals) {
    mergePGIntervals(intervals);
  }

  const int32_t bin_size = 10 * database.get_micron_dbu();
  PGGeometryIndex contacts(bin_size);
  std::vector<PlanarRect> contact_rects;
  std::vector<size_t> contact_segments;
  const bool technology_rules = hasTechnologyViaRules();
  auto add_contact = [&](const std::string& layer, const PlanarRect& rect, int32_t net, size_t index) {
    contacts.add(layer, rect, net, static_cast<int32_t>(contact_rects.size()));
    contact_rects.push_back(rect);
    contact_segments.push_back(index);
  };
  forEachPlacedPGPin(database, [&](const std::string& layer, const PlanarRect& rect, int32_t net) { add_contact(layer, rect, net, segments.size()); });
  for (size_t index = 0; index < segments.size(); ++index) {
    auto& segment = segments[index];
    const auto net = database.get_pg_net_name_to_idx_map().find(segment.get_net_name());
    if (net == database.get_pg_net_name_to_idx_map().end()) {
      continue;
    }
    if (segment.is_line()) {
      add_contact(segment.get_layer_name(), wireRect(segment), net->second, index);
    } else if (segment.get_type() == PGSegmentType::kVia && segment.get_generated()) {
      for (const auto& shape : viaLayerShapes(segment, technology_rules)) {
        add_contact(shape.get_layer_name(), shape, net->second, index);
      }
    }
  }
  int32_t trimmed = 0;
  for (size_t index = 0; index < segments.size(); ++index) {
    PGSegment& rail = segments[index];
    if (rail.get_type() != PGSegmentType::kFollowPin || !rail.is_horizontal()) {
      continue;
    }
    const int32_t width = rail.get_width();
    const int32_t low = std::min(rail.get_start_x(), rail.get_end_x());
    const int32_t high = std::max(rail.get_start_x(), rail.get_end_x());
    const PlanarRect rail_rect(low, rail.get_start_y() - width / 2, high, rail.get_start_y() + width / 2);
    int32_t connection_low = INT32_MAX;
    int32_t connection_high = INT32_MIN;
    auto preserve = [&](int32_t first, int32_t last) {
      connection_low = std::min(connection_low, std::max(low, first));
      connection_high = std::max(connection_high, std::min(high, last));
    };

    // Row edges define legal future cell sites even when there are no placed pins.
    const auto rows = row_intervals.find(rail.get_start_y());
    if (rows != row_intervals.end()) {
      for (auto it = firstOverlappingInterval(rows->second, low); it != rows->second.end() && it->first < high; ++it) {
        preserve(it->first, it->second);
      }
    }
    const auto net = database.get_pg_net_name_to_idx_map().find(rail.get_net_name());
    if (net != database.get_pg_net_name_to_idx_map().end()) {
      for (int32_t owner : contacts.touchingOwners(rail.get_layer_name(), rail_rect, net->second)) {
        if (contact_segments[owner] != index) {
          preserve(contact_rects[owner].get_ll_x(), contact_rects[owner].get_ur_x());
        }
      }
    }
    if (connection_low == INT32_MAX) {
      continue;
    }

    int32_t new_low = std::max(low, connection_low);
    int32_t new_high = std::min(high, connection_high);
    new_low = std::max(low, FPUTIL.alignDown(new_low, grid));
    new_high = std::min(high, FPUTIL.alignUp(new_high, grid));
    if (new_low >= new_high || (new_low == low && new_high == high)) {
      continue;
    }
    const bool ascending = rail.get_start_x() <= rail.get_end_x();
    rail.set_start_x(ascending ? new_low : new_high);
    rail.set_end_x(ascending ? new_high : new_low);
    ++trimmed;
  }
  if (trimmed > 0) {
    FPI.resetPGViaAdjustment();
    FPLOG.info(Loc::current(), "Trimmed ", trimmed, " dangling follow-pin rail end(s).");
  }
}

void PDNGenerator::pruneRedundantStripes(const PGModel& pg_model)
{
  Database& database = FPDM.getDatabase();
  auto& segments = database.get_pg_segment_list();
  if (segments.empty()) {
    return;
  }

  const auto& net_idx_map = database.get_pg_net_name_to_idx_map();
  std::set<std::string> dedicated_nets;
  for (const auto& conn : pg_model.get_dedicated_pg_connections()) {
    dedicated_nets.insert(conn.net_name);
  }

  // Collect configured multilayer stripe-mesh adjacencies per (net, layer).
  std::map<std::pair<std::string, std::string>, std::set<std::string>> upper_mesh_layers;
  std::map<std::pair<std::string, std::string>, std::set<std::string>> lower_mesh_layers;
  std::set<std::pair<std::string, std::string>> stripe_net_layers;
  for (const PGSegment& segment : segments) {
    if ((segment.get_type() == PGSegmentType::kStripe || segment.get_type() == PGSegmentType::kRing) && !dedicated_nets.contains(segment.get_net_name())) {
      stripe_net_layers.emplace(segment.get_net_name(), segment.get_layer_name());
    }
  }
  for (const PGLayerPair& pair : FPDM.getConfig().pg_layer_pair_list) {
    RoutingLayer* first_layer = findRoutingLayer(pair.get_first_layer_name());
    RoutingLayer* second_layer = findRoutingLayer(pair.get_second_layer_name());
    if (first_layer == nullptr || second_layer == nullptr || first_layer->get_order() == second_layer->get_order()) {
      continue;
    }
    const std::string& lower_name = first_layer->get_order() < second_layer->get_order() ? first_layer->get_name() : second_layer->get_name();
    const std::string& upper_name = first_layer->get_order() < second_layer->get_order() ? second_layer->get_name() : first_layer->get_name();
    for (const PGNet& net : database.get_pg_net_list()) {
      const std::string& net_name = net.get_name();
      if (dedicated_nets.contains(net_name)) {
        continue;
      }
      if (stripe_net_layers.contains({net_name, upper_name})) {
        upper_mesh_layers[{net_name, lower_name}].insert(upper_name);
      }
      if (stripe_net_layers.contains({net_name, lower_name})) {
        lower_mesh_layers[{net_name, upper_name}].insert(lower_name);
      }
    }
  }

  auto is_basic_candidate = [&](const PGSegment& segment) {
    if (!segment.is_macro_cut_stripe() || !segment.get_generated() || segment.is_rail_repair() || segment.get_type() != PGSegmentType::kStripe) {
      return false;
    }
    if (dedicated_nets.contains(segment.get_net_name()) || !net_idx_map.contains(segment.get_net_name())) {
      return false;
    }
    const std::pair<std::string, std::string> key{segment.get_net_name(), segment.get_layer_name()};
    return upper_mesh_layers.contains(key) || lower_mesh_layers.contains(key);
  };

  std::set<int32_t> candidate_nets;
  std::deque<int32_t> worklist;
  std::vector<bool> in_queue(segments.size(), false);
  for (size_t index = 0; index < segments.size(); ++index) {
    if (is_basic_candidate(segments[index])) {
      candidate_nets.insert(net_idx_map.at(segments[index].get_net_name()));
      worklist.push_back(static_cast<int32_t>(index));
      in_queue[index] = true;
    }
  }
  if (worklist.empty()) {
    return;
  }

  const int32_t bin_size = std::max(1, database.get_micron_dbu() * 10);
  const bool technology_rules = hasTechnologyViaRules();
  PGGeometryIndex segment_geometry(bin_size);
  PGGeometryIndex pin_geometry(bin_size);
  std::vector<bool> net_has_terminals(database.get_pg_net_list().size(), false);
  forEachPlacedPGPin(database, [&](const std::string& layer, const PlanarRect& rect, int32_t net) {
    if (candidate_nets.contains(net)) {
      pin_geometry.add(layer, rect, net);
      if (net >= 0 && static_cast<size_t>(net) < net_has_terminals.size()) {
        net_has_terminals[net] = true;
      }
    }
  });

  const size_t total_segments = segments.size();
  std::vector<std::vector<std::pair<std::string, PlanarRect>>> segment_shapes(total_segments);
  std::vector<std::vector<int32_t>> adj(total_segments);
  std::vector<int32_t> segment_net_id(total_segments, -1);
  for (size_t index = 0; index < total_segments; ++index) {
    PGSegment& segment = segments[index];
    auto net_iter = net_idx_map.find(segment.get_net_name());
    if (net_iter == net_idx_map.end() || !candidate_nets.contains(net_iter->second)) {
      continue;
    }
    const int32_t net = net_iter->second;
    segment_net_id[index] = net;
    if (segment.get_type() == PGSegmentType::kFollowPin || segment.get_type() == PGSegmentType::kIoWire) {
      net_has_terminals[net] = true;
    }
    if (segment.is_line()) {
      segment_shapes[index].emplace_back(segment.get_layer_name(), wireRect(segment));
    } else if (segment.get_type() == PGSegmentType::kVia) {
      for (const auto& shape : viaLayerShapes(segment, technology_rules)) {
        segment_shapes[index].emplace_back(shape.get_layer_name(), shape);
      }
    }
    const int32_t idx = static_cast<int32_t>(index);
    for (const auto& [layer, rect] : segment_shapes[index]) {
      for (int32_t other : segment_geometry.touchingOwners(layer, rect, net)) {
        if (other >= 0 && other != idx) {
          adj[idx].push_back(other);
          adj[other].push_back(idx);
        }
      }
      segment_geometry.add(layer, rect, net, idx);
    }
  }
  for (auto& neighbors : adj) {
    if (neighbors.size() > 1) {
      std::sort(neighbors.begin(), neighbors.end());
      neighbors.erase(std::unique(neighbors.begin(), neighbors.end()), neighbors.end());
    }
  }

  const std::string& supply_bottom_layer = pg_model.get_power_layer_pair().get_first_layer_name();
  const std::string& supply_top_layer = pg_model.get_power_layer_pair().get_second_layer_name();
  const RoutingLayer* supply_top_routing = supply_top_layer.empty() ? nullptr : findRoutingLayer(supply_top_layer);
  const int32_t supply_top_order = supply_top_routing != nullptr ? supply_top_routing->get_order() : -1;

  std::vector<bool> via_touches_supply_top(total_segments, false);
  std::vector<bool> via_is_supply_ref(total_segments, false);
  if (!supply_top_layer.empty()) {
    for (size_t index = 0; index < total_segments; ++index) {
      if (segment_net_id[index] < 0 || segments[index].get_type() != PGSegmentType::kVia) {
        continue;
      }
      bool has_top = false;
      bool has_lower = false;
      bool has_bottom = false;
      for (const auto& [layer, rect] : segment_shapes[index]) {
        if (layer == supply_top_layer) {
          has_top = true;
        } else {
          if (!supply_bottom_layer.empty() && layer == supply_bottom_layer) {
            has_bottom = true;
          }
          const RoutingLayer* rl = findRoutingLayer(layer);
          if (rl != nullptr && supply_top_order >= 0 && rl->get_order() < supply_top_order) {
            has_lower = true;
          }
        }
      }
      via_touches_supply_top[index] = has_top;
      via_is_supply_ref[index] = has_top && (!supply_bottom_layer.empty() ? has_bottom : has_lower);
    }
  }

  auto rects_touch = [](const PlanarRect& first, const PlanarRect& second) {
    const int32_t dx = std::min(first.get_ur_x(), second.get_ur_x()) - std::max(first.get_ll_x(), second.get_ll_x());
    const int32_t dy = std::min(first.get_ur_y(), second.get_ur_y()) - std::max(first.get_ll_y(), second.get_ll_y());
    return dx >= 0 && dy >= 0 && (dx > 0 || dy > 0);
  };

  std::vector<bool> active(total_segments, true);
  std::vector<int32_t> visited_stamp(total_segments, 0);
  std::vector<int32_t> removal_stamp(total_segments, 0);
  std::vector<int32_t> boundary_stamp(total_segments, 0);
  int32_t cur_visit_stamp = 0;
  int32_t cur_removal_stamp = 0;
  int32_t cur_boundary_stamp = 0;
  std::vector<int32_t> bfs_queue;
  bfs_queue.reserve(1024);

  int32_t removed_stripe_count = 0;
  int32_t removed_via_count = 0;

  while (!worklist.empty()) {
    const int32_t idx = worklist.front();
    worklist.pop_front();
    in_queue[idx] = false;
    if (!active[idx]) {
      continue;
    }

    const PGSegment& candidate = segments[idx];
    if (!is_basic_candidate(candidate)) {
      continue;
    }
    const RoutingLayer* candidate_layer = findRoutingLayer(candidate.get_layer_name());
    const int32_t net = segment_net_id[idx];
    if (candidate_layer == nullptr || net < 0) {
      continue;
    }

    const std::pair<std::string, std::string> net_layer_key{candidate.get_net_name(), candidate.get_layer_name()};
    const auto upper_iter = upper_mesh_layers.find(net_layer_key);
    const auto lower_iter = lower_mesh_layers.find(net_layer_key);
    const std::set<std::string> empty_layers;
    const std::set<std::string>& upper_layers = upper_iter != upper_mesh_layers.end() ? upper_iter->second : empty_layers;
    const std::set<std::string>& lower_layers = lower_iter != lower_mesh_layers.end() ? lower_iter->second : empty_layers;
    if (upper_layers.empty() && lower_layers.empty()) {
      continue;
    }

    const PlanarRect candidate_rect = wireRect(candidate);
    if (!pin_geometry.touchingOwners(candidate.get_layer_name(), candidate_rect, net).empty()) {
      continue;
    }

    std::set<int32_t> attached_vias;
    bool has_protected_contact = false;
    for (int32_t neighbor : adj[idx]) {
      if (!active[neighbor]) {
        continue;
      }
      if (segments[neighbor].is_line()) {
        has_protected_contact = true;
        break;
      }
      if (segments[neighbor].get_type() == PGSegmentType::kVia) {
        attached_vias.insert(neighbor);
      } else {
        has_protected_contact = true;
        break;
      }
    }
    if (has_protected_contact) {
      continue;
    }

    std::set<int32_t> upper_targets;
    std::set<int32_t> lower_targets;
    for (int32_t via_idx : attached_vias) {
      const PGSegment& via = segments[via_idx];
      if (!via.get_generated() || via.is_macro_pin_via() || via.is_followpin_via() || segment_shapes[via_idx].empty()) {
        has_protected_contact = true;
        break;
      }
      for (const auto& [shape_layer_name, via_rect] : segment_shapes[via_idx]) {
        if (!pin_geometry.touchingOwners(shape_layer_name, via_rect, net).empty()) {
          has_protected_contact = true;
          break;
        }
        const RoutingLayer* shape_layer = findRoutingLayer(shape_layer_name);
        if (shape_layer == nullptr) {
          has_protected_contact = true;
          break;
        }

        const std::set<int32_t> owners = segment_geometry.touchingOwners(shape_layer_name, via_rect, net);
        if (shape_layer_name == candidate.get_layer_name()) {
          for (int32_t owner : owners) {
            if (owner < 0 || !active[owner] || owner == via_idx || owner == idx) {
              continue;
            }
            if (!attached_vias.contains(owner)) {
              has_protected_contact = true;
              break;
            }
          }
        } else {
          std::vector<int32_t> same_layer_lines;
          std::vector<int32_t> same_layer_vias;
          for (int32_t owner : owners) {
            if (owner < 0 || !active[owner] || owner == via_idx || owner == idx) {
              continue;
            }
            if (segments[owner].is_line()) {
              same_layer_lines.push_back(owner);
            } else if (segments[owner].get_type() == PGSegmentType::kVia) {
              if (!attached_vias.contains(owner)) {
                same_layer_vias.push_back(owner);
              }
            } else {
              has_protected_contact = true;
              break;
            }
          }
          if (has_protected_contact) {
            break;
          }

          const bool is_upper = shape_layer->get_order() > candidate_layer->get_order();
          const std::set<std::string>& allowed_layers = is_upper ? upper_layers : lower_layers;
          std::set<int32_t>& target_set = is_upper ? upper_targets : lower_targets;
          for (int32_t line_owner : same_layer_lines) {
            const PGSegment& connected = segments[line_owner];
            if (connected.get_generated() && connected.get_type() == PGSegmentType::kStripe && !connected.is_rail_repair()
                && allowed_layers.contains(shape_layer_name)) {
              target_set.insert(line_owner);
            } else {
              has_protected_contact = true;
              break;
            }
          }
          if (has_protected_contact) {
            break;
          }

          // Allow incidental opposite-side via-to-via enclosure overlap when
          // the surviving target stripe independently supports the other via.
          for (int32_t other_via : same_layer_vias) {
            bool supported_by_target = false;
            for (int32_t line_owner : same_layer_lines) {
              const PlanarRect target_rect = wireRect(segments[line_owner]);
              for (const auto& [ov_layer, ov_rect] : segment_shapes[other_via]) {
                if (ov_layer == shape_layer_name && rects_touch(target_rect, ov_rect)) {
                  supported_by_target = true;
                  break;
                }
              }
              if (supported_by_target) {
                break;
              }
            }
            if (!supported_by_target) {
              has_protected_contact = true;
              break;
            }
          }
        }
        if (has_protected_contact) {
          break;
        }
      }
      if (has_protected_contact) {
        break;
      }
    }
    if (has_protected_contact) {
      continue;
    }

    // Preserve interlayer couplers bridging both upper and lower mesh layers.
    if (!upper_targets.empty() && !lower_targets.empty()) {
      continue;
    }

    const size_t total_targets = upper_targets.size() + lower_targets.size();
    const bool tier_a = total_targets <= 1;
    const int32_t axial_length = std::abs(candidate.get_end_x() - candidate.get_start_x()) + std::abs(candidate.get_end_y() - candidate.get_start_y());
    const bool is_top_supply = !supply_top_layer.empty() && candidate.get_layer_name() == supply_top_layer && upper_layers.empty();
    const bool tier_b = !tier_a && is_top_supply && axial_length < candidate.get_width() && upper_targets.empty() && lower_targets.size() == 2
                        && (supply_bottom_layer.empty() || std::all_of(lower_targets.begin(), lower_targets.end(), [&](int32_t target) {
                              return segments[target].get_layer_name() == supply_bottom_layer;
                            }));
    if (!tier_a && !tier_b) {
      continue;
    }

    // Mark deletion set D = {idx} U attached_vias and collect surviving boundary B.
    ++cur_removal_stamp;
    removal_stamp[idx] = cur_removal_stamp;
    bool touches_supply_top = !supply_top_layer.empty() && candidate.get_layer_name() == supply_top_layer;
    for (int32_t via_idx : attached_vias) {
      removal_stamp[via_idx] = cur_removal_stamp;
      touches_supply_top |= via_touches_supply_top[via_idx];
    }

    ++cur_boundary_stamp;
    std::vector<int32_t> boundary;
    auto collect_boundary = [&](int32_t removed_vertex) {
      for (int32_t nb : adj[removed_vertex]) {
        if (active[nb] && removal_stamp[nb] != cur_removal_stamp && boundary_stamp[nb] != cur_boundary_stamp) {
          boundary_stamp[nb] = cur_boundary_stamp;
          boundary.push_back(nb);
        }
      }
    };
    collect_boundary(idx);
    for (int32_t via_idx : attached_vias) {
      collect_boundary(via_idx);
    }

    const bool needs_supply_check = touches_supply_top && !boundary.empty() && net_has_terminals[net];

    // Fast path for Tier A when a single surviving target directly supports
    // every boundary vertex and no supply-reference search is required.
    bool safe_to_remove = true;
    if (!boundary.empty()) {
      bool fast_connected = false;
      if (tier_a && !needs_supply_check) {
        if (boundary.size() == 1) {
          fast_connected = true;
        } else if (total_targets == 1) {
          const int32_t target = !upper_targets.empty() ? *upper_targets.begin() : *lower_targets.begin();
          const auto& target_adj = adj[target];
          fast_connected = std::all_of(boundary.begin(), boundary.end(), [&](int32_t b) {
            return b == target || std::binary_search(target_adj.begin(), target_adj.end(), b);
          });
        }
      }

      if (!fast_connected) {
        ++cur_visit_stamp;
        bfs_queue.clear();
        const int32_t start = boundary.front();
        visited_stamp[start] = cur_visit_stamp;
        bfs_queue.push_back(start);

        size_t reached_boundary = 1;
        bool has_supply_stripe = false;
        bool has_supply_via = false;
        auto inspect_supply = [&](int32_t u) {
          if (!needs_supply_check) {
            return;
          }
          if (!has_supply_stripe && (segments[u].get_type() == PGSegmentType::kStripe || segments[u].get_type() == PGSegmentType::kRing)
              && segments[u].get_layer_name() == supply_top_layer) {
            has_supply_stripe = true;
          }
          if (!has_supply_via && via_is_supply_ref[u]) {
            has_supply_via = true;
          }
        };
        inspect_supply(start);

        size_t head = 0;
        while (head < bfs_queue.size()) {
          if (reached_boundary == boundary.size() && (!needs_supply_check || (has_supply_stripe && has_supply_via))) {
            break;
          }
          const int32_t u = bfs_queue[head++];
          for (int32_t v : adj[u]) {
            if (!active[v] || removal_stamp[v] == cur_removal_stamp || visited_stamp[v] == cur_visit_stamp) {
              continue;
            }
            visited_stamp[v] = cur_visit_stamp;
            if (boundary_stamp[v] == cur_boundary_stamp) {
              ++reached_boundary;
            }
            inspect_supply(v);
            bfs_queue.push_back(v);
          }
        }

        safe_to_remove = (reached_boundary == boundary.size()) && (!needs_supply_check || (has_supply_stripe && has_supply_via));
      }
    }

    if (!safe_to_remove) {
      continue;
    }

    active[idx] = false;
    ++removed_stripe_count;
    for (int32_t via_idx : attached_vias) {
      if (active[via_idx]) {
        active[via_idx] = false;
        ++removed_via_count;
      }
    }
    for (int32_t b : boundary) {
      if (active[b] && !in_queue[b] && is_basic_candidate(segments[b])) {
        worklist.push_back(b);
        in_queue[b] = true;
      }
    }
  }

  if (removed_stripe_count == 0) {
    return;
  }

  std::vector<PGSegment> kept_segments;
  kept_segments.reserve(total_segments - removed_stripe_count - removed_via_count);
  for (size_t index = 0; index < total_segments; ++index) {
    if (active[index]) {
      kept_segments.push_back(std::move(segments[index]));
    }
  }
  segments = std::move(kept_segments);
  FPI.resetPGViaAdjustment();
  FPLOG.info(Loc::current(), "Removed ", removed_stripe_count, " redundant macro-cut stripe(s) and ", removed_via_count, " exclusive via(s).");
}

}  // namespace ifp
