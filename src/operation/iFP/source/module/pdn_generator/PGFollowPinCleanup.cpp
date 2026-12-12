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
#include "PDNGenerator.hpp"
#include "PGGeometry.hpp"
#include "PGIntervals.hpp"
#include "Utility.hpp"

namespace ifp {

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

void PDNGenerator::pruneUnneededMacroGapStripes()
{
  Database& database = FPDM.getDatabase();
  auto& segments = database.get_pg_segment_list();
  if (segments.empty()) {
    return;
  }

  const int32_t bin_size = std::max(1, database.get_micron_dbu() * 64);
  const bool technology_rules = hasTechnologyViaRules();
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
      for (const auto& shape : viaLayerShapes(segment, technology_rules)) {
        segment_shapes[index].emplace_back(shape.get_layer_name(), shape);
      }
    }
    for (const auto& [layer, rect] : segment_shapes[index]) {
      segment_geometry.add(layer, rect, net, static_cast<int32_t>(index));
    }
  }

  forEachPlacedPGPin(database, [&](const std::string& layer, const PlanarRect& rect, int32_t net) { pin_geometry.add(layer, rect, net); });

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
            if (connected.is_line() && upper_layers.contains(layer_name) && connected.get_type() == PGSegmentType::kStripe && !connected.is_rail_repair()) {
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
    }
  }

  if (removed_stripe_count == 0) {
    return;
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

}  // namespace ifp
