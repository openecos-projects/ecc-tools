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
#include "PDNGenerator.hpp"
#include "ReplayCapture.hpp"
#include <array>
#include <cmath>
#include <fnmatch.h>
#include <numeric>
#include <optional>
#include <queue>

#include "DataManager.hpp"
#include "FPInterface.hpp"
#include "Logger.hpp"
#include "Monitor.hpp"
#include "PGGeometry.hpp"
#include "Utility.hpp"

namespace ifp {

namespace {

struct ManhattanPathCandidate
{
  PlanarCoord bend;
  bool horizontal_first = true;
};

std::array<ManhattanPathCandidate, 2> makeManhattanPathCandidates(const PlanarCoord& start, const PlanarCoord& end)
{
  return {{{PlanarCoord(end.get_x(), start.get_y()), true}, {PlanarCoord(start.get_x(), end.get_y()), false}}};
}

}  // namespace

// public

void PDNGenerator::initInst()
{
  if (_pg_instance == nullptr) {
    _pg_instance = new PDNGenerator();
  }
}

PDNGenerator& PDNGenerator::getInst()
{
  if (_pg_instance == nullptr) {
    FPLOG.error(Loc::current(), "The instance not initialized!");
  }
  return *_pg_instance;
}

void PDNGenerator::destroyInst()
{
  if (_pg_instance != nullptr) {
    delete _pg_instance;
    _pg_instance = nullptr;
  }
}

// function

void PDNGenerator::generate()
{
  Monitor monitor;
  FPLOG.info(Loc::current(), "Starting...");

  _placed_macro_list.clear();
  _macro_top_layer_order.clear();
  _rejected_via_count = 0;
  _grown_via_counts.clear();
  for (Instance& instance : FPDM.getDatabase().get_instance_list()) {
    if (instance.get_macro() && instance.get_placed()) {
      _placed_macro_list.push_back(&instance);
    }
  }

  PGModel pg_model;
  generatePDN(pg_model);
  if (_rejected_via_count != 0) {
    FPLOG.warn(Loc::current(), "Rejected ", _rejected_via_count, " PG via candidates without a complete legal stack.");
  }
  for (const auto& [layers, count] : _grown_via_counts) {
    FPLOG.warn(Loc::current(), "Enlarged ", count, " PG via(s) between ", layers.first, " and ", layers.second,
               " beyond the stripe overlap; check the stripe width against the via rule.");
  }
  outputPowerLocation(pg_model);

  FPLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

void PDNGenerator::generatePDN(PGModel& pg_model)
{
  buildPGNet(pg_model);
  buildRail(pg_model);
  captureReplay("rails", "PDN");
  buildStripe(pg_model);
  addUncoveredEdgeStripes(pg_model);
  alignStripeSegmentList();
  captureReplay("stripes", "PDN");
  initPowerLayerPair(pg_model);
  pruneDeadEndStripes();
  buildLayerConnect(pg_model);
  buildMacroConnect(pg_model);
  // Repair needs the full mesh span; IO routing needs the trimmed endpoints.
  repairPGConnectivity(pg_model);
  trimStripeEnds();
  buildIOCoreConnect(pg_model);
  mergeIoWireSegmentList();
  // The first pass keeps core-boundary ends for possible IO connections.
  // Now that the IO wires exist, trim every unused stripe tail in one final
  // pass; real contacts (including IO wires and vias) are preserved.
  trimStripeEnds(false, "stripe_trim_after_io.rpt");
  mergeOverlappingViaStacks();
  trimDanglingFollowPins();
  pruneUnneededMacroGapStripes(pg_model);
  validatePGConnectivity(pg_model);
}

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
    return first.get_ll_x() <= second.get_ur_x() && second.get_ll_x() <= first.get_ur_x()
           && first.get_ll_y() <= second.get_ur_y() && second.get_ll_y() <= first.get_ur_y();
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
  struct Candidate {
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
  struct IoExtent {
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
                                 || std::find(config.pg_io_core_connect.pin_layers.begin(),
                                              config.pg_io_core_connect.pin_layers.end(),
                                              stripe.get_layer_name())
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
          if (stripe.get_ll_y() - core.get_ll_y() <= perimeter_band) protect_parallel_io_span(bottom_io_extents);
          if (core.get_ur_y() - stripe.get_ur_y() <= perimeter_band) protect_parallel_io_span(top_io_extents);
        } else {
          if (stripe.get_ll_x() - core.get_ll_x() <= perimeter_band) protect_parallel_io_span(left_io_extents);
          if (core.get_ur_x() - stripe.get_ur_x() <= perimeter_band) protect_parallel_io_span(right_io_extents);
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
      by_coord[{stripe.get_net_name(), stripe.get_layer_name(), horizontal}][horizontal ? stripe.get_start_y() : stripe.get_start_x()]
          .push_back(candidates.size());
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
      if (FPDM.getConfig().pg_io_core_connect.enabled && instance.get_io_cell_net_name() == net.get_name()
          && instance.get_io_cell_pin_name() == pin_name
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
          contact(net.get_name(), port.get_layer_name(),
                  PlanarRect(port.get_ll_x() + x, port.get_ll_y() + y, port.get_ur_x() + x, port.get_ur_y() + y),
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
             << (horizontal ? stripe.get_start_y() : stripe.get_start_x()) << ' '
             << begin << ' ' << end << ' ' << new_begin << ' ' << new_end << '\n';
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

void PDNGenerator::trimDanglingFollowPins()
{
  Database& database = FPDM.getDatabase();
  std::vector<PGSegment>& segments = database.get_pg_segment_list();
  const int32_t grid = std::max(1, database.get_manufacture_grid());

  using LayerRectMap = std::map<std::string, std::vector<PlanarRect>>;
  std::map<std::string, LayerRectMap> pin_rects;
  std::map<std::string, const PGNet*> pg_nets;
  for (const PGNet& pg_net : database.get_pg_net_list()) {
    pg_nets[pg_net.get_name()] = &pg_net;
    for (const auto& [instance_name, pin_name] : pg_net.get_instance_pins()) {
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
        continue;
      }
      std::vector<InstancePinShape> pin_shapes;
      for (const auto& shape : master_iter->second.get_pg_pin_shapes()) {
        if (shape.get_pin_name() == pin_name) {
          pin_shapes.push_back(shape);
        }
      }
      for (const auto& shape : FPI.getPlacedShapes(instance, pin_shapes)) {
        pin_rects[pg_net.get_name()][shape.get_layer_name()].emplace_back(shape.get_ll_x(), shape.get_ll_y(), shape.get_ur_x(), shape.get_ur_y());
      }
    }
  }

  std::map<std::string, LayerRectMap> via_rects;
  for (PGSegment& via : segments) {
    if (via.get_type() != PGSegmentType::kVia || !via.get_generated() || via.get_via_width() <= 0 || via.get_via_height() <= 0) {
      continue;
    }
    const auto shapes = FPI.getPGViaShapes(via);
    if (!shapes.empty()) {
      for (const auto& shape : shapes) {
        if (!shape.get_layer_name().empty()) {
          via_rects[via.get_net_name()][shape.get_layer_name()].emplace_back(shape.get_ll_x(), shape.get_ll_y(), shape.get_ur_x(), shape.get_ur_y());
        }
      }
      continue;
    }
    const int32_t half_width = via.get_via_width() / 2;
    const int32_t half_height = via.get_via_height() / 2;
    const PlanarRect via_rect(via.get_start_x() - half_width, via.get_start_y() - half_height, via.get_start_x() + half_width,
                              via.get_start_y() + half_height);
    for (const std::string* layer_name : {&via.get_bottom_layer_name(), &via.get_top_layer_name()}) {
      if (!layer_name->empty()) {
        via_rects[via.get_net_name()][*layer_name].push_back(via_rect);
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
    auto add_connection_interval = [&](int32_t first, int32_t second) {
      connection_low = std::min(connection_low, std::min(first, second));
      connection_high = std::max(connection_high, std::max(first, second));
    };
    auto add_rect_connection = [&](const PlanarRect& rect) {
      const int32_t overlap_x = std::min(rail_rect.get_ur_x(), rect.get_ur_x()) - std::max(rail_rect.get_ll_x(), rect.get_ll_x());
      const int32_t overlap_y = std::min(rail_rect.get_ur_y(), rect.get_ur_y()) - std::max(rail_rect.get_ll_y(), rect.get_ll_y());
      if (overlap_x >= 0 && overlap_y >= 0) {
        add_connection_interval(rect.get_ll_x(), rect.get_ur_x());
      }
    };

    auto pin_iter = pin_rects.find(rail.get_net_name());
    if (pin_iter != pin_rects.end()) {
      auto layer_iter = pin_iter->second.find(rail.get_layer_name());
      if (layer_iter != pin_iter->second.end()) {
        for (const PlanarRect& rect : layer_iter->second) {
          add_rect_connection(rect);
        }
      }
    }
    auto via_iter = via_rects.find(rail.get_net_name());
    if (via_iter != via_rects.end()) {
      auto layer_iter = via_iter->second.find(rail.get_layer_name());
      if (layer_iter != via_iter->second.end()) {
        for (const PlanarRect& rect : layer_iter->second) {
          add_rect_connection(rect);
        }
      }
    }
    for (size_t other_index = 0; other_index < segments.size(); ++other_index) {
      if (other_index == index) {
        continue;
      }
      const PGSegment& other = segments[other_index];
      if (!other.is_line() || other.get_net_name() != rail.get_net_name() || other.get_layer_name() != rail.get_layer_name()) {
        continue;
      }
      add_rect_connection(wireRect(other));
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

void PDNGenerator::pruneUnneededMacroGapStripes(PGModel& pg_model)
{
  Database& database = FPDM.getDatabase();
  auto& segments = database.get_pg_segment_list();
  if (segments.empty()) {
    return;
  }

  const int32_t bin_size = std::max(1, database.get_micron_dbu() * 64);
  PGGeometryIndex segment_geometry(bin_size);
  PGGeometryIndex pin_geometry(bin_size);
  std::vector<std::vector<std::pair<std::string, PlanarRect>>> segment_shapes(segments.size());
  for (size_t index = 0; index < segments.size(); ++index) {
    PGSegment& segment = segments[index];
    auto net_iter = database.get_pg_net_name_to_idx_map().find(segment.get_net_name());
    if (net_iter == database.get_pg_net_name_to_idx_map().end()) {
      continue;
    }
    const int32_t net = net_iter->second;
    if (segment.is_line()) {
      segment_shapes[index].emplace_back(segment.get_layer_name(), wireRect(segment));
    } else if (segment.get_type() == PGSegmentType::kVia) {
      for (const auto& shape : FPI.getPGViaShapes(segment)) {
        segment_shapes[index].emplace_back(shape.get_layer_name(), PlanarRect(shape.get_ll_x(), shape.get_ll_y(), shape.get_ur_x(), shape.get_ur_y()));
      }
      if (segment_shapes[index].empty() && segment.get_via_width() > 0 && segment.get_via_height() > 0) {
        const int32_t half_width = segment.get_via_width() / 2;
        const int32_t half_height = segment.get_via_height() / 2;
        const PlanarRect via_rect(segment.get_start_x() - half_width, segment.get_start_y() - half_height,
                                  segment.get_start_x() + half_width, segment.get_start_y() + half_height);
        segment_shapes[index].emplace_back(segment.get_bottom_layer_name(), via_rect);
        segment_shapes[index].emplace_back(segment.get_top_layer_name(), via_rect);
      }
    }
    for (const auto& [layer, rect] : segment_shapes[index]) {
      segment_geometry.add(layer, rect, net, static_cast<int32_t>(index));
    }
  }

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
            pin_geometry.add(shape.get_layer_name(), shape, net_index);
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
          pin_geometry.add(shape.get_layer_name(), shape, net_index);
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
          pin_geometry.add(port.get_layer_name(), rect, net_index);
        }
      } else {
        for (const auto& port : pin.get_port_list()) {
          pin_geometry.add(port.get_layer_name(), port, net_index);
        }
      }
    }
  }

  std::map<std::pair<std::string, std::string>, std::set<std::string>> upper_mesh_layers_by_net_and_layer;
  for (const PGLayerPair& pair : FPDM.getConfig().pg_layer_pair_list) {
    RoutingLayer* first_layer = findRoutingLayer(pair.get_first_layer_name());
    RoutingLayer* second_layer = findRoutingLayer(pair.get_second_layer_name());
    if (first_layer == nullptr || second_layer == nullptr || first_layer->get_order() == second_layer->get_order()) {
      continue;
    }
    const std::string& lower_name = first_layer->get_order() < second_layer->get_order() ? first_layer->get_name() : second_layer->get_name();
    const std::string& upper_name = first_layer->get_order() < second_layer->get_order() ? second_layer->get_name() : first_layer->get_name();
    const bool configured_stripe = std::any_of(FPDM.getConfig().pg_stripe_list.begin(), FPDM.getConfig().pg_stripe_list.end(),
                                               [&](const PGStripe& stripe) { return stripe.get_layer_name() == upper_name; });
    if (!configured_stripe) {
      continue;
    }
    for (const PGSegment& segment : segments) {
      if (segment.get_type() == PGSegmentType::kStripe && segment.get_layer_name() == upper_name) {
        upper_mesh_layers_by_net_and_layer[{segment.get_net_name(), lower_name}].insert(upper_name);
      }
    }
  }

  auto get_upper_mesh_layers = [&](const PGSegment& candidate) {
    auto layer_iter = upper_mesh_layers_by_net_and_layer.find({candidate.get_net_name(), candidate.get_layer_name()});
    if (layer_iter == upper_mesh_layers_by_net_and_layer.end()) {
      return std::set<std::string>{};
    }
    return layer_iter->second;
  };

  std::vector<bool> remove_segment(segments.size(), false);
  std::set<int32_t> removed_power_vias;
  int32_t removed_stripe_count = 0;
  int32_t removed_via_count = 0;
  for (size_t index = 0; index < segments.size(); ++index) {
    const PGSegment& candidate = segments[index];
    if (!candidate.is_macro_gap_stripe() || !candidate.get_generated() || candidate.is_rail_repair() || candidate.get_type() != PGSegmentType::kStripe) {
      continue;
    }
    const std::set<std::string> upper_layers = get_upper_mesh_layers(candidate);
    if (upper_layers.empty()) {
      continue;
    }
    auto net_iter = database.get_pg_net_name_to_idx_map().find(candidate.get_net_name());
    RoutingLayer* candidate_layer = findRoutingLayer(candidate.get_layer_name());
    if (net_iter == database.get_pg_net_name_to_idx_map().end() || candidate_layer == nullptr) {
      continue;
    }
    const int32_t net = net_iter->second;
    const PlanarRect candidate_rect = wireRect(candidate);
    if (!pin_geometry.touchingOwners(candidate.get_layer_name(), candidate_rect, net).empty()) {
      continue;
    }

    std::set<int32_t> attached_vias;
    bool has_external_contact = false;
    for (int32_t owner : segment_geometry.touchingOwners(candidate.get_layer_name(), candidate_rect, net)) {
      if (owner < 0 || static_cast<size_t>(owner) == index || static_cast<size_t>(owner) >= segments.size()) {
        continue;
      }
      if (segments[owner].is_line()) {
        has_external_contact = true;
      } else if (segments[owner].get_type() == PGSegmentType::kVia) {
        attached_vias.insert(owner);
      }
    }
    if (has_external_contact) {
      continue;
    }

    std::set<int32_t> upper_stripes;
    for (int32_t via_index : attached_vias) {
      const PGSegment& via = segments[via_index];
      if (!via.get_generated()) {
        has_external_contact = true;
        break;
      }
      for (const auto& [layer_name, via_rect] : segment_shapes[via_index]) {
        if (!pin_geometry.touchingOwners(layer_name, via_rect, net).empty()) {
          has_external_contact = true;
          break;
        }
        RoutingLayer* via_layer = findRoutingLayer(layer_name);
        if (via_layer == nullptr) {
          has_external_contact = true;
          break;
        }
        if (via_layer->get_order() < candidate_layer->get_order()) {
          has_external_contact = true;
          break;
        }
        const std::set<int32_t> connected_owners = segment_geometry.touchingOwners(layer_name, via_rect, net);
        if (layer_name == candidate.get_layer_name()) {
          for (int32_t owner : connected_owners) {
            if (owner >= 0 && owner != via_index && static_cast<size_t>(owner) != index) {
              has_external_contact = true;
              break;
            }
          }
        } else if (via_layer->get_order() > candidate_layer->get_order()) {
          for (int32_t owner : connected_owners) {
            if (owner < 0 || owner == via_index || static_cast<size_t>(owner) >= segments.size()) {
              continue;
            }
            const PGSegment& connected = segments[owner];
            if (connected.is_line() && upper_layers.contains(layer_name) && connected.get_type() == PGSegmentType::kStripe
                && !connected.is_rail_repair()) {
              upper_stripes.insert(owner);
            } else {
              has_external_contact = true;
              break;
            }
          }
        }
        if (has_external_contact) {
          break;
        }
      }
      if (has_external_contact) {
        break;
      }
    }
    if (has_external_contact || upper_stripes.size() > 1) {
      continue;
    }

    remove_segment[index] = true;
    ++removed_stripe_count;
    for (int32_t via_index : attached_vias) {
      if (!remove_segment[via_index]) {
        remove_segment[via_index] = true;
        ++removed_via_count;
      }
      const PGSegment& via = segments[via_index];
      const PGLayerPair& power_pair = pg_model.get_power_layer_pair();
      if (via.get_bottom_layer_name() == power_pair.get_first_layer_name() && via.get_top_layer_name() == power_pair.get_second_layer_name()) {
        removed_power_vias.insert(via_index);
      }
    }
  }

  if (removed_stripe_count == 0) {
    return;
  }

  auto is_mesh_crossing = [&](size_t via_index, bool skip_removed) {
    const PGSegment& via = segments[via_index];
    const PGLayerPair& power_pair = pg_model.get_power_layer_pair();
    if (via.get_type() != PGSegmentType::kVia || via.get_bottom_layer_name() != power_pair.get_first_layer_name()
        || via.get_top_layer_name() != power_pair.get_second_layer_name()) {
      return false;
    }
    auto net_iter = database.get_pg_net_name_to_idx_map().find(via.get_net_name());
    if (net_iter == database.get_pg_net_name_to_idx_map().end()) {
      return false;
    }
    bool touches_bottom_stripe = false;
    bool touches_top_stripe = false;
    for (const auto& [layer_name, via_rect] : segment_shapes[via_index]) {
      if (layer_name != power_pair.get_first_layer_name() && layer_name != power_pair.get_second_layer_name()) {
        continue;
      }
      for (int32_t owner : segment_geometry.touchingOwners(layer_name, via_rect, net_iter->second)) {
        if (owner < 0 || static_cast<size_t>(owner) == via_index || static_cast<size_t>(owner) >= segments.size()
            || (skip_removed && remove_segment[owner])) {
          continue;
        }
        if (segments[owner].get_type() != PGSegmentType::kStripe) {
          continue;
        }
        if (layer_name == power_pair.get_first_layer_name()) {
          touches_bottom_stripe = true;
        } else {
          touches_top_stripe = true;
        }
      }
    }
    return touches_bottom_stripe && touches_top_stripe;
  };

  std::set<std::pair<std::string, std::pair<int32_t, int32_t>>> removed_mesh_points;
  for (int32_t via_index : removed_power_vias) {
    if (is_mesh_crossing(via_index, false)) {
      const PGSegment& via = segments[via_index];
      removed_mesh_points.insert({via.get_net_name(), {via.get_start_x(), via.get_start_y()}});
    }
  }

  auto& power_coords = pg_model.get_power_net_coord_map();
  for (const auto& [net_name, coord] : removed_mesh_points) {
    bool crossing_remains = false;
    for (size_t index = 0; index < segments.size(); ++index) {
      const PGSegment& segment = segments[index];
      if (remove_segment[index] || segment.get_type() != PGSegmentType::kVia || segment.get_net_name() != net_name || segment.get_start_x() != coord.first
          || segment.get_start_y() != coord.second) {
        continue;
      }
      if (is_mesh_crossing(index, true)) {
        crossing_remains = true;
        break;
      }
    }
    if (!crossing_remains) {
      auto net_coords = power_coords.find(net_name);
      if (net_coords != power_coords.end()) {
        net_coords->second.erase(coord);
      }
    }
  }

  std::vector<PGSegment> kept_segments;
  kept_segments.reserve(segments.size() - removed_stripe_count - removed_via_count);
  for (size_t index = 0; index < segments.size(); ++index) {
    if (!remove_segment[index]) {
      kept_segments.push_back(std::move(segments[index]));
    }
  }
  segments = std::move(kept_segments);
  FPI.resetPGViaAdjustment();
  FPLOG.info(Loc::current(), "Removed ", removed_stripe_count, " unneeded macro-gap stripe(s) and ", removed_via_count, " exclusive via(s).");
}

void PDNGenerator::buildPGNet(PGModel& pg_model)
{
  Monitor monitor;
  FPLOG.info(Loc::current(), "Starting...");

  Database& database = FPDM.getDatabase();
  Config& config = FPDM.getConfig();
  database.get_pg_net_list().clear();
  database.get_pg_net_name_to_idx_map().clear();
  for (PGGlobalConnect& pg_connect : FPDM.getConfig().pg_connect_list) {
    if (pg_connect.get_net_name().empty() || pg_connect.get_pin_name().empty() || pg_connect.get_net_type() == PGNetType::kNone) {
      FPLOG.error(Loc::current(), "PG connection requires a net, terminal and POWER/GROUND type.");
    }
    std::map<std::string, int32_t>::iterator pg_net_iter = database.get_pg_net_name_to_idx_map().find(pg_connect.get_net_name());
    if (pg_net_iter == database.get_pg_net_name_to_idx_map().end()) {
      PGNet pg_net;
      pg_net.set_name(pg_connect.get_net_name());
      pg_net.set_type(pg_connect.get_net_type());
      int32_t pg_net_idx = static_cast<int32_t>(database.get_pg_net_list().size());
      database.get_pg_net_list().push_back(pg_net);
      database.get_pg_net_name_to_idx_map()[pg_connect.get_net_name()] = pg_net_idx;
    }
    PGNet& pg_net = getPGNet(pg_connect.get_net_name());
    if (pg_net.get_type() != pg_connect.get_net_type()) {
      FPLOG.error(Loc::current(), "Conflicting POWER/GROUND types for '", pg_net.get_name(), "'.");
    }
  }

  using Terminal = std::pair<std::string, std::string>;
  std::map<Terminal, std::string> bindings;
  auto bind = [&](const Instance& instance, const std::string& pin_name, const std::string& net_name) {
    if (instance.is_delete_instance()) {
      return;
    }
    auto master = database.get_cell_master_map().find(instance.get_master_name());
    if (master != database.get_cell_master_map().end()) {
      auto pin_type = master->second.get_pg_pin_types().find(pin_name);
      if (pin_type == master->second.get_pg_pin_types().end() || pin_type->second != getPGNet(net_name).get_type()) {
        FPLOG.error(Loc::current(), "PG type mismatch or missing terminal '", instance.get_name(), "/", pin_name, "' on '", net_name, "'.");
      }
    }
    auto [iter, inserted] = bindings.emplace(Terminal{instance.get_name(), pin_name}, net_name);
    if (!inserted && iter->second != net_name) {
      FPLOG.error(Loc::current(), "Conflicting PG nets '", iter->second, "' and '", net_name, "' for '", instance.get_name(), "/", pin_name, "'.");
    }
  };

  // Import explicit netlist connections before applying global rules.
  for (Net& net : database.get_net_list()) {
    if (!database.get_pg_net_name_to_idx_map().contains(net.get_name())) {
      continue;
    }
    PGNet& pg_net = getPGNet(net.get_name());
    net.set_pdn(true);
    net.set_power(pg_net.get_type() == PGNetType::kPower);
    net.set_ground(pg_net.get_type() == PGNetType::kGround);
    for (const NetPin& pin : net.get_net_pin_list()) {
      if (pin.get_io()) {
        pg_net.add_io_pin(pin.get_pin_name(), IOPinDirection::kInOut);
      } else {
        auto instance = database.get_instance_name_to_idx_map().find(pin.get_instance_name());
        if (instance == database.get_instance_name_to_idx_map().end()) {
          FPLOG.error(Loc::current(), "Unknown instance '", pin.get_instance_name(), "' on PG net '", net.get_name(), "'.");
        }
        bind(database.get_instance_list()[instance->second], pin.get_pin_name(), net.get_name());
      }
    }
  }
  std::map<std::string, std::vector<const PGGlobalConnect*>> rules_by_pin;
  for (const PGGlobalConnect& rule : config.pg_connect_list) {
    rules_by_pin[rule.get_pin_name()].push_back(&rule);
  }
  auto matches = [](const std::string& pattern, const std::string& value) {
    return pattern == "*" || fnmatch(pattern.c_str(), value.c_str(), 0) == 0;
  };
  for (const Instance& instance : database.get_instance_list()) {
    if (instance.is_delete_instance()) {
      continue;
    }
    if (!instance.get_io_cell_net_name().empty()) {
      if (!database.get_pg_net_name_to_idx_map().contains(instance.get_io_cell_net_name())) {
        FPLOG.error(Loc::current(), "Generated supply cell '", instance.get_name(), "' uses undeclared PG net '", instance.get_io_cell_net_name(), "'.");
      }
      bind(instance, instance.get_io_cell_pin_name(), instance.get_io_cell_net_name());
    }
    auto master_iter = database.get_cell_master_map().find(instance.get_master_name());
    if (master_iter == database.get_cell_master_map().end()) {
      for (const auto& pin_shape : instance.get_pin_shape_list()) {
        auto rule_iter = rules_by_pin.find(pin_shape.get_pin_name());
        if (rule_iter == rules_by_pin.end()) {
          continue;
        }
        for (const PGGlobalConnect* rule : rule_iter->second) {
          if (matches(rule->get_instance_pattern(), instance.get_name()) && matches(rule->get_master_pattern(), instance.get_master_name())) {
            bind(instance, pin_shape.get_pin_name(), rule->get_net_name());
          }
        }
      }
      continue;
    }
    const auto& pin_types = master_iter->second.get_pg_pin_types();
    for (const auto& pin_entry : pin_types) {
      const std::string& pin_name = pin_entry.first;
      auto rule_iter = rules_by_pin.find(pin_name);
      if (rule_iter == rules_by_pin.end()) {
        continue;
      }
      for (const PGGlobalConnect* rule : rule_iter->second) {
        if (matches(rule->get_instance_pattern(), instance.get_name()) && matches(rule->get_master_pattern(), instance.get_master_name())) {
          bind(instance, pin_name, rule->get_net_name());
        }
      }
    }
  }
  for (const auto& [terminal, net_name] : bindings) {
    getPGNet(net_name).add_instance_pin(terminal.first, terminal.second);
  }
  for (const PGGlobalConnect& rule : config.pg_connect_list) {
    // Scoped rules stay explicit, so DEF reimport cannot widen their domain.
    if (rule.get_instance_pattern() == "*" && rule.get_master_pattern() == "*") {
      auto& names = getPGNet(rule.get_net_name()).get_instance_pin_name_list();
      if (std::find(names.begin(), names.end(), rule.get_pin_name()) == names.end()) {
        names.push_back(rule.get_pin_name());
      }
    }
  }
  auto core_net = [&](const std::string& requested, PGNetType type) {
    if (!requested.empty()) {
      if (!database.get_pg_net_name_to_idx_map().contains(requested) || getPGNet(requested).get_type() != type) {
        FPLOG.error(Loc::current(), "Invalid core PG net '", requested, "'.");
      }
      return requested;
    }
    std::string result;
    for (const PGNet& net : database.get_pg_net_list()) {
      if (net.get_type() == type) {
        if (!result.empty() && (!config.pg_rail_list.empty() || !config.pg_stripe_list.empty())) {
          FPLOG.error(Loc::current(), "Multiple PG domains require explicit core_power_net and core_ground_net.");
        }
        result = net.get_name();
      }
    }
    return result;
  };
  pg_model.set_default_power_net_name(core_net(config.core_power_net, PGNetType::kPower));
  pg_model.set_default_ground_net_name(core_net(config.core_ground_net, PGNetType::kGround));
  if ((!config.pg_rail_list.empty() || !config.pg_stripe_list.empty())
      && (pg_model.get_default_power_net_name().empty() || pg_model.get_default_ground_net_name().empty())) {
    FPLOG.error(Loc::current(), "Rails and stripes require both core POWER and GROUND nets.");
  }
  resolveIOCoreConnectDefaults(pg_model);
  if (config.pg_io_core_connect.enabled) {
    for (const auto& net_name : config.pg_io_core_connect.nets) {
      auto net_it = database.get_pg_net_name_to_idx_map().find(net_name);
      if (net_it == database.get_pg_net_name_to_idx_map().end()) {
        FPLOG.error(Loc::current(), "io_core_connect refers to undeclared PG net '", net_name, "'.");
      }
      if (net_name != pg_model.get_default_power_net_name() && net_name != pg_model.get_default_ground_net_name()) {
        FPLOG.error(Loc::current(), "io_core_connect net '", net_name, "' is not the resolved core POWER/GROUND net.");
      }
    }
    for (const auto& layer_name : config.pg_io_core_connect.pin_layers) {
      if (findRoutingLayer(layer_name) == nullptr) {
        FPLOG.error(Loc::current(), "io_core_connect refers to unknown pin layer '", layer_name, "'.");
      }
    }
  }
  for (const auto& net_name : config.pg_required_net_list) {
    if (!database.get_pg_net_name_to_idx_map().contains(net_name)) {
      FPLOG.error(Loc::current(), "required_nets refers to undeclared PG net '", net_name, "'.");
    }
  }
  FPLOG.info(Loc::current(), "Resolved ", bindings.size(), " instance PG terminals on ", database.get_pg_net_list().size(), " nets.");

  FPLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

void PDNGenerator::resolveIOCoreConnectDefaults(PGModel& pg_model)
{
  auto& config = FPDM.getConfig();
  if (!config.pg_io_core_connect.enabled) {
    return;
  }

  auto& options = config.pg_io_core_connect;
  if (options.nets.empty()) {
    const auto& power_net = pg_model.get_default_power_net_name();
    const auto& ground_net = pg_model.get_default_ground_net_name();
    if (power_net.empty() || ground_net.empty()) {
      FPLOG.error(Loc::current(), "io_core_connect requires resolvable core POWER and GROUND nets when 'nets' is omitted.");
    }
    options.nets.push_back(power_net);
    if (ground_net != power_net) {
      options.nets.push_back(ground_net);
    }
  }

  if (config.pg_required_net_list.empty()) {
    config.pg_required_net_list = options.nets;
  }
}

PGNet& PDNGenerator::getPGNet(std::string net_name)
{
  Database& database = FPDM.getDatabase();
  return database.get_pg_net_list()[database.get_pg_net_name_to_idx_map()[net_name]];
}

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

    for (Row& row : database.get_row_list()) {
      std::string bottom_net_name = row.get_orient() == PlacementOrientation::kN || row.get_orient() == PlacementOrientation::kFN
                                        ? pg_model.get_default_ground_net_name()
                                        : pg_model.get_default_power_net_name();
      addLineSegment(bottom_net_name, routing_layer->get_name(), PGSegmentType::kFollowPin, width, row.get_ll_x(), row.get_y(), row.get_ur_x(), row.get_y());
    }

    for (Row& row : database.get_row_list()) {
      std::string top_net_name = row.get_orient() == PlacementOrientation::kN || row.get_orient() == PlacementOrientation::kFN
                                     ? pg_model.get_default_power_net_name()
                                     : pg_model.get_default_ground_net_name();
      std::vector<std::pair<int32_t, int32_t>> covered_interval_list;
      for (PGSegment& pg_segment : database.get_pg_segment_list()) {
        if (pg_segment.get_type() != PGSegmentType::kFollowPin || !pg_segment.is_horizontal() || pg_segment.get_layer_name() != routing_layer->get_name()
            || pg_segment.get_net_name() != top_net_name || pg_segment.get_start_y() != row.get_ur_y()) {
          continue;
        }
        int32_t start_x = std::max(row.get_ll_x(), std::min(pg_segment.get_start_x(), pg_segment.get_end_x()));
        int32_t end_x = std::min(row.get_ur_x(), std::max(pg_segment.get_start_x(), pg_segment.get_end_x()));
        if (start_x < end_x) {
          covered_interval_list.emplace_back(start_x, end_x);
        }
      }
      std::sort(covered_interval_list.begin(), covered_interval_list.end());

      int32_t current_x = row.get_ll_x();
      for (std::pair<int32_t, int32_t>& covered_interval : covered_interval_list) {
        if (covered_interval.second <= current_x) {
          continue;
        }
        if (current_x < covered_interval.first) {
          addLineSegment(top_net_name, routing_layer->get_name(), PGSegmentType::kFollowPin, width, current_x, row.get_ur_y(), covered_interval.first,
                         row.get_ur_y());
        }
        current_x = std::max(current_x, covered_interval.second);
        if (row.get_ur_x() <= current_x) {
          break;
        }
      }
      if (current_x < row.get_ur_x()) {
        addLineSegment(top_net_name, routing_layer->get_name(), PGSegmentType::kFollowPin, width, current_x, row.get_ur_y(), row.get_ur_x(), row.get_ur_y());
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
    iter->second.intervals.emplace_back(std::min(segment.get_start_x(), segment.get_end_x()),
                                        std::max(segment.get_start_x(), segment.get_end_x()));
  }

  for (auto& [key, group] : groups) {
    auto& intervals = group.intervals;
    std::sort(intervals.begin(), intervals.end(),
              [](const std::pair<int32_t, int32_t>& first, const std::pair<int32_t, int32_t>& second) { return first.first < second.first; });
    int32_t low = intervals.front().first;
    int32_t high = intervals.front().second;
    auto emit = [&](int32_t begin, int32_t end) {
      PGSegment merged = group.prototype;
      merged.set_start_coord(begin, group.prototype.get_start_y());
      merged.set_end_coord(end, group.prototype.get_start_y());
      merged_pg_segment_list.push_back(merged);
    };
    for (size_t index = 1; index < intervals.size(); ++index) {
      const auto [next_low, next_high] = intervals[index];
      // PGSegment::get_ll_x()/get_ur_x() and DEF FOLLOWPIN endpoints are flat;
      // only overlapping or touching intervals may merge.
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
  segments = std::move(merged_pg_segment_list);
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

void PDNGenerator::mergeOverlappingViaStacks()
{
  Database& database = FPDM.getDatabase();
  std::vector<PGSegment>& segments = database.get_pg_segment_list();
  const int32_t mfg_grid = std::max(1, database.get_manufacture_grid());

  using ViaKey = std::tuple<std::string, std::string, std::string, std::string>;
  std::map<ViaKey, std::vector<size_t>> groups;
  for (size_t index = 0; index < segments.size(); ++index) {
    const PGSegment& segment = segments[index];
    if (segment.get_type() != PGSegmentType::kVia || !segment.get_generated() || segment.is_macro_pin_via() || segment.get_via_width() <= 0
        || segment.get_via_height() <= 0) {
      continue;
    }
    groups[{segment.get_net_name(), segment.get_bottom_layer_name(), segment.get_top_layer_name(), segment.get_cut_layer_name()}].push_back(index);
  }

  std::vector<bool> removed(segments.size(), false);
  int32_t merged_count = 0;
  auto via_rect = [&](size_t index) {
    const PGSegment& via = segments[index];
    const int32_t half_width = via.get_via_width() / 2;
    const int32_t half_height = via.get_via_height() / 2;
    return PlanarRect(via.get_start_x() - half_width, via.get_start_y() - half_height, via.get_start_x() + half_width,
                      via.get_start_y() + half_height);
  };
  auto contains_x = [](const PlanarRect& outer, const PlanarRect& inner) {
    return outer.get_ll_x() <= inner.get_ll_x() && inner.get_ur_x() <= outer.get_ur_x();
  };
  auto contains_y = [](const PlanarRect& outer, const PlanarRect& inner) {
    return outer.get_ll_y() <= inner.get_ll_y() && inner.get_ur_y() <= outer.get_ur_y();
  };
  auto should_merge = [&](const PlanarRect& first, const PlanarRect& second) {
    const int32_t overlap_x = std::min(first.get_ur_x(), second.get_ur_x()) - std::max(first.get_ll_x(), second.get_ll_x());
    const int32_t overlap_y = std::min(first.get_ur_y(), second.get_ur_y()) - std::max(first.get_ll_y(), second.get_ll_y());
    if (overlap_x <= 0 || overlap_y <= 0) {
      return false;
    }
    return contains_x(first, second) || contains_x(second, first) || contains_y(first, second) || contains_y(second, first);
  };
  auto cell_of = [](int32_t coordinate) {
    constexpr int32_t kCellSize = 2000;
    return coordinate >= 0 ? coordinate / kCellSize : (coordinate + 1) / kCellSize - 1;
  };

  for (auto& [key, indices] : groups) {
    if (indices.size() < 2) {
      continue;
    }
    bool changed = true;
    for (int32_t round = 0; changed && round < 8; ++round) {
      changed = false;
      std::map<std::pair<int32_t, int32_t>, std::vector<size_t>> grid;
      for (size_t index : indices) {
        if (removed[index]) {
          continue;
        }
        const PlanarRect rect = via_rect(index);
        for (int32_t x = cell_of(rect.get_ll_x()); x <= cell_of(rect.get_ur_x()); ++x) {
          for (int32_t y = cell_of(rect.get_ll_y()); y <= cell_of(rect.get_ur_y()); ++y) {
            grid[{x, y}].push_back(index);
          }
        }
      }
      for (auto& [cell, cell_indices] : grid) {
        for (size_t first_pos = 0; first_pos < cell_indices.size(); ++first_pos) {
          const size_t first = cell_indices[first_pos];
          if (removed[first]) {
            continue;
          }
          for (size_t second_pos = first_pos + 1; second_pos < cell_indices.size(); ++second_pos) {
            const size_t second = cell_indices[second_pos];
            if (removed[second] || first == second) {
              continue;
            }
            const PlanarRect first_rect = via_rect(first);
            const PlanarRect second_rect = via_rect(second);
            if (!should_merge(first_rect, second_rect)) {
              continue;
            }
            const PlanarRect merged_rect(std::min(first_rect.get_ll_x(), second_rect.get_ll_x()),
                                         std::min(first_rect.get_ll_y(), second_rect.get_ll_y()),
                                         std::max(first_rect.get_ur_x(), second_rect.get_ur_x()),
                                         std::max(first_rect.get_ur_y(), second_rect.get_ur_y()));
            const int32_t raw_x = (merged_rect.get_ll_x() + merged_rect.get_ur_x()) / 2;
            const int32_t raw_y = (merged_rect.get_ll_y() + merged_rect.get_ur_y()) / 2;
            const int32_t x = FPUTIL.alignDown(raw_x, mfg_grid);
            const int32_t y = FPUTIL.alignDown(raw_y, mfg_grid);
            const int32_t merged_width = (x == raw_x && mfg_grid <= 1)
                                             ? merged_rect.get_width()
                                             : 2 * FPUTIL.alignUp(std::max(x - merged_rect.get_ll_x(), merged_rect.get_ur_x() - x), mfg_grid);
            const int32_t merged_height = (y == raw_y && mfg_grid <= 1)
                                              ? merged_rect.get_height()
                                              : 2 * FPUTIL.alignUp(std::max(y - merged_rect.get_ll_y(), merged_rect.get_ur_y() - y), mfg_grid);
            segments[first].set_start_coord(x, y);
            segments[first].set_end_coord(x, y);
            segments[first].set_via_width(merged_width);
            segments[first].set_via_height(merged_height);
            if (segments[second].is_followpin_via()) {
              segments[first].mark_followpin_via();
            }
            removed[second] = true;
            ++merged_count;
            changed = true;
          }
        }
      }
    }
  }

  if (merged_count == 0) {
    return;
  }
  std::vector<PGSegment> kept;
  kept.reserve(segments.size() - merged_count);
  for (size_t index = 0; index < segments.size(); ++index) {
    if (!removed[index]) {
      kept.push_back(std::move(segments[index]));
    }
  }
  segments = std::move(kept);
  FPI.resetPGViaAdjustment();
  FPLOG.info(Loc::current(), "Merged ", merged_count, " overlapping PG via stack(s).");
}

RoutingLayer* PDNGenerator::findRoutingLayer(std::string layer_name)
{
  Database& database = FPDM.getDatabase();
  std::map<std::string, int32_t>::iterator routing_layer_iter = database.get_routing_layer_name_to_idx_map().find(layer_name);
  if (routing_layer_iter == database.get_routing_layer_name_to_idx_map().end()) {
    return nullptr;
  }
  return &database.get_routing_layer_list()[routing_layer_iter->second];
}

void PDNGenerator::addLineSegment(std::string net_name, std::string layer_name, PGSegmentType segment_type, int32_t width, int32_t start_x, int32_t start_y,
                                  int32_t end_x, int32_t end_y, bool mark_macro_gap_candidates)
{
  if (width <= 0 || (start_x == end_x && start_y == end_y)) {
    return;
  }

  const bool allow_perimeter_channel = segment_type == PGSegmentType::kStripe;
  std::vector<std::pair<int32_t, int32_t>> blockage_interval_list
      = getMacroBlockageIntervalList(layer_name, width, start_x, start_y, end_x, end_y, allow_perimeter_channel);
  if (blockage_interval_list.empty()) {
    addUnblockedLineSegment(net_name, layer_name, segment_type, width, start_x, start_y, end_x, end_y);
    return;
  }

  RoutingLayer* routing_layer = findRoutingLayer(layer_name);
  auto inside_macro_placement_halo = [&](int32_t sx, int32_t sy, int32_t ex, int32_t ey) {
    const PlanarRect box(std::min(sx, ex) - width / 2, std::min(sy, ey) - width / 2,
                         std::max(sx, ex) + width / 2, std::max(sy, ey) + width / 2);
    for (Instance* inst : _placed_macro_list) {
      if (routing_layer != nullptr && routing_layer->get_order() > getMacroTopLayerOrder(*inst)) {
        continue;
      }
      const PlanarRect& halo = inst->get_placement_halo_rect();
      if (halo.get_ll_x() <= box.get_ll_x() && box.get_ur_x() <= halo.get_ur_x()
          && halo.get_ll_y() <= box.get_ll_y() && box.get_ur_y() <= halo.get_ur_y()) {
        return true;
      }
    }
    return false;
  };

  bool horizontal = start_y == end_y;
  int32_t line_begin = horizontal ? std::min(start_x, end_x) : std::min(start_y, end_y);
  int32_t line_end = horizontal ? std::max(start_x, end_x) : std::max(start_y, end_y);
  int32_t current_coord = line_begin;
  bool has_previous_blockage = false;
  for (std::pair<int32_t, int32_t>& blockage_interval : blockage_interval_list) {
    if (blockage_interval.second <= current_coord) {
      continue;
    }
    if (blockage_interval.first > current_coord) {
      const int32_t sx = horizontal ? current_coord : start_x;
      const int32_t sy = horizontal ? start_y : current_coord;
      const int32_t ex = horizontal ? blockage_interval.first : start_x;
      const int32_t ey = horizontal ? start_y : blockage_interval.first;
      const bool macro_gap_candidate
          = mark_macro_gap_candidates && segment_type == PGSegmentType::kStripe && (has_previous_blockage || inside_macro_placement_halo(sx, sy, ex, ey));
      addUnblockedLineSegment(net_name, layer_name, segment_type, width, sx, sy, ex, ey, macro_gap_candidate);
    }
    current_coord = std::max(current_coord, blockage_interval.second);
    has_previous_blockage = true;
    if (current_coord >= line_end) {
      return;
    }
  }
  if (current_coord < line_end) {
    const int32_t sx = horizontal ? current_coord : start_x;
    const int32_t sy = horizontal ? start_y : current_coord;
    const int32_t ex = horizontal ? line_end : start_x;
    const int32_t ey = horizontal ? start_y : line_end;
    const bool macro_gap_candidate = mark_macro_gap_candidates && segment_type == PGSegmentType::kStripe && inside_macro_placement_halo(sx, sy, ex, ey);
    addUnblockedLineSegment(net_name, layer_name, segment_type, width, sx, sy, ex, ey, macro_gap_candidate);
  }
}

void PDNGenerator::addUnblockedLineSegment(std::string net_name, std::string layer_name, PGSegmentType segment_type, int32_t width, int32_t start_x,
                                           int32_t start_y, int32_t end_x, int32_t end_y, bool macro_gap_candidate)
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
  if (macro_gap_candidate) {
    pg_segment.mark_macro_gap_stripe();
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
    const PlanarRect pg_blockage_rect = getMacroPGBlockageRect(instance, layer_spacing, allow_perimeter_channel);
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

PlanarRect PDNGenerator::getMacroPGBlockageRect(Instance& instance, int32_t layer_spacing, bool allow_perimeter_channel)
{
  PlanarRect rect = instance.get_placement_halo_rect();
  const Config& config = FPDM.getConfig();
  if (!allow_perimeter_channel || !config.pg_io_core_connect.enabled) {
    return rect;
  }

  Database& database = FPDM.getDatabase();
  const Core& core = database.get_core();
  const PlanarRect& body = instance.get_bounding_rect();
  auto valid_routing_halo = [](const Instance& inst) {
    const PlanarRect& b = inst.get_bounding_rect();
    const PlanarRect& r = inst.get_routing_halo_rect();
    if ((r.get_width() <= 0 && r.get_height() <= 0) || r.get_ll_x() > b.get_ll_x() || r.get_ur_x() < b.get_ur_x()
        || r.get_ll_y() > b.get_ll_y() || r.get_ur_y() < b.get_ur_y()) {
      return b;
    }
    return r;
  };
  PlanarRect routing_rect = valid_routing_halo(instance);
  const int32_t spacing = std::max(0, layer_spacing);
  routing_rect.set_rect(std::clamp(std::min(routing_rect.get_ll_x(), body.get_ll_x() - spacing), rect.get_ll_x(), rect.get_ur_x()),
                        std::clamp(std::min(routing_rect.get_ll_y(), body.get_ll_y() - spacing), rect.get_ll_y(), rect.get_ur_y()),
                        std::clamp(std::max(routing_rect.get_ur_x(), body.get_ur_x() + spacing), rect.get_ll_x(), rect.get_ur_x()),
                        std::clamp(std::max(routing_rect.get_ur_y(), body.get_ur_y() + spacing), rect.get_ll_y(), rect.get_ur_y()));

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
  for (InstancePinShape& pin_shape : instance.get_pin_shape_list()) {
    RoutingLayer* routing_layer = findRoutingLayer(pin_shape.get_layer_name());
    if (routing_layer != nullptr) {
      top_layer_order = std::max(top_layer_order, routing_layer->get_order());
    }
  }
  _macro_top_layer_order[&instance] = top_layer_order;
  return top_layer_order;
}

void PDNGenerator::buildStripe(PGModel& pg_model)
{
  Monitor monitor;
  FPLOG.info(Loc::current(), "Starting...");

  const size_t first_stripe = FPDM.getDatabase().get_pg_segment_list().size();
  Core& core = FPDM.getDatabase().get_core();
  for (PGStripe& pg_stripe : FPDM.getConfig().pg_stripe_list) {
    RoutingLayer* routing_layer = findRoutingLayer(pg_stripe.get_layer_name());
    if (routing_layer == nullptr) {
      continue;
    }

    int32_t width = FPUTIL.transMicronToDBU(pg_stripe.get_width_micron(), FPDM.getDatabase().get_micron_dbu());
    int32_t pitch = FPUTIL.transMicronToDBU(pg_stripe.get_pitch_micron(), FPDM.getDatabase().get_micron_dbu());
    int32_t offset = FPUTIL.transMicronToDBU(pg_stripe.get_offset_micron(), FPDM.getDatabase().get_micron_dbu());
    if (width <= 0 || pitch <= 0) {
      continue;
    }

    int32_t line_begin = routing_layer->get_prefer_direction() == Direction::kHorizontal ? core.get_ll_y() : core.get_ll_x();
    int32_t line_end = routing_layer->get_prefer_direction() == Direction::kHorizontal ? core.get_ur_y() : core.get_ur_x();
    int32_t start = line_begin + offset + width / 2;
    int32_t half_width = width / 2;
    int32_t half_pitch = pitch / 2;
    int32_t track_pitch = routing_layer->get_prefer_track_pitch();
    int32_t track_offset = routing_layer->get_prefer_track_offset();
    for (int32_t coord = start; coord <= line_end; coord += pitch) {
      int32_t power_coord = coord;
      if (width <= track_pitch && track_pitch > 0) {
        power_coord = (power_coord - track_offset) / track_pitch * track_pitch + track_offset;
      }
      if (power_coord - half_width < line_begin) {
        continue;
      }
      if (power_coord + half_width > line_end) {
        break;
      }
      if (routing_layer->get_prefer_direction() == Direction::kHorizontal) {
        addLineSegment(pg_model.get_default_power_net_name(), routing_layer->get_name(), PGSegmentType::kStripe, width, core.get_ll_x(), power_coord,
                       core.get_ur_x(), power_coord, true);
      } else {
        addLineSegment(pg_model.get_default_power_net_name(), routing_layer->get_name(), PGSegmentType::kStripe, width, power_coord, core.get_ll_y(),
                       power_coord, core.get_ur_y(), true);
      }

      int32_t ground_coord = power_coord + half_pitch;
      if (ground_coord + half_width > line_end) {
        continue;
      }
      if (routing_layer->get_prefer_direction() == Direction::kHorizontal) {
        addLineSegment(pg_model.get_default_ground_net_name(), routing_layer->get_name(), PGSegmentType::kStripe, width, core.get_ll_x(), ground_coord,
                       core.get_ur_x(), ground_coord, true);
      } else {
        addLineSegment(pg_model.get_default_ground_net_name(), routing_layer->get_name(), PGSegmentType::kStripe, width, ground_coord, core.get_ll_y(),
                       ground_coord, core.get_ur_y(), true);
      }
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
          if (rail.get_type() != PGSegmentType::kFollowPin || rail.get_net_name() != net_name
              || !reachable_layers.contains(rail.get_layer_name())) {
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
        candidate_width = candidate_width / grid * grid;
        if (candidate_width < required_width) {
          FPLOG.warn(Loc::current(), "Cannot add uncovered ", net_name, " edge stripe on ", layer_name, " at ", (left_edge ? "left" : "right"),
                     " core edge: available width ", available, " < required ", required_width, " DBU.");
          continue;
        }

        const int32_t x = left_edge ? core.get_ll_x() + candidate_width / 2 : core.get_ur_x() - candidate_width / 2;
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
        FPLOG.info(Loc::current(), "Added uncovered ", net_name, " edge stripe on ", layer_name, " at ", (left_edge ? "left" : "right"), " core edge: x=",
                   x, " width=", candidate_width, " DBU.");
      }
    }
  }

  FPLOG.info(Loc::current(), "Added ", added, " uncovered core-edge stripe(s).");
  FPLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

void PDNGenerator::alignStripeSegmentList()
{
  Monitor monitor;
  FPLOG.info(Loc::current(), "Starting...");

  for (PGSegment& pg_segment : FPDM.getDatabase().get_pg_segment_list()) {
    if (pg_segment.get_type() != PGSegmentType::kStripe) {
      continue;
    }
    alignStripeSegment(pg_segment);
    extendStripeToRail(pg_segment);
  }

  FPLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

void PDNGenerator::alignStripeSegment(PGSegment& stripe_segment)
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
      for (const PGSegment& seg : database.get_pg_segment_list()) {
        if (seg.get_type() == PGSegmentType::kFollowPin && seg.get_net_name() == stripe_segment.get_net_name()
            && seg.get_ll_x() < span_high && span_low < seg.get_ur_x()) {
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
      if (box.get_ur_x() <= span_low || span_high <= box.get_ll_x()
          || box.get_ur_y() <= stripe_segment.get_ll_y() || stripe_segment.get_ur_y() <= box.get_ll_y()) {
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
        int32_t rail_coord = getClosestRailEdgeCoord(stripe_segment, instance, true);
        int32_t target_coord = rail_coord;
        if (rail_coord != INT32_MAX && rail_coord <= stripe_segment.get_end_y()) {
          int32_t cross_stripe_coord = getClosestCrossStripeEdgeCoord(stripe_segment, instance, rail_coord, true);
          if (cross_stripe_coord != INT32_MAX) {
            target_coord = cross_stripe_coord;
          }
        } else if (rail_coord == INT32_MAX && !stripe_segment.get_generated()) {
          target_coord = getClosestCrossStripeEdgeCoord(stripe_segment, instance, INT32_MAX, true);
        }
        if (target_coord != INT32_MAX && target_coord <= stripe_segment.get_end_y()) {
          const int32_t max_start = stripe_segment.get_end_y() - min_length;
          if (max_start >= stripe_segment.get_start_y()) {
            stripe_segment.set_start_y(std::min(target_coord, max_start));
          }
        }
      }
      if (stripe_segment.get_end_y() == pg_blockage_rect.get_ll_y()) {
        int32_t rail_coord = getClosestRailEdgeCoord(stripe_segment, instance, false);
        int32_t target_coord = rail_coord;
        if (rail_coord != INT32_MAX && stripe_segment.get_start_y() <= rail_coord) {
          int32_t cross_stripe_coord = getClosestCrossStripeEdgeCoord(stripe_segment, instance, rail_coord, false);
          if (cross_stripe_coord != INT32_MAX) {
            target_coord = cross_stripe_coord;
          }
        } else if (rail_coord == INT32_MAX && !stripe_segment.get_generated()) {
          target_coord = getClosestCrossStripeEdgeCoord(stripe_segment, instance, INT32_MAX, false);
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
        int32_t rail_coord = getClosestRailEdgeCoord(stripe_segment, instance, true);
        int32_t target_coord = rail_coord;
        if (rail_coord != INT32_MAX && rail_coord <= stripe_segment.get_end_x()) {
          int32_t cross_stripe_coord = getClosestCrossStripeEdgeCoord(stripe_segment, instance, rail_coord, true);
          if (cross_stripe_coord != INT32_MAX) {
            target_coord = cross_stripe_coord;
          }
        } else if (rail_coord == INT32_MAX) {
          int32_t cross_stripe_coord = getClosestCrossStripeEdgeCoord(stripe_segment, instance, INT32_MAX, true);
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
        int32_t rail_coord = getClosestRailEdgeCoord(stripe_segment, instance, false);
        int32_t target_coord = rail_coord;
        if (rail_coord != INT32_MAX && stripe_segment.get_start_x() <= rail_coord) {
          int32_t cross_stripe_coord = getClosestCrossStripeEdgeCoord(stripe_segment, instance, rail_coord, false);
          if (cross_stripe_coord != INT32_MAX) {
            target_coord = cross_stripe_coord;
          }
        } else if (rail_coord == INT32_MAX) {
          int32_t cross_stripe_coord = getClosestCrossStripeEdgeCoord(stripe_segment, instance, INT32_MAX, false);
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

int32_t PDNGenerator::getClosestRailEdgeCoord(PGSegment& stripe_segment, Instance& instance, bool high_side)
{
  const int32_t stripe_length
      = std::abs(stripe_segment.get_end_x() - stripe_segment.get_start_x()) + std::abs(stripe_segment.get_end_y() - stripe_segment.get_start_y());
  const PlanarRect pg_blockage_rect
      = getMacroPGBlockageRect(instance, FPI.getRoutingLayerSpacing(stripe_segment.get_layer_name(), stripe_segment.get_width(), stripe_length));
  bool vertical = stripe_segment.is_vertical();
  int32_t closest_rail_edge_coord = INT32_MAX;
  int32_t closest_distance = INT32_MAX;
  for (PGSegment& rail_segment : FPDM.getDatabase().get_pg_segment_list()) {
    if (rail_segment.get_type() != PGSegmentType::kFollowPin || rail_segment.get_net_name() != stripe_segment.get_net_name()) {
      continue;
    }
    if (vertical) {
      if (!rail_segment.is_horizontal() || stripe_segment.get_ur_x() <= rail_segment.get_ll_x() || rail_segment.get_ur_x() <= stripe_segment.get_ll_x()) {
        continue;
      }
      if (high_side) {
        if (rail_segment.get_ll_y() < pg_blockage_rect.get_ur_y()) {
          continue;
        }
        int32_t distance = rail_segment.get_ll_y() - pg_blockage_rect.get_ur_y();
        if (distance < closest_distance) {
          closest_distance = distance;
          closest_rail_edge_coord = rail_segment.get_ll_y();
        }
      } else {
        if (pg_blockage_rect.get_ll_y() < rail_segment.get_ur_y()) {
          continue;
        }
        int32_t distance = pg_blockage_rect.get_ll_y() - rail_segment.get_ur_y();
        if (distance < closest_distance) {
          closest_distance = distance;
          closest_rail_edge_coord = rail_segment.get_ur_y();
        }
      }
    } else {
      if (stripe_segment.get_ur_y() <= rail_segment.get_ll_y() || rail_segment.get_ur_y() <= stripe_segment.get_ll_y()) {
        continue;
      }
      if (rail_segment.is_vertical()) {
        if (high_side) {
          if (rail_segment.get_ll_x() < pg_blockage_rect.get_ur_x()) {
            continue;
          }
          int32_t distance = rail_segment.get_ll_x() - pg_blockage_rect.get_ur_x();
          if (distance < closest_distance) {
            closest_distance = distance;
            closest_rail_edge_coord = rail_segment.get_ll_x();
          }
        } else {
          if (pg_blockage_rect.get_ll_x() < rail_segment.get_ur_x()) {
            continue;
          }
          int32_t distance = pg_blockage_rect.get_ll_x() - rail_segment.get_ur_x();
          if (distance < closest_distance) {
            closest_distance = distance;
            closest_rail_edge_coord = rail_segment.get_ur_x();
          }
        }
      } else if (rail_segment.is_horizontal()) {
        bool connect_layers = stripe_segment.get_layer_name() == rail_segment.get_layer_name();
        for (PGLayerPair& pg_layer_pair : FPDM.getConfig().pg_layer_pair_list) {
          if ((pg_layer_pair.get_first_layer_name() == stripe_segment.get_layer_name()
               && pg_layer_pair.get_second_layer_name() == rail_segment.get_layer_name())
              || (pg_layer_pair.get_second_layer_name() == stripe_segment.get_layer_name()
                  && pg_layer_pair.get_first_layer_name() == rail_segment.get_layer_name())) {
            connect_layers = true;
            break;
          }
        }
        if (!connect_layers) {
          continue;
        }
        if (high_side) {
          if (rail_segment.get_ur_x() <= pg_blockage_rect.get_ur_x()) {
            continue;
          }
          const int32_t edge_x = std::max(rail_segment.get_ll_x(), pg_blockage_rect.get_ur_x());
          const int32_t distance = edge_x - pg_blockage_rect.get_ur_x();
          if (distance < closest_distance) {
            closest_distance = distance;
            closest_rail_edge_coord = edge_x;
          }
        } else {
          if (pg_blockage_rect.get_ll_x() <= rail_segment.get_ll_x()) {
            continue;
          }
          const int32_t edge_x = std::min(rail_segment.get_ur_x(), pg_blockage_rect.get_ll_x());
          const int32_t distance = pg_blockage_rect.get_ll_x() - edge_x;
          if (distance < closest_distance) {
            closest_distance = distance;
            closest_rail_edge_coord = edge_x;
          }
        }
      }
    }
  }
  return closest_rail_edge_coord;
}

int32_t PDNGenerator::getClosestCrossStripeEdgeCoord(PGSegment& stripe_segment, Instance& instance, int32_t rail_coord, bool high_side)
{
  const int32_t stripe_length
      = std::abs(stripe_segment.get_end_x() - stripe_segment.get_start_x()) + std::abs(stripe_segment.get_end_y() - stripe_segment.get_start_y());
  const PlanarRect pg_blockage_rect
      = getMacroPGBlockageRect(instance, FPI.getRoutingLayerSpacing(stripe_segment.get_layer_name(), stripe_segment.get_width(), stripe_length));
  bool vertical = stripe_segment.is_vertical();
  int32_t half_width = stripe_segment.get_width() / 2;
  int32_t stripe_coord_begin = vertical ? stripe_segment.get_start_y() : stripe_segment.get_start_x();
  int32_t stripe_coord_end = vertical ? stripe_segment.get_end_y() : stripe_segment.get_end_x();
  int32_t stripe_min_coord = std::min(stripe_coord_begin, stripe_coord_end);
  int32_t stripe_max_coord = std::max(stripe_coord_begin, stripe_coord_end);
  int32_t high_bound = rail_coord == INT32_MAX ? stripe_max_coord : std::min(rail_coord, stripe_max_coord);
  int32_t low_bound = rail_coord == INT32_MAX ? stripe_min_coord : std::max(rail_coord, stripe_min_coord);
  int32_t closest_full_overlap_coord = INT32_MAX;
  int32_t closest_full_overlap_gap_distance = INT32_MAX;
  int32_t closest_full_overlap_extension_distance = INT32_MAX;
  for (PGSegment& cross_stripe : FPDM.getDatabase().get_pg_segment_list()) {
    if (cross_stripe.get_type() != PGSegmentType::kStripe || cross_stripe.get_net_name() != stripe_segment.get_net_name()
        || (vertical && !cross_stripe.is_horizontal()) || (!vertical && !cross_stripe.is_vertical())) {
      continue;
    }

    bool connect_layers = false;
    for (PGLayerPair& pg_layer_pair : FPDM.getConfig().pg_layer_pair_list) {
      if ((pg_layer_pair.get_first_layer_name() == stripe_segment.get_layer_name() && pg_layer_pair.get_second_layer_name() == cross_stripe.get_layer_name())
          || (pg_layer_pair.get_second_layer_name() == stripe_segment.get_layer_name()
              && pg_layer_pair.get_first_layer_name() == cross_stripe.get_layer_name())) {
        connect_layers = true;
        break;
      }
    }
    if (!connect_layers) {
      continue;
    }

    int32_t full_overlap_coord = INT32_MAX;
    int32_t gap_distance = INT32_MAX;
    bool full_overlap_valid = false;
    if (vertical) {
      int32_t stripe_ll_x = stripe_segment.get_start_x() - half_width;
      int32_t stripe_ur_x = stripe_segment.get_start_x() + half_width;
      int32_t cross_begin_x = std::min(cross_stripe.get_start_x(), cross_stripe.get_end_x());
      int32_t cross_end_x = std::max(cross_stripe.get_start_x(), cross_stripe.get_end_x());
      bool full_width_overlap = cross_begin_x <= stripe_ll_x && stripe_ur_x <= cross_end_x;
      bool positive_width_overlap = std::max(stripe_ll_x, cross_stripe.get_ll_x()) < std::min(stripe_ur_x, cross_stripe.get_ur_x());
      if (!positive_width_overlap) {
        continue;
      }
      if (high_side) {
        full_overlap_coord = cross_stripe.get_ll_y();
        gap_distance = std::max(full_overlap_coord - pg_blockage_rect.get_ur_y(), 0);
        full_overlap_valid = full_width_overlap && pg_blockage_rect.get_ur_y() <= full_overlap_coord && full_overlap_coord <= high_bound;
      } else {
        full_overlap_coord = cross_stripe.get_ur_y();
        gap_distance = std::max(pg_blockage_rect.get_ll_y() - full_overlap_coord, 0);
        full_overlap_valid = full_width_overlap && low_bound <= full_overlap_coord && full_overlap_coord <= pg_blockage_rect.get_ll_y();
      }
    } else {
      int32_t stripe_ll_y = stripe_segment.get_start_y() - half_width;
      int32_t stripe_ur_y = stripe_segment.get_start_y() + half_width;
      int32_t cross_begin_y = std::min(cross_stripe.get_start_y(), cross_stripe.get_end_y());
      int32_t cross_end_y = std::max(cross_stripe.get_start_y(), cross_stripe.get_end_y());
      bool full_width_overlap = cross_begin_y <= stripe_ll_y && stripe_ur_y <= cross_end_y;
      bool positive_width_overlap = std::max(stripe_ll_y, cross_stripe.get_ll_y()) < std::min(stripe_ur_y, cross_stripe.get_ur_y());
      if (!positive_width_overlap) {
        continue;
      }
      if (high_side) {
        full_overlap_coord = cross_stripe.get_ll_x();
        gap_distance = std::max(full_overlap_coord - pg_blockage_rect.get_ur_x(), 0);
        full_overlap_valid = full_width_overlap && pg_blockage_rect.get_ur_x() <= full_overlap_coord && full_overlap_coord <= high_bound;
      } else {
        full_overlap_coord = cross_stripe.get_ur_x();
        gap_distance = std::max(pg_blockage_rect.get_ll_x() - full_overlap_coord, 0);
        full_overlap_valid = full_width_overlap && low_bound <= full_overlap_coord && full_overlap_coord <= pg_blockage_rect.get_ll_x();
      }
    }

    if (full_overlap_valid) {
      int32_t extension_distance = std::abs(full_overlap_coord - (high_side ? high_bound : low_bound));
      if (gap_distance < closest_full_overlap_gap_distance
          || (gap_distance == closest_full_overlap_gap_distance && extension_distance < closest_full_overlap_extension_distance)) {
        closest_full_overlap_gap_distance = gap_distance;
        closest_full_overlap_extension_distance = extension_distance;
        closest_full_overlap_coord = full_overlap_coord;
      }
    }
  }
  return closest_full_overlap_coord;
}

void PDNGenerator::extendStripeToRail(PGSegment& stripe_segment)
{
  std::set<std::string> connected_layer_name_set;
  for (PGLayerPair& layer_pair : FPDM.getConfig().pg_layer_pair_list) {
    if (layer_pair.get_first_layer_name() == stripe_segment.get_layer_name()) {
      connected_layer_name_set.insert(layer_pair.get_second_layer_name());
    } else if (layer_pair.get_second_layer_name() == stripe_segment.get_layer_name()) {
      connected_layer_name_set.insert(layer_pair.get_first_layer_name());
    }
  }

  for (PGSegment& rail_segment : FPDM.getDatabase().get_pg_segment_list()) {
    if (rail_segment.get_type() != PGSegmentType::kFollowPin || rail_segment.get_net_name() != stripe_segment.get_net_name()
        || !connected_layer_name_set.contains(rail_segment.get_layer_name()) || rail_segment.is_vertical() == stripe_segment.is_vertical()) {
      continue;
    }
    PlanarRect stripe_rect(stripe_segment.get_ll_x(), stripe_segment.get_ll_y(), stripe_segment.get_ur_x(), stripe_segment.get_ur_y());
    PlanarRect rail_rect(rail_segment.get_ll_x(), rail_segment.get_ll_y(), rail_segment.get_ur_x(), rail_segment.get_ur_y());
    PlanarRect overlap_rect = getOverlapRect(stripe_rect, rail_rect);
    if (overlap_rect.get_width() <= 0 || overlap_rect.get_height() <= 0) {
      continue;
    }

    // Boundary rails straddle stripe endpoints. Cover their full width before sizing the via.
    PGSegment extended_segment = stripe_segment;
    if (stripe_segment.is_vertical()) {
      int32_t low_coord = std::min(stripe_segment.get_ll_y(), rail_segment.get_ll_y());
      int32_t high_coord = std::max(stripe_segment.get_ur_y(), rail_segment.get_ur_y());
      if (low_coord == stripe_segment.get_ll_y() && high_coord == stripe_segment.get_ur_y()) {
        continue;
      }
      bool ascending = stripe_segment.get_start_y() < stripe_segment.get_end_y();
      extended_segment.set_start_y(ascending ? low_coord : high_coord);
      extended_segment.set_end_y(ascending ? high_coord : low_coord);
    } else {
      int32_t low_coord = std::min(stripe_segment.get_ll_x(), rail_segment.get_ll_x());
      int32_t high_coord = std::max(stripe_segment.get_ur_x(), rail_segment.get_ur_x());
      if (low_coord == stripe_segment.get_ll_x() && high_coord == stripe_segment.get_ur_x()) {
        continue;
      }
      bool ascending = stripe_segment.get_start_x() < stripe_segment.get_end_x();
      extended_segment.set_start_x(ascending ? low_coord : high_coord);
      extended_segment.set_end_x(ascending ? high_coord : low_coord);
    }
    if (!getMacroBlockageIntervalList(extended_segment.get_layer_name(), extended_segment.get_width(), extended_segment.get_start_x(),
                                      extended_segment.get_start_y(), extended_segment.get_end_x(), extended_segment.get_end_y())
             .empty()) {
      continue;
    }
    stripe_segment = extended_segment;
  }
}

PlanarRect PDNGenerator::getOverlapRect(PlanarRect first_rect, PlanarRect second_rect)
{
  PlanarRect overlap_rect;
  overlap_rect.set_rect(std::max(first_rect.get_ll_x(), second_rect.get_ll_x()), std::max(first_rect.get_ll_y(), second_rect.get_ll_y()),
                        std::min(first_rect.get_ur_x(), second_rect.get_ur_x()), std::min(first_rect.get_ur_y(), second_rect.get_ur_y()));
  return overlap_rect;
}

void PDNGenerator::initPowerLayerPair(PGModel& pg_model)
{
  std::map<int32_t, std::string> stripe_layer_map;
  for (PGSegment& pg_segment : FPDM.getDatabase().get_pg_segment_list()) {
    if (pg_segment.get_type() != PGSegmentType::kStripe) {
      continue;
    }
    RoutingLayer* routing_layer = findRoutingLayer(pg_segment.get_layer_name());
    if (routing_layer != nullptr) {
      stripe_layer_map[routing_layer->get_order()] = routing_layer->get_name();
    }
  }
  if (stripe_layer_map.size() < 2) {
    return;
  }
  std::map<int32_t, std::string>::reverse_iterator layer_iter = stripe_layer_map.rbegin();
  pg_model.get_power_layer_pair().set_second_layer_name(layer_iter->second);
  layer_iter++;
  pg_model.get_power_layer_pair().set_first_layer_name(layer_iter->second);
}

void PDNGenerator::buildLayerConnect(PGModel& pg_model)
{
  Monitor monitor;
  FPLOG.info(Loc::current(), "Starting...");

  Database& database = FPDM.getDatabase();
  // Index line segments once.  Store indices: addViaSegment() appends vias to
  // the same vector, so raw pointers could be invalidated by reallocation.
  auto& pg_segments = database.get_pg_segment_list();
  std::map<std::pair<std::string, std::string>, std::vector<size_t>> by_net_layer;
  for (size_t index = 0; index < pg_segments.size(); ++index) {
    const PGSegment& segment = pg_segments[index];
    if (!segment.is_line()) {
      continue;
    }
    // IO-core connections are closed on their own pin layer.  Inserting a via
    // at every IOWIRE crossing with another PG layer would create redundant,
    // tightly packed via arrays along the core boundary.  Layer-change IO
    // connections are handled explicitly in buildIOCoreConnect().
    if (segment.get_type() == PGSegmentType::kIoWire) {
      continue;
    }
    by_net_layer[{segment.get_net_name(), segment.get_layer_name()}].push_back(index);
  }

  const int32_t grid = std::max(1, database.get_manufacture_grid());
  std::set<std::pair<std::string, std::string>> seen_pairs;
  for (const PGLayerPair& pg_layer_pair : FPDM.getConfig().pg_layer_pair_list) {
    RoutingLayer* first_layer = findRoutingLayer(pg_layer_pair.get_first_layer_name());
    RoutingLayer* second_layer = findRoutingLayer(pg_layer_pair.get_second_layer_name());
    if (first_layer == nullptr || second_layer == nullptr || first_layer->get_prefer_direction() == second_layer->get_prefer_direction()) {
      continue;
    }
    RoutingLayer* bottom_layer = first_layer;
    RoutingLayer* top_layer = second_layer;
    if (top_layer->get_order() < bottom_layer->get_order()) {
      std::swap(bottom_layer, top_layer);
    }
    const std::string bottom_name = bottom_layer->get_name();
    const std::string top_name = top_layer->get_name();
    if (!seen_pairs.insert({bottom_name, top_name}).second) {
      continue;
    }
    const auto [min_width, min_height] = FPI.getPGViaMinSize(bottom_name, top_name);

    for (PGNet& pg_net : database.get_pg_net_list()) {
      auto bottom_iter = by_net_layer.find({pg_net.get_name(), bottom_name});
      auto top_iter = by_net_layer.find({pg_net.get_name(), top_name});
      if (bottom_iter == by_net_layer.end() || top_iter == by_net_layer.end()) {
        continue;
      }
      for (size_t bottom_index : bottom_iter->second) {
        const PGSegmentType bottom_type = pg_segments[bottom_index].get_type();
        const bool bottom_stripe = bottom_type == PGSegmentType::kStripe;
        const bool bottom_followpin = bottom_type == PGSegmentType::kFollowPin;
        PlanarRect bottom_rect(pg_segments[bottom_index].get_ll_x(), pg_segments[bottom_index].get_ll_y(), pg_segments[bottom_index].get_ur_x(),
                               pg_segments[bottom_index].get_ur_y());
        for (size_t top_index : top_iter->second) {
          const PGSegmentType top_type = pg_segments[top_index].get_type();
          PlanarRect top_rect(pg_segments[top_index].get_ll_x(), pg_segments[top_index].get_ll_y(), pg_segments[top_index].get_ur_x(),
                              pg_segments[top_index].get_ur_y());
          PlanarRect overlap_rect = getOverlapRect(bottom_rect, top_rect);
          if (overlap_rect.get_width() <= 0 || overlap_rect.get_height() <= 0) {
            continue;
          }
          int32_t x = (overlap_rect.get_ll_x() + overlap_rect.get_ur_x()) / 2;
          int32_t y = (overlap_rect.get_ll_y() + overlap_rect.get_ur_y()) / 2;
          int32_t via_width = overlap_rect.get_width();
          int32_t via_height = overlap_rect.get_height();
          if (min_width > 0 && min_height > 0) {
            if (const auto landing
                = fitLayerCrossingVia(bottom_name, bottom_rect, top_name, top_rect, overlap_rect, min_width, min_height, grid)) {
              x = landing->x;
              y = landing->y;
              via_width = landing->width;
              via_height = landing->height;
            }
          }
          const bool mesh_crossing = bottom_stripe && top_type == PGSegmentType::kStripe;
          const bool followpin_crossing = bottom_followpin || top_type == PGSegmentType::kFollowPin;
          if (addViaSegment(pg_model, pg_net.get_name(), bottom_name, top_name, "", x, y, via_width, via_height, followpin_crossing) && mesh_crossing
              && bottom_name == pg_model.get_power_layer_pair().get_first_layer_name() && top_name == pg_model.get_power_layer_pair().get_second_layer_name()) {
            pg_model.get_power_net_coord_map()[pg_net.get_name()].emplace(x, y);
          }
        }
      }
    }
  }

  FPLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

bool PDNGenerator::addViaSegment(PGModel& pg_model, std::string net_name, std::string bottom_layer_name, std::string top_layer_name, std::string cut_layer_name,
                                 int32_t x, int32_t y, int32_t width, int32_t height, bool is_followpin_via)
{
  // The overlap of a narrow rail and a stripe is often smaller than the
  // minimum via cut.  Grow only the deficient axis; the via metal itself is
  // the cut array plus each layer's LEF enclosure, not the full overlap.
  PGSegment pg_segment;
  pg_segment.set_bottom_layer_name(bottom_layer_name);
  pg_segment.set_top_layer_name(top_layer_name);
  pg_segment.set_cut_layer_name(cut_layer_name);
  if (is_followpin_via) {
    pg_segment.mark_followpin_via();
  }
  if (!fitVia(pg_segment, width, height)) {
    FPLOG.warn(Loc::current(), "Rejected PG via ", bottom_layer_name, " -> ", top_layer_name, " net=", net_name, " at (", x, ",", y, ") size ", width, "x",
               height, ".");
    ++_rejected_via_count;
    return false;
  }
  const int32_t via_width = pg_segment.get_via_width();
  const int32_t via_height = pg_segment.get_via_height();
  if (via_width > width || via_height > height) {
    ++_grown_via_counts[{bottom_layer_name, top_layer_name}];
  }
  std::string via_key = FPUTIL.getString(net_name, "|", bottom_layer_name, "|", top_layer_name, "|", cut_layer_name, "|", x, "|", y, "|", via_width, "|",
                                         via_height);
  if (pg_model.get_via_key_set().contains(via_key)) {
    return true;
  }

  pg_segment.set_net_name(net_name);
  pg_segment.set_type(PGSegmentType::kVia);
  pg_segment.set_start_coord(x, y);
  pg_segment.set_generated(true);
  pg_model.get_via_key_set().insert(via_key);
  FPDM.getDatabase().get_pg_segment_list().push_back(pg_segment);
  return true;
}

void PDNGenerator::buildMacroConnect(PGModel& pg_model)
{
  Monitor monitor;
  FPLOG.info(Loc::current(), "Starting...");
  auto& database = FPDM.getDatabase();
  auto& config = FPDM.getConfig();
  if (database.get_pg_segment_list().empty()) {
    return;
  }
  // Validate against the geometry that will actually be exported.
  FPI.adjustPGLineSegmentListByViaEnclosure();
  PGGeometryIndex geometry(64 * database.get_micron_dbu());
  std::map<std::pair<std::string, std::string>, int32_t> bindings;
  for (size_t n = 0; n < database.get_pg_net_list().size(); ++n) {
    for (const auto& terminal : database.get_pg_net_list()[n].get_instance_pins()) {
      bindings[terminal] = n;
    }
  }
  std::map<std::string, Instance*> instances;
  std::map<std::string, std::vector<InstancePinShape>> placed_shapes;
  std::map<std::string, int32_t> instance_owner;
  int32_t next_owner = 0;
  for (auto& instance : database.get_instance_list()) {
    if (!instance.get_placed() || instance.is_delete_instance()) {
      continue;
    }
    const auto master_iter = database.get_cell_master_map().find(instance.get_master_name());
    const CellMaster* master = master_iter == database.get_cell_master_map().end() ? nullptr : &master_iter->second;
    if (!instance.get_macro() && (master == nullptr || (!master->get_pad() && !master->get_pad_filler() && !master->get_corner()))) {
      continue;
    }
    instances[instance.get_name()] = &instance;
    const int32_t owner = next_owner++;
    instance_owner[instance.get_name()] = owner;
    auto& shapes = placed_shapes[instance.get_name()];
    if (master != nullptr) {
      shapes = FPI.getPlacedShapes(instance, master->get_pg_pin_shapes());
    } else {
      // Lightweight PDN fixtures may provide placed macro pin shapes directly
      // without constructing a CellMaster/IDB database.
      shapes = instance.get_pin_shape_list();
    }
    for (const auto& shape : shapes) {
      auto binding = bindings.find({instance.get_name(), shape.get_pin_name()});
      geometry.add(shape.get_layer_name(), shape, binding == bindings.end() ? -1 : binding->second, owner);
    }
    if (master != nullptr) {
      for (const auto& shape : FPI.getPlacedShapes(instance, master->get_obstruction_shapes())) {
        geometry.add(shape.get_layer_name(), shape, -1, owner);
      }
    }
  }
  std::map<int32_t, std::vector<PGSegment>> targets;
  // A LEF PORT is internally connected. Abutting ports on the same net/layer
  // carry that connection through IO fillers and corners without redundant straps.
  using PortKey = std::tuple<std::string, std::string, int32_t>;
  std::map<PortKey, int32_t> port_ids;
  std::vector<int32_t> parent;
  std::vector<int32_t> port_nets;
  auto root = [&](int32_t node) {
    while (parent[node] != node) {
      parent[node] = parent[parent[node]];
      node = parent[node];
    }
    return node;
  };
  PGGeometryIndex port_geometry(64 * database.get_micron_dbu());
  for (const auto& [instance, shapes] : placed_shapes) {
    for (const auto& shape : shapes) {
      auto binding = bindings.find({instance, shape.get_pin_name()});
      if (binding == bindings.end()) {
        continue;
      }
      auto [entry, inserted] = port_ids.emplace(PortKey{instance, shape.get_pin_name(), shape.get_port_idx()}, parent.size());
      const int32_t id = entry->second;
      if (inserted) {
        parent.push_back(id);
        port_nets.push_back(binding->second);
      }
      for (int32_t neighbor : port_geometry.touching(shape.get_layer_name(), shape)) {
        if (port_nets[neighbor] == port_nets[id]) {
          parent[root(neighbor)] = root(id);
        }
      }
      port_geometry.add(shape.get_layer_name(), shape, id);
    }
  }
  std::set<int32_t> connected_components;
  auto index_segment = [&](PGSegment& segment) {
    const int32_t net = addPGSegmentGeometry(geometry, database, segment);
    if (net >= 0 && segment.is_line() && segment.get_type() != PGSegmentType::kFollowPin) {
      targets[net].push_back(segment);
    }
  };
  for (auto& segment : database.get_pg_segment_list()) {
    index_segment(segment);
  }
  struct Candidate {
    int64_t distance;
    size_t target;
    int32_t width;
    PlanarCoord start;
    PlanarCoord end;
    const InstancePinShape* pin;
    bool operator<(const Candidate& other) const { return distance < other.distance; }
  };
  const int32_t grid = std::max(1, database.get_manufacture_grid());
  auto snap = [&](int32_t value) { return FPUTIL.alignDown(value, grid); };
  std::map<std::pair<std::string, std::string>, int32_t> min_via_cache;
  auto minVia = [&](const std::string& bottom, const std::string& top) {
    const auto key = std::make_pair(bottom, top);
    auto it = min_via_cache.find(key);
    if (it != min_via_cache.end()) {
      return it->second;
    }
    const int32_t span = FPI.getPGViaMinSpan(bottom, top);
    min_via_cache[key] = span;
    return span;
  };
  // Innovus-style block-pin connection: when an upper-layer stripe crosses a
  // macro PG pin, drop a via at the crossing instead of routing around the
  // macro.  The pin itself is the landing metal, so its own OBS is ignored.
  std::set<std::string> crossing_via_keys;
  int32_t crossing_via_count = 0;
  auto tryCrossingVias = [&](const std::vector<const InstancePinShape*>& shapes, int32_t net_idx, int32_t owner, bool is_macro) {
    const std::string& net = database.get_pg_net_list()[net_idx].get_name();
    int32_t legal_via_count = 0;
    for (const auto* pin : shapes) {
      auto* pin_layer = findRoutingLayer(pin->get_layer_name());
      if (pin_layer == nullptr) {
        continue;
      }
      const PlanarRect pin_rect(pin->get_ll_x(), pin->get_ll_y(), pin->get_ur_x(), pin->get_ur_y());
      struct Hit
      {
        int32_t layer_order;
        int32_t coord;
        size_t target;
      };
      std::vector<Hit> hits;
      for (size_t t = 0; t < targets[net_idx].size(); ++t) {
        const auto& target = targets[net_idx][t];
        auto* target_layer = findRoutingLayer(target.get_layer_name());
        if (target_layer == nullptr || target_layer->get_order() <= pin_layer->get_order()) {
          continue;
        }
        const PlanarRect overlap = getOverlapRect(pin_rect, segmentRect(target));
        if (overlap.get_width() <= 0 || overlap.get_height() <= 0) {
          continue;
        }
        const int32_t coord = target.is_vertical() ? target.get_start_x() : target.get_start_y();
        hits.push_back({target_layer->get_order(), coord, t});
      }
      std::sort(hits.begin(), hits.end(), [](const Hit& lhs, const Hit& rhs) {
        if (lhs.layer_order != rhs.layer_order) {
          return lhs.layer_order < rhs.layer_order;
        }
        if (lhs.coord != rhs.coord) {
          return lhs.coord < rhs.coord;
        }
        return lhs.target < rhs.target;
      });
      // Connect every crossing on the lowest upper layer.  Climbing to a
      // higher layer from the same pin would stack vias through metal that may
      // not cross the pin, and stopping after the first crossing would leave
      // the macro tied to only one stripe.
      const int32_t lowest_layer_order = hits.empty() ? -1 : hits.front().layer_order;
      for (const Hit& hit : hits) {
        if (hit.layer_order != lowest_layer_order) {
          break;
        }
        const auto& target = targets[net_idx][hit.target];
        const std::string& target_layer = target.get_layer_name();
        const auto [min_width, min_height] = FPI.getPGViaMinSize(pin->get_layer_name(), target_layer);
        const int32_t min_span = std::max(min_width, min_height);
        const PlanarRect target_rect = segmentRect(target);
        const PlanarRect overlap = getOverlapRect(pin_rect, target_rect);
        const int32_t pin_span = std::min(pin->get_width(), pin->get_height());
        const int32_t span = FPUTIL.alignDown(std::min({overlap.get_width(), overlap.get_height(), pin_span - 2 * grid}), 2 * grid);
        PGSegment via;
        via.set_net_name(net);
        via.set_type(PGSegmentType::kVia);
        via.set_bottom_layer_name(pin->get_layer_name());
        via.set_top_layer_name(target_layer);
        via.set_generated(true);
        auto try_landing = [&](int32_t width, int32_t height) {
          via.set_via_width(width);
          via.set_via_height(height);
          via.set_start_coord(0, 0);
          const auto via_shapes = FPI.getPGViaShapes(via);
          if (via_shapes.empty() && min_span > 0) {
            return false;
          }
          const PlanarRect centers = viaFeasibleCenters(pin->get_layer_name(), pin_rect, target_layer, target_rect, overlap, via_shapes);
          const int32_t min_x = FPUTIL.alignUp(centers.get_ll_x(), grid);
          const int32_t min_y = FPUTIL.alignUp(centers.get_ll_y(), grid);
          const int32_t max_x = snap(centers.get_ur_x());
          const int32_t max_y = snap(centers.get_ur_y());
          if (min_x > max_x || min_y > max_y) {
            return false;
          }
          const int32_t center_x = std::clamp(snap(overlap.get_ll_x() + overlap.get_width() / 2), min_x, max_x);
          const int32_t center_y = std::clamp(snap(overlap.get_ll_y() + overlap.get_height() / 2), min_y, max_y);
          for (const auto& shape : via_shapes) {
            const auto* layer = findRoutingLayer(shape.get_layer_name());
            const PlanarRect placed(shape.get_ll_x() + center_x, shape.get_ll_y() + center_y, shape.get_ur_x() + center_x,
                                    shape.get_ur_y() + center_y);
            if (layer == nullptr || !geometry.clear(shape.get_layer_name(), placed, net_idx, std::max(0, layer->get_spacing()), nullptr, owner)) {
              return false;
            }
          }
          via.set_start_coord(center_x, center_y);
          via.set_end_coord(center_x, center_y);
          return true;
        };
        const int32_t overlap_width = overlap.get_width();
        const int32_t overlap_height = overlap.get_height();
        const bool array_fits = is_macro && min_span > 0
                               && (try_landing(std::max(overlap_width, min_span), std::max(overlap_height, min_span))
                                   || try_landing(overlap_width, overlap_height));
        if (!array_fits) {
          const bool square_fits = span >= std::max(grid, min_span) && try_landing(span, span);
          const bool rectangular_fits = !square_fits && min_span > 0
                                        && (try_landing(min_width, min_height)
                                            || (min_width != min_height && try_landing(min_height, min_width)));
          if (!square_fits && !rectangular_fits) {
            continue;
          }
        }
        if (is_macro) {
          via.mark_macro_pin_via();
        }
        const std::string key = FPUTIL.getString(net, "|", pin->get_layer_name(), "|", target_layer, "|", via.get_start_x(), "|",
                                                via.get_start_y(), "|", via.get_via_width(), "|", via.get_via_height());
        if (crossing_via_keys.insert(key).second) {
          database.get_pg_segment_list().push_back(via);
          index_segment(via);
          ++crossing_via_count;
        }
        // Deduplicated vias share the same landing geometry and still connect
        // the port, so they count toward the port's connectivity.
        ++legal_via_count;
      }
    }
    return legal_via_count;
  };
  int32_t connected = 0;
  struct Pending {
    int32_t component;
    bool required;
    std::string terminal;
  };
  std::vector<Pending> pending;
  std::vector<std::string> unresolved;
  std::vector<std::string> optional_unresolved;
  for (const auto& [terminal, net_idx] : bindings) {
    auto instance_it = instances.find(terminal.first);
    if (instance_it == instances.end()) {
      continue;
    }
    auto& instance = *instance_it->second;
    const auto master_it = database.get_cell_master_map().find(instance.get_master_name());
    const bool pad = master_it != database.get_cell_master_map().end()
                     && (master_it->second.get_pad() || master_it->second.get_pad_filler() || master_it->second.get_corner());
    const auto& net_name = database.get_pg_net_list()[net_idx].get_name();
    // The dedicated connector owns the definition-file supply pin only.
    if (config.pg_io_core_connect.enabled && instance.get_io_cell_net_name() == net_name
        && instance.get_io_cell_pin_name() == terminal.second
        && std::find(config.pg_io_core_connect.nets.begin(), config.pg_io_core_connect.nets.end(), net_name)
               != config.pg_io_core_connect.nets.end()) {
      continue;
    }
    const bool required_net = config.pg_required_net_list.empty()
                              || std::find(config.pg_required_net_list.begin(), config.pg_required_net_list.end(), net_name)
                                     != config.pg_required_net_list.end();
    const bool required_terminal = required_net && (!config.pg_io_core_connect.enabled || !pad);
    if ((!instance.get_macro() && !pad) || (pad && !config.pg_connect_pads)) {
      continue;
    }
    // Different PORTs are weakly connected in LEF: each needs its own access.
    std::map<int32_t, std::vector<const InstancePinShape*>> ports;
    for (const auto& shape : placed_shapes.at(terminal.first)) {
      if (shape.get_pin_name() == terminal.second) {
        ports[shape.get_port_idx()].push_back(&shape);
      }
    }
    if (ports.empty()) {
      (required_terminal ? unresolved : optional_unresolved).push_back(terminal.first + "/" + terminal.second + " (no routing shape)");
      continue;
    }
    for (const auto& [port, shapes] : ports) {
      const int32_t component = root(port_ids.at({terminal.first, terminal.second, port}));
      if (connected_components.contains(component)) {
        ++connected;
        continue;
      }
      auto owner_it = instance_owner.find(terminal.first);
      // tryCrossingVias already applies every crossing on the lowest upper
      // layer before returning, so any legal via means the port is tied to
      // that layer and the per-port fallback route is unnecessary.
      const int32_t crossing_vias = owner_it == instance_owner.end() ? 0
                                   : tryCrossingVias(shapes, net_idx, owner_it->second, instances.at(terminal.first)->get_macro());
      if (crossing_vias > 0) {
        connected_components.insert(component);
        ++connected;
        continue;
      }
      // Keep the nearest candidates per target layer.  A single layer (for
      // example a T4M2 stripe crossing the macro) must not crowd out reachable
      // MET4/MET5 targets with larger via rules.
      constexpr int32_t kCandidatesPerLayer = 64;
      std::map<std::string, std::priority_queue<Candidate>> candidates_by_layer;
      for (const auto* pin : shapes) {
        auto* pin_layer = findRoutingLayer(pin->get_layer_name());
        if (pin_layer == nullptr) {
          continue;
        }
        const int32_t pin_span = std::min(pin->get_width(), pin->get_height());
        for (size_t t = 0; t < targets[net_idx].size(); ++t) {
          const auto& target = targets[net_idx][t];
          // Narrow access metal inside a pin aperture instead of expanding it into adjacent OBS.
          const int32_t aperture = pin_span - 2 * std::max(0, pin_layer->get_spacing());
          int32_t width = FPUTIL.alignDown(std::min(aperture >= pin_layer->get_min_width() ? aperture : pin_span, target.get_width()), 2 * grid);
          if (width < pin_layer->get_min_width() || width <= 0) {
            continue;
          }
          // A macro pin cannot host a via landing outside its own metal; skip
          // target layers whose minimum via does not fit the pin aperture.
          if (instance.get_macro()) {
            const int32_t min_via = minVia(pin->get_layer_name(), target.get_layer_name());
            if (min_via > 0 && pin_span < min_via) {
              continue;
            }
          }
          auto& candidates = candidates_by_layer[target.get_layer_name()];
          // Sample both edges as well as the center: the center can be blocked by an OBS.
          for (int32_t px : {pin->get_ll_x() + width / 2, (pin->get_ll_x() + pin->get_ur_x()) / 2, pin->get_ur_x() - width / 2}) {
            for (int32_t py : {pin->get_ll_y() + width / 2, (pin->get_ll_y() + pin->get_ur_y()) / 2, pin->get_ur_y() - width / 2}) {
              px = snap(px);
              py = snap(py);
              if (px - width / 2 < pin->get_ll_x() || py - width / 2 < pin->get_ll_y()) {
                continue;
              }
              int32_t tx = snap(std::clamp(px, std::min(target.get_start_x(), target.get_end_x()),
                                        std::max(target.get_start_x(), target.get_end_x())));
              int32_t ty = snap(std::clamp(py, std::min(target.get_start_y(), target.get_end_y()),
                                        std::max(target.get_start_y(), target.get_end_y())));
              Candidate candidate{int64_t(std::abs(tx - px)) + std::abs(ty - py), t, width, {px, py}, {tx, ty}, pin};
              candidates.push(candidate);
              if (candidates.size() > kCandidatesPerLayer) {
                candidates.pop();
              }
            }
          }
        }
      }
      std::vector<Candidate> ordered;
      for (auto& [layer, candidates] : candidates_by_layer) {
        while (!candidates.empty()) {
          ordered.push_back(candidates.top());
          candidates.pop();
        }
      }
      std::sort(ordered.begin(), ordered.end(), [](const Candidate& lhs, const Candidate& rhs) { return lhs.distance < rhs.distance; });
      bool success = false;
      for (const Candidate& candidate : ordered) {
        if (success) {
          break;
        }
        const auto target = targets[net_idx][candidate.target];
        const auto& pin_layer = candidate.pin->get_layer_name();
        const auto& net = database.get_pg_net_list()[net_idx].get_name();
        std::vector<std::string> access_layers{pin_layer};
        for (const auto& name : config.pg_access_layer_list) {
          if (findRoutingLayer(name) == nullptr) {
            FPLOG.error(Loc::current(), "Unknown PG access layer '", name, "'.");
          }
          if (std::find(access_layers.begin(), access_layers.end(), name) == access_layers.end()) {
            access_layers.push_back(name);
          }
        }
        if (std::find(access_layers.begin(), access_layers.end(), target.get_layer_name()) == access_layers.end()) {
          access_layers.push_back(target.get_layer_name());
        }
        for (const auto& layer : access_layers) {
          const int32_t route_width = std::max(candidate.width, FPUTIL.alignUp(findRoutingLayer(layer)->get_min_width(), 2 * grid));
          for (const auto& manhattan : makeManhattanPathCandidates(candidate.start, candidate.end)) {
            const PlanarCoord& bend = manhattan.bend;
            std::vector<PGSegment> path;
            for (auto [a, b] : {std::pair{candidate.start, bend}, std::pair{bend, candidate.end}}) {
              if (a.get_x() == b.get_x() && a.get_y() == b.get_y()) {
                continue;
              }
              PGSegment line;
              line.set_net_name(net);
              line.set_layer_name(layer);
              line.set_type(pad ? PGSegmentType::kIoWire : PGSegmentType::kBlockWire);
              line.set_width(route_width);
              line.set_start_coord(a.get_x(), a.get_y());
              line.set_end_coord(b.get_x(), b.get_y());
              line.set_generated(true);
              path.push_back(line);
            }
            bool legal = true;
            for (const auto& line : path) {
              if (!geometry.clear(layer, wireRect(line), net_idx, std::max(0, findRoutingLayer(layer)->get_spacing()))) {
                legal = false;
                break;
              }
            }
            auto append_via = [&](const std::string& from, const std::string& to, const PlanarCoord& coord) {
              if (from == to) {
                return true;
              }
              const int32_t rule_min_span = minVia(from, to);
              const bool via_rule_available = rule_min_span > 0;
              const int32_t via_span = std::max(route_width, via_rule_available ? rule_min_span : 1);
              PGSegment via;
              via.set_net_name(net);
              via.set_type(PGSegmentType::kVia);
              via.set_bottom_layer_name(from);
              via.set_top_layer_name(to);
              via.set_start_coord(coord.get_x(), coord.get_y());
              via.set_end_coord(coord.get_x(), coord.get_y());
              via.set_via_width(via_span);
              via.set_via_height(via_span);
              via.set_generated(true);
              const auto via_shapes = FPI.getPGViaShapes(via);
              if (via_shapes.empty() && via_rule_available) {
                return false;
              }
              for (const auto& shape : via_shapes) {
                auto* routing_layer = findRoutingLayer(shape.get_layer_name());
                if (routing_layer == nullptr || !geometry.clear(shape.get_layer_name(), shape, net_idx, std::max(0, routing_layer->get_spacing()))) {
                  return false;
                }
              }
              path.push_back(via);
              return true;
            };
            legal = legal && append_via(pin_layer, layer, candidate.start) && append_via(layer, target.get_layer_name(), candidate.end);
            if (!legal) {
              continue;
            }
            // Commit a complete path only after every wire and every via enclosure passes.
            for (auto& segment : path) {
              database.get_pg_segment_list().push_back(segment);
              index_segment(segment);
            }
            success = true;
            break;
          }
          if (success) {
            break;
          }
        }
      }
      if (success) {
        connected_components.insert(component);
        ++connected;
      } else {
        pending.push_back({component, required_terminal, terminal.first + "/" + terminal.second + " PORT " + std::to_string(port)});
      }
    }
  }
  for (const auto& item : pending) {
    if (connected_components.contains(item.component)) {
      ++connected;
    } else {
      (item.required ? unresolved : optional_unresolved).push_back(item.terminal);
    }
  }
  FPLOG.info(Loc::current(), "PG access: ", connected, " connected ports, ", unresolved.size(), " required unresolved ports, ",
             optional_unresolved.size(), " optional unresolved ports; crossing vias: ", crossing_via_count, ".");
  if (!config.pg_temp_directory_path.empty()) {
    std::ofstream report(config.pg_temp_directory_path + "/pg_connectivity.rpt");
    report << "Connected ports: " << connected << "\nUnresolved ports: " << unresolved.size()
           << "\nOptional unresolved ports: " << optional_unresolved.size() << "\n";
    for (const auto& terminal : unresolved) {
      report << terminal << "\n";
    }
    if (!optional_unresolved.empty()) {
      report << "[optional]\n";
      for (const auto& terminal : optional_unresolved) report << terminal << "\n";
    }
  }
  for (size_t i = 0; i < std::min<size_t>(unresolved.size(), 20); ++i) {
    FPLOG.warn(Loc::current(), "No legal PG access for ", unresolved[i], ".");
  }
  if (!unresolved.empty() && config.pg_require_connected_pins) {
    FPLOG.error(Loc::current(), "PG access incomplete: ", unresolved.size(), " ports. See pg_connectivity.rpt.");
  }
  FPLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

#if 1  // output

void PDNGenerator::repairPGConnectivity(PGModel& pg_model)
{
  std::string repair_layer_name = getRepairStripeLayerName();
  std::string top_layer_name = getRepairTopLayerName(repair_layer_name);
  int32_t repair_width = getRepairStripeWidth(repair_layer_name);
  RoutingLayer* repair_layer = findRoutingLayer(repair_layer_name);
  if (repair_layer_name.empty() || top_layer_name.empty() || repair_width <= 0 || repair_layer == nullptr) {
    return;
  }

  const auto supplied = getSupplyReachability(pg_model);
  auto group_list = buildRepairGroupList(repair_width, repair_layer_name, supplied);
  if (group_list.empty()) {
    return;
  }
  SupplyStripes supplies;
  const auto& segments = FPDM.getDatabase().get_pg_segment_list();
  for (size_t index = 0; index < segments.size(); ++index) {
    const auto& stripe = segments[index];
    if (supplied[index] && stripe.get_type() == PGSegmentType::kStripe && stripe.get_layer_name() == top_layer_name && stripe.is_horizontal()) {
      supplies[stripe.get_net_name()].push_back(wireRect(stripe));
    }
  }
  for (PGRepairGroup& group : group_list) {
    buildRepairCandidateList(group, repair_layer_name, top_layer_name, repair_width, supplies);
  }
  int32_t spacing = std::max(0, repair_layer->get_spacing());
  // Plan competing nets together before publishing any new stripe.
  while (true) {
    for (PGRepairGroup& group : group_list) {
      group.set_selected_idx(-1);
    }
    std::set<int32_t> split_group_idx_set;
    for (const std::vector<int32_t>& group_idx_list : buildRepairComponentList(group_list, spacing)) {
      if (!selectRepairCandidateList(group_list, group_idx_list, spacing)) {
        for (int32_t group_idx : group_idx_list) {
          if (group_list[group_idx].get_rail_rect_list().size() > 1) {
            split_group_idx_set.insert(group_idx);
          }
        }
      }
    }
    if (split_group_idx_set.empty()) {
      break;
    }
    // A shared corridor is only an optimization; individual rails may need different repair positions.
    splitRepairGroupList(group_list, split_group_idx_set, repair_layer_name, top_layer_name, repair_width, supplies);
  }
  for (PGRepairGroup& group : group_list) {
    if (group.get_selected_idx() < 0) {
      FPLOG.warn(Loc::current(), "Failed to jointly repair isolated PDN rails for net '", group.get_net_name(), "' at x=[",
                 group.get_rail_rect().get_ll_x(), ", ", group.get_rail_rect().get_ur_x(), "].");
      continue;
    }
    PGSegment& candidate = group.get_candidate_list()[group.get_selected_idx()];
    candidate.set_generated(true);
    candidate.mark_rail_repair();
    FPDM.getDatabase().get_pg_segment_list().push_back(candidate);
  }
  buildLayerConnect(pg_model);
}

std::string PDNGenerator::getRepairStripeLayerName()
{
  std::string repair_layer_name;
  int32_t repair_layer_order = INT32_MAX;
  for (const PGStripe& pg_stripe : FPDM.getConfig().pg_stripe_list) {
    RoutingLayer* routing_layer = findRoutingLayer(pg_stripe.get_layer_name());
    if (routing_layer == nullptr || routing_layer->get_prefer_direction() != Direction::kVertical) {
      continue;
    }
    if (routing_layer->get_order() < repair_layer_order) {
      repair_layer_order = routing_layer->get_order();
      repair_layer_name = routing_layer->get_name();
    }
  }
  if (repair_layer_name.empty()) {
    for (const PGStripe& pg_stripe : FPDM.getConfig().pg_stripe_list) {
      RoutingLayer* routing_layer = findRoutingLayer(pg_stripe.get_layer_name());
      if (routing_layer == nullptr) {
        continue;
      }
      if (routing_layer->get_order() < repair_layer_order) {
        repair_layer_order = routing_layer->get_order();
        repair_layer_name = routing_layer->get_name();
      }
    }
  }
  return repair_layer_name;
}

std::string PDNGenerator::getRepairTopLayerName(const std::string& repair_layer_name)
{
  RoutingLayer* repair_layer = findRoutingLayer(repair_layer_name);
  if (repair_layer == nullptr) {
    return "";
  }
  std::string top_layer_name;
  int32_t top_layer_order = -1;
  for (const PGStripe& pg_stripe : FPDM.getConfig().pg_stripe_list) {
    RoutingLayer* routing_layer = findRoutingLayer(pg_stripe.get_layer_name());
    if (routing_layer == nullptr || routing_layer->get_order() <= repair_layer->get_order()
        || routing_layer->get_prefer_direction() != Direction::kHorizontal
        || !isLayerPairConfigured(repair_layer_name, routing_layer->get_name())) {
      continue;
    }
    if (routing_layer->get_order() > top_layer_order) {
      top_layer_order = routing_layer->get_order();
      top_layer_name = routing_layer->get_name();
    }
  }
  if (top_layer_name.empty()) {
    for (const PGStripe& pg_stripe : FPDM.getConfig().pg_stripe_list) {
      RoutingLayer* routing_layer = findRoutingLayer(pg_stripe.get_layer_name());
      if (routing_layer == nullptr || routing_layer->get_order() <= repair_layer->get_order()
          || !isLayerPairConfigured(repair_layer_name, routing_layer->get_name())) {
        continue;
      }
      if (routing_layer->get_order() > top_layer_order) {
        top_layer_order = routing_layer->get_order();
        top_layer_name = routing_layer->get_name();
      }
    }
  }
  return top_layer_name;
}

bool PDNGenerator::isLayerPairConfigured(const std::string& first_layer_name, const std::string& second_layer_name) const
{
  for (const PGLayerPair& layer_pair : FPDM.getConfig().pg_layer_pair_list) {
    if ((layer_pair.get_first_layer_name() == first_layer_name && layer_pair.get_second_layer_name() == second_layer_name)
        || (layer_pair.get_first_layer_name() == second_layer_name && layer_pair.get_second_layer_name() == first_layer_name)) {
      return true;
    }
  }
  return false;
}

int32_t PDNGenerator::getRepairStripeWidth(const std::string& layer_name)
{
  int32_t micron_dbu = FPDM.getDatabase().get_micron_dbu();
  for (const PGStripe& pg_stripe : FPDM.getConfig().pg_stripe_list) {
    if (pg_stripe.get_layer_name() != layer_name) {
      continue;
    }
    int32_t width = FPUTIL.transMicronToDBU(pg_stripe.get_width_micron(), micron_dbu);
    if (width > 0) {
      return width;
    }
  }
  RoutingLayer* routing_layer = findRoutingLayer(layer_name);
  return routing_layer == nullptr ? 0 : std::max(routing_layer->get_min_width(), 1);
}

std::vector<PGRepairGroup> PDNGenerator::buildRepairGroupList(int32_t repair_width, const std::string& repair_layer, const std::vector<bool>& supplied)
{
  Database& database = FPDM.getDatabase();
  int32_t max_group_gap = 20 * std::max(1, database.get_micron_dbu());
  const auto& segments = database.get_pg_segment_list();
  std::vector<PGRepairGroup> group_list;
  for (PGNet& pg_net : database.get_pg_net_list()) {
    std::vector<const PGSegment*> isolated_rail_list;
    for (size_t index = 0; index < segments.size(); ++index) {
      const auto& rail = segments[index];
      if (!supplied[index] && rail.get_type() == PGSegmentType::kFollowPin && rail.is_horizontal() && rail.get_net_name() == pg_net.get_name()
          && isLayerPairConfigured(rail.get_layer_name(), repair_layer)
          && viaFits(rail.get_layer_name(), repair_layer, 2 * (repair_width / 2), rail.get_ur_y() - rail.get_ll_y())) {
        isolated_rail_list.push_back(&rail);
      }
    }

    std::sort(isolated_rail_list.begin(), isolated_rail_list.end(), [](const PGSegment* first, const PGSegment* second) {
      if (first->get_ll_x() != second->get_ll_x()) {
        return first->get_ll_x() < second->get_ll_x();
      }
      return first->get_ll_y() < second->get_ll_y();
    });

    std::vector<PGRepairGroup> net_group_list;
    for (const PGSegment* rail : isolated_rail_list) {
      PlanarRect rail_rect = wireRect(*rail);
      bool merged = false;
      for (PGRepairGroup& group : net_group_list) {
        PlanarRect& group_rect = group.get_rail_rect();
        int32_t ll_x = std::max(group_rect.get_ll_x(), rail_rect.get_ll_x());
        int32_t ur_x = std::min(group_rect.get_ur_x(), rail_rect.get_ur_x());
        if (ur_x - ll_x >= repair_width && rail_rect.get_ll_y() <= group_rect.get_ur_y() + max_group_gap
            && group_rect.get_ll_y() <= rail_rect.get_ur_y() + max_group_gap) {
          // A straight repair must fit every rail, not just their bounding union.
          group.set_rail_rect(PlanarRect(ll_x, std::min(group_rect.get_ll_y(), rail_rect.get_ll_y()), ur_x,
                                        std::max(group_rect.get_ur_y(), rail_rect.get_ur_y())));
          group.get_rail_rect_list().push_back(rail_rect);
          merged = true;
          break;
        }
      }
      if (!merged) {
        PGRepairGroup group;
        group.set_net_name(pg_net.get_name());
        group.set_rail_rect(rail_rect);
        group.get_rail_rect_list().push_back(rail_rect);
        net_group_list.push_back(group);
      }
    }
    group_list.insert(group_list.end(), net_group_list.begin(), net_group_list.end());
  }
  std::sort(group_list.begin(), group_list.end(), [](const PGRepairGroup& first, const PGRepairGroup& second) {
    if (first.get_net_name() != second.get_net_name()) {
      return first.get_net_name() < second.get_net_name();
    }
    if (first.get_rail_rect().get_ll_x() != second.get_rail_rect().get_ll_x()) {
      return first.get_rail_rect().get_ll_x() < second.get_rail_rect().get_ll_x();
    }
    return first.get_rail_rect().get_ll_y() < second.get_rail_rect().get_ll_y();
  });
  return group_list;
}

void PDNGenerator::buildRepairCandidateList(PGRepairGroup& group, const std::string& repair_layer_name, const std::string& top_layer_name, int32_t repair_width,
                                            const SupplyStripes& supplies, const std::vector<int32_t>& inherited_x_list)
{
  Database& database = FPDM.getDatabase();
  RoutingLayer& layer = *findRoutingLayer(repair_layer_name);
  PlanarRect& rail_rect = group.get_rail_rect();
  group.get_candidate_list().clear();
  int32_t grid = std::max(1, database.get_manufacture_grid());
  int32_t min_x = FPUTIL.alignUp(rail_rect.get_ll_x() + repair_width / 2, grid);
  int32_t max_x = FPUTIL.alignDown(rail_rect.get_ur_x() - repair_width / 2, grid);
  const auto targets = supplies.find(group.get_net_name());
  if (min_x > max_x || targets == supplies.end()) {
    return;
  }

  int32_t center_x = FPUTIL.alignDown((min_x + max_x) / 2, grid);
  int32_t step = FPUTIL.alignUp(repair_width + std::max(0, layer.get_spacing()), grid);
  std::vector<int32_t> x_list{center_x, min_x, max_x};
  auto add_x = [&](int32_t x) {
    if (min_x <= x && x <= max_x && x % grid == 0) {
      x_list.push_back(x);
    }
  };
  for (const auto& target : targets->second) {
    add_x(FPUTIL.alignUp(target.get_ll_x(), grid));
    add_x(FPUTIL.alignDown(target.get_ur_x(), grid));
    add_x(FPUTIL.alignUp(target.get_ll_x() + repair_width / 2, grid));
    add_x(FPUTIL.alignDown(target.get_ur_x() - repair_width / 2, grid));
  }
  for (int32_t x : inherited_x_list) {
    add_x(x);
  }
  for (auto* macro : _placed_macro_list) {
    if (getMacroTopLayerOrder(*macro) >= layer.get_order()) {
      const PlanarRect rect
          = getMacroPGBlockageRect(*macro, FPI.getRoutingLayerSpacing(layer.get_name(), repair_width, FPDM.getDatabase().get_core().get_height()));
      add_x(FPUTIL.alignDown(rect.get_ll_x() - repair_width / 2, grid));
      add_x(FPUTIL.alignUp(rect.get_ur_x() + repair_width / 2, grid));
    }
  }
  for (int32_t offset = 0; offset <= max_x - min_x; offset += step) {
    x_list.push_back(min_x + offset);
    x_list.push_back(max_x - offset);
  }
  // Include clearance boundaries so narrow legal slots do not depend on the sampling pitch.
  for (const PGSegment& segment : database.get_pg_segment_list()) {
    if (!segment.is_line() || segment.get_layer_name() != repair_layer_name || segment.get_net_name() == group.get_net_name()) {
      continue;
    }
    PlanarRect rect = wireRect(segment);
    int32_t left_x = FPUTIL.alignDown(rect.get_ll_x() - std::max(0, layer.get_spacing()) - repair_width / 2, grid);
    int32_t right_x = FPUTIL.alignUp(rect.get_ur_x() + std::max(0, layer.get_spacing()) + repair_width / 2, grid);
    add_x(left_x);
    add_x(right_x);
  }
  for (int32_t x = min_x; x <= max_x; x += FPUTIL.alignUp(repair_width, grid)) {
    x_list.push_back(x);
  }
  int32_t track_pitch = layer.get_prefer_track_pitch();
  if (track_pitch > 0) {
    int32_t start_x = layer.get_prefer_track_offset() + FPUTIL.alignUp(min_x - layer.get_prefer_track_offset(), track_pitch);
    for (int32_t x = start_x; x <= max_x; x += track_pitch) {
      if (x % grid == 0) {
        x_list.push_back(x);
      }
    }
  }
  std::sort(x_list.begin(), x_list.end(), [center_x](int32_t first, int32_t second) {
    if (std::abs(first - center_x) != std::abs(second - center_x)) {
      return std::abs(first - center_x) < std::abs(second - center_x);
    }
    return first < second;
  });
  x_list.erase(std::unique(x_list.begin(), x_list.end()), x_list.end());

  for (int32_t x : x_list) {
    std::set<std::pair<int32_t, int32_t>> spans;
    for (const auto& target : targets->second) {
      const int32_t y1 = std::min(rail_rect.get_ll_y(), target.get_ll_y());
      const int32_t y2 = std::max(rail_rect.get_ur_y(), target.get_ur_y());
      const int32_t overlap_width = std::min(x + repair_width / 2, target.get_ur_x()) - std::max(x - repair_width / 2, target.get_ll_x());
      if (viaFits(repair_layer_name, top_layer_name, overlap_width, target.get_height())) {
        spans.emplace(y2 - y1, y1);
      }
    }
    for (const auto& [length, y1] : spans) {
      const int32_t y2 = y1 + length;
      if (!isRepairSegmentLegal(group.get_net_name(), repair_layer_name, repair_width, x, y1, y2)) {
        continue;
      }
      auto& candidates = group.get_candidate_list();
      if (std::any_of(candidates.begin(), candidates.end(),
                      [&](const PGSegment& existing) { return existing.get_start_x() == x && y1 <= existing.get_start_y() && existing.get_end_y() <= y2; })) {
        continue;
      }
      PGSegment& candidate = candidates.emplace_back();
      candidate.set_net_name(group.get_net_name());
      candidate.set_layer_name(repair_layer_name);
      candidate.set_type(PGSegmentType::kStripe);
      candidate.set_width(repair_width);
      candidate.set_start_coord(x, y1);
      candidate.set_end_coord(x, y2);
    }
  }
}

bool PDNGenerator::isRepairSegmentLegal(const std::string& net_name, const std::string& layer_name, int32_t width, int32_t x, int32_t y1,
                                       int32_t y2)
{
  if (y1 == y2 || width <= 0) {
    return false;
  }
  if (!getMacroBlockageIntervalList(layer_name, width, x, y1, x, y2).empty()) {
    return false;
  }
  RoutingLayer* routing_layer = findRoutingLayer(layer_name);
  int32_t spacing = routing_layer == nullptr ? 0 : std::max(0, routing_layer->get_spacing());
  PlanarRect repair_rect(x - width / 2, std::min(y1, y2), x + width / 2, std::max(y1, y2));
  for (const PGSegment& pg_segment : FPDM.getDatabase().get_pg_segment_list()) {
    if (!pg_segment.is_line() || pg_segment.get_net_name() == net_name || pg_segment.get_layer_name() != layer_name) {
      continue;
    }
    PlanarRect segment_rect = wireRect(pg_segment);
    if (isRepairRectConflict(repair_rect, segment_rect, spacing)) {
      return false;
    }
  }
  return true;
}

std::vector<std::vector<int32_t>> PDNGenerator::buildRepairComponentList(const std::vector<PGRepairGroup>& group_list, int32_t spacing)
{
  PGConnectivity connectivity(static_cast<int32_t>(group_list.size()));
  std::vector<PlanarRect> bounds;
  for (const PGRepairGroup& group : group_list) {
    PlanarRect rect = group.get_rail_rect();
    for (const PGSegment& candidate : group.get_candidate_list()) {
      rect.set_rect(std::min(rect.get_ll_x(), candidate.get_ll_x()), std::min(rect.get_ll_y(), candidate.get_ll_y()),
                    std::max(rect.get_ur_x(), candidate.get_ur_x()), std::max(rect.get_ur_y(), candidate.get_ur_y()));
    }
    bounds.push_back(rect);
  }
  for (int32_t first = 0; first < static_cast<int32_t>(group_list.size()); first++) {
    for (int32_t second = first + 1; second < static_cast<int32_t>(group_list.size()); second++) {
      if (group_list[first].get_net_name() != group_list[second].get_net_name() && isRepairRectConflict(bounds[first], bounds[second], spacing)) {
        connectivity.connect(first, second);
      }
    }
  }
  std::map<int32_t, std::vector<int32_t>> component_map;
  for (int32_t idx = 0; idx < static_cast<int32_t>(group_list.size()); idx++) {
    component_map[connectivity.getRoot(idx)].push_back(idx);
  }
  std::vector<std::vector<int32_t>> component_list;
  for (auto& [root, group_idx_list] : component_map) {
    component_list.push_back(std::move(group_idx_list));
  }
  return component_list;
}

bool PDNGenerator::isRepairRectConflict(const PlanarRect& first, const PlanarRect& second, int32_t spacing)
{
  return first.get_ll_x() < second.get_ur_x() + spacing && second.get_ll_x() < first.get_ur_x() + spacing
         && first.get_ll_y() < second.get_ur_y() + spacing && second.get_ll_y() < first.get_ur_y() + spacing;
}

bool PDNGenerator::selectRepairCandidateList(std::vector<PGRepairGroup>& group_list, const std::vector<int32_t>& group_idx_list, int32_t spacing)
{
  int32_t next_idx = -1;
  std::vector<int32_t> next_candidate_list;
  // Forward checking avoids committing a stripe that leaves another net no legal candidate.
  for (int32_t group_idx : group_idx_list) {
    PGRepairGroup& group = group_list[group_idx];
    if (group.get_selected_idx() >= 0) {
      continue;
    }
    std::vector<int32_t> candidate_list;
    for (int32_t idx = 0; idx < static_cast<int32_t>(group.get_candidate_list().size()); idx++) {
      if (isRepairCandidateCompatible(group.get_candidate_list()[idx], group_list, group_idx_list, spacing)) {
        candidate_list.push_back(idx);
      }
    }
    if (candidate_list.empty()) {
      return false;
    }
    if (next_idx < 0 || candidate_list.size() < next_candidate_list.size()) {
      next_idx = group_idx;
      next_candidate_list = std::move(candidate_list);
    }
  }
  if (next_idx < 0) {
    return true;
  }
  PGRepairGroup& next = group_list[next_idx];
  for (int32_t candidate_idx : next_candidate_list) {
    next.set_selected_idx(candidate_idx);
    if (selectRepairCandidateList(group_list, group_idx_list, spacing)) {
      return true;
    }
    next.set_selected_idx(-1);
  }
  return false;
}

bool PDNGenerator::isRepairCandidateCompatible(const PGSegment& candidate, const std::vector<PGRepairGroup>& group_list,
                                              const std::vector<int32_t>& group_idx_list, int32_t spacing)
{
  for (int32_t group_idx : group_idx_list) {
    const PGRepairGroup& group = group_list[group_idx];
    if (group.get_selected_idx() < 0 || group.get_net_name() == candidate.get_net_name()) {
      continue;
    }
    if (isRepairRectConflict(wireRect(candidate), wireRect(group.get_candidate_list()[group.get_selected_idx()]), spacing)) {
      return false;
    }
  }
  return true;
}

void PDNGenerator::splitRepairGroupList(std::vector<PGRepairGroup>& group_list, const std::set<int32_t>& split_group_idx_set,
                                        const std::string& repair_layer_name, const std::string& top_layer_name, int32_t repair_width,
                                        const SupplyStripes& supplies)
{
  std::vector<PGRepairGroup> split_group_list;
  for (int32_t group_idx = 0; group_idx < static_cast<int32_t>(group_list.size()); group_idx++) {
    PGRepairGroup& group = group_list[group_idx];
    if (!split_group_idx_set.contains(group_idx)) {
      split_group_list.push_back(std::move(group));
      continue;
    }
    std::vector<int32_t> inherited_x_list;
    for (const PGSegment& candidate : group.get_candidate_list()) {
      inherited_x_list.push_back(candidate.get_start_x());
    }
    for (const PlanarRect& rail_rect : group.get_rail_rect_list()) {
      PGRepairGroup split_group;
      split_group.set_net_name(group.get_net_name());
      split_group.set_rail_rect(rail_rect);
      split_group.get_rail_rect_list().push_back(rail_rect);
      buildRepairCandidateList(split_group, repair_layer_name, top_layer_name, repair_width, supplies, inherited_x_list);
      split_group_list.push_back(std::move(split_group));
    }
  }
  group_list = std::move(split_group_list);
}

std::vector<bool> PDNGenerator::getSupplyReachability(const PGModel& pg_model)
{
  const auto& segments = FPDM.getDatabase().get_pg_segment_list();
  PGConnectivity connectivity = buildPGConnectivity();
  std::set<int32_t> supply_root_set;
  const std::string& supply_layer = pg_model.get_power_layer_pair().get_second_layer_name();
  for (int32_t idx = 0; idx < static_cast<int32_t>(segments.size()); idx++) {
    const PGSegment& segment = segments[idx];
    if (segment.get_type() == PGSegmentType::kStripe && (supply_layer.empty() || segment.get_layer_name() == supply_layer)) {
      supply_root_set.insert(connectivity.getRoot(idx));
    }
  }
  std::vector<bool> supplied(segments.size());
  for (size_t index = 0; index < segments.size(); ++index) {
    supplied[index] = supply_root_set.contains(connectivity.getRoot(index));
  }
  return supplied;
}

void PDNGenerator::validatePGConnectivity(PGModel& pg_model)
{
  auto& database = FPDM.getDatabase();
  const auto& segments = database.get_pg_segment_list();
  const auto supplied = getSupplyReachability(pg_model);
  int32_t isolated_rail_num = 0;
  for (int32_t idx = 0; idx < static_cast<int32_t>(segments.size()); idx++) {
    const PGSegment& segment = segments[idx];
    if (segment.get_type() != PGSegmentType::kFollowPin || supplied[idx]) {
      continue;
    }
    if (isolated_rail_num == 0) {
      FPLOG.warn(Loc::current(), "Unconnected PDN rail: net=", segment.get_net_name(), " layer=", segment.get_layer_name(), " rect=(",
                 segment.get_ll_x(), ",", segment.get_ll_y(), ")-(", segment.get_ur_x(), ",", segment.get_ur_y(), ").");
    }
    isolated_rail_num++;
  }
  if (isolated_rail_num > 0) {
    FPLOG.error(Loc::current(), "Found ", isolated_rail_num,
                " PDN follow-pin rail segment(s) without a physical connection to the supply mesh. Floorplan output is stopped.");
  }

  int32_t missing_rail_num = 0;
  std::string first_missing_instance_name;
  for (const Instance& instance : database.get_instance_list()) {
    if (!instance.get_placed() || instance.get_macro() || instance.is_delete_instance() || !instance.is_new_instance() || instance.get_width() <= 0
        || instance.get_height() <= 0) {
      continue;
    }
    auto master_iter = database.get_cell_master_map().find(instance.get_master_name());
    if (master_iter == database.get_cell_master_map().end()) {
      continue;
    }
    const CellMaster& master = master_iter->second;
    if (master.get_pad() || master.get_pad_filler() || master.get_corner()) {
      continue;
    }
    const Row* instance_row = nullptr;
    for (const Row& row : database.get_row_list()) {
      if (row.get_y() == instance.get_y() && row.get_ll_x() <= instance.get_x() && instance.get_x() + instance.get_width() <= row.get_ur_x()
          && instance.get_y() + instance.get_height() <= row.get_ur_y()) {
        instance_row = &row;
        break;
      }
    }
    if (instance_row == nullptr) {
      missing_rail_num++;
      if (first_missing_instance_name.empty()) {
        first_missing_instance_name = instance.get_name();
      }
      continue;
    }
    bool flat_row = instance_row->get_orient() == PlacementOrientation::kN || instance_row->get_orient() == PlacementOrientation::kFN;
    const std::string& bottom_net_name = flat_row ? pg_model.get_default_ground_net_name() : pg_model.get_default_power_net_name();
    const std::string& top_net_name = flat_row ? pg_model.get_default_power_net_name() : pg_model.get_default_ground_net_name();
    int32_t instance_ll_x = instance.get_x();
    int32_t instance_ur_x = instance.get_x() + instance.get_width();
    auto has_rail = [&](const std::string& net_name, int32_t y_coord) {
      for (const PGSegment& pg_segment : database.get_pg_segment_list()) {
        if (pg_segment.get_type() != PGSegmentType::kFollowPin || pg_segment.get_net_name() != net_name || pg_segment.get_start_y() != y_coord) {
          continue;
        }
        PlanarRect rail_rect = wireRect(pg_segment);
        if (rail_rect.get_ll_x() <= instance_ll_x && instance_ur_x <= rail_rect.get_ur_x()) {
          return true;
        }
      }
      return false;
    };
    if (!has_rail(bottom_net_name, instance_row->get_y()) || !has_rail(top_net_name, instance_row->get_ur_y())) {
      missing_rail_num++;
      if (first_missing_instance_name.empty()) {
        first_missing_instance_name = instance.get_name();
      }
    }
  }
  if (missing_rail_num > 0) {
    FPLOG.error(Loc::current(), "Found ", missing_rail_num, " placed phy cell(s) outside usable rows or without complete PDN rail coverage, first: ",
                first_missing_instance_name, ". Floorplan output is stopped.");
  }
}

PGConnectivity PDNGenerator::buildPGConnectivity()
{
  Database& database = FPDM.getDatabase();
  std::vector<PGSegment>& segments = database.get_pg_segment_list();
  PGConnectivity connectivity(static_cast<int32_t>(segments.size()));
  std::map<std::string, PGGeometryIndex> net_geometry_map;
  for (int32_t idx = 0; idx < static_cast<int32_t>(segments.size()); idx++) {
    PGSegment& segment = segments[idx];
    std::vector<InstancePinShape> shapes;
    if (segment.is_line()) {
      InstancePinShape shape;
      shape.set_layer_name(segment.get_layer_name());
      PlanarRect rect = wireRect(segment);
      shape.set_rect(rect.get_ll_x(), rect.get_ll_y(), rect.get_ur_x(), rect.get_ur_y());
      shapes.push_back(shape);
    } else if (segment.get_type() == PGSegmentType::kVia) {
      shapes = FPI.getPGViaShapes(segment);
      // Geometry-only clients have no IDB technology; use their explicit stack footprint.
      if (shapes.empty() && FPI.getPGViaMinSize(segment.get_bottom_layer_name(), segment.get_top_layer_name()) == std::make_pair(0, 0)) {
        for (const std::string& layer : {segment.get_bottom_layer_name(), segment.get_top_layer_name()}) {
          InstancePinShape shape;
          shape.set_layer_name(layer);
          shape.set_rect(segment.get_start_x() - segment.get_via_width() / 2, segment.get_start_y() - segment.get_via_height() / 2,
                         segment.get_start_x() + segment.get_via_width() / 2, segment.get_start_y() + segment.get_via_height() / 2);
          shapes.push_back(shape);
        }
      }
    }
    PGGeometryIndex& geometry = net_geometry_map.try_emplace(segment.get_net_name(), std::max(1, database.get_micron_dbu() * 10)).first->second;
    for (const InstancePinShape& shape : shapes) {
      for (int32_t other_idx : geometry.touching(shape.get_layer_name(), shape)) {
        connectivity.connect(idx, other_idx);
      }
      geometry.add(shape.get_layer_name(), shape, idx);
    }
  }
  return connectivity;
}

void PDNGenerator::outputPowerLocation(PGModel& pg_model)
{
  Monitor monitor;
  FPLOG.info(Loc::current(), "Starting...");

  int32_t micron_dbu = FPDM.getDatabase().get_micron_dbu();
  const auto& io_connect = FPDM.getConfig().pg_io_core_connect;
  const auto& pads = pg_model.get_io_power_locations();
  if (io_connect.enabled) {
    for (const auto& net : io_connect.nets) {
      if (std::none_of(pads.begin(), pads.end(), [&](const auto& entry) { return entry.second.net_name == net; })) {
        FPLOG.error(Loc::current(), "Cannot write power.ploc: no connected IO power cell for net '", net, "'.");
      }
    }
  }
  std::ofstream* power_file = FPUTIL.getOutputFileStream(FPUTIL.getString(FPDM.getConfig().pg_temp_directory_path, "power.ploc"));
  power_file->precision(std::numeric_limits<double>::max_digits10);
  FPUTIL.pushStream(power_file, "# name x_um y_um layer net\n");
  for (auto& [net_name, coord_set] : pg_model.get_power_net_coord_map()) {
    int32_t source_idx = 0;
    for (const auto& [x, y] : coord_set) {
      FPUTIL.pushStream(power_file, net_name, "_", source_idx++, " ", x / 1.0 / micron_dbu, " ", y / 1.0 / micron_dbu, " ",
                        pg_model.get_power_layer_pair().get_second_layer_name(), " ", net_name, "\n");
    }
  }
  if (io_connect.enabled) {
    power_file->precision(std::numeric_limits<double>::digits10);
    for (const auto& [name, pad] : pads) {
      FPUTIL.pushStream(power_file, name, " ", static_cast<double>(pad.x) / micron_dbu, " ", static_cast<double>(pad.y) / micron_dbu, " ", pad.layer_name,
                        " ", pad.net_name, "\n");
    }
  }
  FPUTIL.closeFileStream(power_file);

  FPLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

#endif

// private

PDNGenerator* PDNGenerator::_pg_instance = nullptr;

}  // namespace ifp
