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
#include <fstream>
#include <numeric>

#include "DataManager.hpp"
#include "FPInterface.hpp"
#include "Logger.hpp"
#include "Monitor.hpp"
#include "PDNGenerator.hpp"
#include "PGGeometry.hpp"
#include "Utility.hpp"

namespace ifp {

void PDNGenerator::pruneDeadEndStripes()
{
  Monitor monitor;
  FPLOG.info(Loc::current(), "Starting...");
  auto& database = FPDM.getDatabase();
  auto& segments = database.get_pg_segment_list();
  if (segments.empty()) {
    FPLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
    return;
  }

  auto overlaps = [](const PlanarRect& first, const PlanarRect& second) {
    return first.get_ll_x() <= second.get_ur_x() && second.get_ll_x() <= first.get_ur_x() && first.get_ll_y() <= second.get_ur_y()
           && second.get_ll_y() <= first.get_ur_y();
  };

  // PG pin shapes of placed macros/pads.  Standard-cell PG pins are on the
  // lower layers and are irrelevant to a MET4/T4M2/RDL stripe.
  std::map<std::string, std::vector<InstancePinShape>> pin_shapes_by_layer;
  for (auto& instance : database.get_instance_list()) {
    if (!instance.get_placed() || instance.is_delete_instance()) {
      continue;
    }
    auto master_it = database.get_cell_master_map().find(instance.get_master_name());
    if (master_it == database.get_cell_master_map().end()) {
      continue;
    }
    const CellMaster& master = master_it->second;
    if (!instance.get_macro() && !master.get_pad() && !master.get_pad_filler() && !master.get_corner()) {
      continue;
    }
    for (const auto& shape : FPI.getPlacedShapes(instance, master.get_pg_pin_shapes())) {
      pin_shapes_by_layer[shape.get_layer_name()].push_back(shape);
    }
  }

  std::map<std::pair<std::string, std::string>, std::vector<size_t>> lines_by_net_layer;
  for (size_t index = 0; index < segments.size(); ++index) {
    if (segments[index].is_line()) {
      lines_by_net_layer[{segments[index].get_net_name(), segments[index].get_layer_name()}].push_back(index);
    }
  }

  const int32_t dbu = std::max(1, database.get_micron_dbu());
  const int64_t max_dead_end_length = static_cast<int64_t>(10) * dbu;
  std::vector<bool> remove(segments.size(), false);
  std::ofstream report;
  const Config& config = FPDM.getConfig();
  if (!config.pg_temp_directory_path.empty()) {
    report.open(config.pg_temp_directory_path + "/dead_end_stripes.rpt");
    report << "net layer direction fixed_coord begin end length\n";
  }

  int32_t pruned = 0;
  for (size_t index = 0; index < segments.size(); ++index) {
    const PGSegment& stripe = segments[index];
    if (stripe.get_type() != PGSegmentType::kStripe) {
      continue;
    }
    const bool horizontal = stripe.is_horizontal();
    const int32_t begin = horizontal ? stripe.get_start_x() : stripe.get_start_y();
    const int32_t end = horizontal ? stripe.get_end_x() : stripe.get_end_y();
    const int64_t length = std::abs(static_cast<int64_t>(end) - begin);
    if (length >= max_dead_end_length) {
      continue;
    }

    const PlanarRect stripe_rect = wireRect(stripe);
    bool has_contact = false;
    auto pin_iter = pin_shapes_by_layer.find(stripe.get_layer_name());
    if (pin_iter != pin_shapes_by_layer.end()) {
      for (const auto& shape : pin_iter->second) {
        if (overlaps(stripe_rect, shape)) {
          has_contact = true;
          break;
        }
      }
    }
    if (!has_contact) {
      auto line_iter = lines_by_net_layer.find({stripe.get_net_name(), stripe.get_layer_name()});
      if (line_iter != lines_by_net_layer.end()) {
        for (size_t other_index : line_iter->second) {
          if (other_index == index) {
            continue;
          }
          if (overlaps(stripe_rect, wireRect(segments[other_index]))) {
            has_contact = true;
            break;
          }
        }
      }
    }
    if (!has_contact) {
      for (const auto& layer_pair : config.pg_layer_pair_list) {
        std::string other_layer;
        if (layer_pair.get_first_layer_name() == stripe.get_layer_name()) {
          other_layer = layer_pair.get_second_layer_name();
        } else if (layer_pair.get_second_layer_name() == stripe.get_layer_name()) {
          other_layer = layer_pair.get_first_layer_name();
        } else {
          continue;
        }
        auto other_iter = lines_by_net_layer.find({stripe.get_net_name(), other_layer});
        if (other_iter == lines_by_net_layer.end()) {
          continue;
        }
        for (size_t other_index : other_iter->second) {
          if (overlaps(stripe_rect, wireRect(segments[other_index]))) {
            has_contact = true;
            break;
          }
        }
        if (has_contact) {
          break;
        }
      }
    }
    if (has_contact) {
      continue;
    }

    remove[index] = true;
    ++pruned;
    if (report) {
      report << stripe.get_net_name() << ' ' << stripe.get_layer_name() << ' ' << (horizontal ? "H" : "V") << ' '
             << (horizontal ? stripe.get_start_y() : stripe.get_start_x()) << ' ' << begin << ' ' << end << ' ' << length << '\n';
    }
  }

  if (pruned == 0) {
    FPLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
    return;
  }
  std::vector<PGSegment> kept;
  kept.reserve(segments.size() - pruned);
  for (size_t index = 0; index < segments.size(); ++index) {
    if (!remove[index]) {
      kept.push_back(std::move(segments[index]));
    }
  }
  segments = std::move(kept);
  FPLOG.info(Loc::current(), "Pruned ", pruned, " dead-end stripe segment(s) without a pin or same-layer connection.");
  FPLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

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
      const PlanarRect halo = getMacroPGBlockageRect(*instance, stripe_spacing);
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
      FPLOG.warn(Loc::current(), "PG stripe has no physical contact; retained on '", segments[candidate.index].get_net_name(), "'.");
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

}  // namespace ifp
