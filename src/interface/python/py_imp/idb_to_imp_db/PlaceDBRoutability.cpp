/**
 * @file   PlaceDBRoutability.cpp
 * @brief  Routability export without Python types (moved from
 *         PyPlaceDBRoutbility.cpp PyPlaceDB::init_routability, unchanged
 *         arithmetic)
 */

#include "PlaceDBRoutability.h"

#include <algorithm>
#include <cmath>

#include "IdbDesign.h"
#include "IdbEnum.h"
#include "IdbInstance.h"
#include "IdbLayout.h"
#include "IdbPins.h"
#include "PlaceDB.h"
#include "PlaceDBGeometry.h"
#include "idm.h"
#include "utility/logger/Logger.hpp"

namespace python_interface {

using namespace idb;

PlaceDBRoutability PlaceDBRoutability::build(idm::DataManager* db, const PlaceDB& geometry, int numRoutingGridsX,
                                             int numRoutingGridsY)
{
  PlaceDBRoutability r;
  r.num_routing_grids_x = numRoutingGridsX;
  r.num_routing_grids_y = numRoutingGridsY;
  auto& num_routing_grids_x = r.num_routing_grids_x;
  auto& num_routing_grids_y = r.num_routing_grids_y;
  auto& routing_grid_xl = r.routing_grid_xl;
  auto& routing_grid_yl = r.routing_grid_yl;
  auto& routing_grid_xh = r.routing_grid_xh;
  auto& routing_grid_yh = r.routing_grid_yh;
  auto& routing_grids_size_x = r.routing_grids_size_x;
  auto& routing_grids_size_y = r.routing_grids_size_y;
  auto& min_wire_widths = r.min_wire_widths;
  auto& min_wire_spacings = r.min_wire_spacings;
  auto& unit_horizontal_capacities = r.unit_horizontal_capacities;
  auto& unit_vertical_capacities = r.unit_vertical_capacities;
  const int32_t xl = geometry.xl, yl = geometry.yl, xh = geometry.xh, yh = geometry.yh;
  // The same fixed-first instance order as the geometry snapshot.
  std::vector<IdbInstance*> inst_resort_list = db->get_idb_design()->get_instance_list()->get_instance_list();
  std::stable_sort(inst_resort_list.begin(), inst_resort_list.end(),
                   [](IdbInstance* a, IdbInstance* b) { return isPlacementFixed(a) < isPlacementFixed(b); });
  routing_grid_xl = xl;
  routing_grid_yl = yl;
  routing_grid_xh = xh;
  routing_grid_yh = yh;
  routing_grids_size_x = std::ceil((routing_grid_xh - routing_grid_xl) / num_routing_grids_x);
  routing_grids_size_y = std::ceil((routing_grid_yh - routing_grid_yl) / num_routing_grids_y);
  routing_grid_xh = routing_grid_xl + num_routing_grids_x * routing_grids_size_x;
  routing_grid_yh = routing_grid_yl + num_routing_grids_y * routing_grids_size_y;

  for (index_type layer_idx = 0; layer_idx < db->get_idb_layout()->get_layers()->get_routing_layers_number(); ++layer_idx) {
    auto idb_layer = db->get_idb_layout()->get_layers()->get_routing_layers().at(layer_idx);
    idb::IdbLayerRouting* idb_routing_layer = dynamic_cast<idb::IdbLayerRouting*>(idb_layer);
    if (idb_routing_layer != nullptr) {
      int32_t min_w = idb_routing_layer->get_min_width();
      if (min_w <= 0) {
        min_w = idb_routing_layer->get_width();
      }
      if (min_w <= 0 && !idb_routing_layer->get_track_grid_list().empty()) {
        auto* track = idb_routing_layer->get_track_grid_list().front()->get_track();
        if (track) {
          min_w = track->get_width();
        }
      }
      min_wire_widths.push_back(min_w);

      int32_t min_sp = 0;
      if (min_w > 0) {
        min_sp = idb_routing_layer->get_spacing(min_w);
      }
      if (min_sp <= 0 && !idb_routing_layer->get_track_grid_list().empty()) {
        auto* track = idb_routing_layer->get_track_grid_list().front()->get_track();
        if (track) {
          int32_t pitch = track->get_pitch();
          if (pitch > min_w) {
            min_sp = pitch - min_w;
          }
        }
      }
      min_wire_spacings.push_back(min_sp);

      int64_t track_num_x = 0;
      int64_t track_num_y = 0;
      for (IdbTrackGrid* track_grid : idb_routing_layer->get_track_grid_list()) {
        auto idb_track_grid = track_grid->get_track();
        int track_num = track_grid->get_track_num();
        if (idb_track_grid->is_track_vertical()) {
          track_num_x += track_num;
        } else if (idb_track_grid->is_track_horizontal()) {
          track_num_y += track_num;
        }
      }

      double total_x = routing_grid_xh - routing_grid_xl;
      double total_y = routing_grid_yh - routing_grid_yl;
      double unit_h = (total_y > 0) ? (1.0 * track_num_y / total_y) : 0.0;
      double unit_v = (total_x > 0) ? (1.0 * track_num_x / total_x) : 0.0;
      unit_horizontal_capacities.push_back(unit_h);
      unit_vertical_capacities.push_back(unit_v);
    } else {
      min_wire_widths.push_back(0);
      min_wire_spacings.push_back(0);
      unit_horizontal_capacities.push_back(0.0);
      unit_vertical_capacities.push_back(0.0);
    }
  }
  // this is slightly different from db.routingGridOrigin
  // to be consistent with global placement
  int all_layer_num = db->get_idb_layout()->get_layers()->get_routing_layers_number();
  double routing_grid_area = routing_grids_size_x * routing_grids_size_y;
  std::vector<int> initial_horizontal_routing_map(all_layer_num * num_routing_grids_x * num_routing_grids_y, 0);
  std::vector<int> initial_vertical_routing_map(initial_horizontal_routing_map.size(), 0);

  for (unsigned int i = 0; i < inst_resort_list.size(); ++i) {
    IdbInstance* node = inst_resort_list.at(i);
    // Macro const& macro = db.macro(db.macroId(node));
    // else if (macro.className() != "DREAMPlace.PlaceBlockage") // fixed cells are special cases, skip placement blockages (looks like
    // ISPD2015 benchmarks do not process placement blockages)

    if (isPlacementFixed(node)) {
      // Macro const& macro = db.macro(db.macroId(node));
      // ECCLOG.info(ecc::Loc::current(), "PyPlaceDB detects fixed cell.");
      for (auto obs : node->get_cell_master()->get_obs_list()) {
        Box box(node->get_coordinate()->get_x(), node->get_coordinate()->get_y(), node->get_bounding_box()->get_high_x(),
                node->get_bounding_box()->get_high_y());
        // Box box(node.xl + obs_box.xl, node.yl + obs_box.yl, node.xl + obs_box.xh, node.yl + obs_box.yh);
        index_type grid_index_xl = std::max(int((box.xl - routing_grid_xl) / routing_grids_size_x), 0);
        index_type grid_index_yl = std::max(int((box.yl - routing_grid_yl) / routing_grids_size_y), 0);
        index_type grid_index_xh = std::min(unsigned((box.xh - routing_grid_xl) / routing_grids_size_x) + 1, num_routing_grids_x);
        index_type grid_index_yh = std::min(unsigned((box.yh - routing_grid_yl) / routing_grids_size_y) + 1, num_routing_grids_y);
        for (index_type k = grid_index_xl; k < grid_index_xh; ++k) {
          coordinate_type grid_xl = routing_grid_xl + k * routing_grids_size_x;
          coordinate_type grid_xh = grid_xl + routing_grids_size_x;
          for (index_type h = grid_index_yl; h < grid_index_yh; ++h) {
            coordinate_type grid_yl = routing_grid_yl + h * routing_grids_size_y;
            coordinate_type grid_yh = grid_yl + routing_grids_size_y;
            Box grid_box(grid_xl, grid_yl, grid_xh, grid_yh);
            for (auto obs_layer : obs->get_obs_layer_list()) {
              if (obs_layer->get_shape()->get_layer() == nullptr) {
                ECCLOG.info(ecc::Loc::current(), "continue because obs_layer->get_shape()->get_layer() is nullptr");
                continue;
              }
              int layer_idx = obs_layer->get_shape()->get_layer()->get_id();
              index_type index = layer_idx * num_routing_grids_x * num_routing_grids_y + (k * num_routing_grids_y + h);
              double intersect_ratio = intersectArea(box, grid_box) / routing_grid_area;
              // dreamplaceAssert(intersect_ratio <= 1);
              auto idb_layer = db->get_idb_layout()->get_layers()->get_routing_layers().at(layer_idx);
              idb::IdbLayerRouting* idb_routing_layer = dynamic_cast<idb::IdbLayerRouting*>(idb_layer);
              if (idb_routing_layer->get_track_grid_list().empty()) {
                continue;
              }
              for (IdbTrackGrid* track_grid : idb_routing_layer->get_track_grid_list()) {
                auto idb_track_grid = track_grid->get_track();
                int track_num = track_grid->get_track_num();
                if (idb_track_grid->get_direction() == idb::IdbTrackDirection::kDirectionX) {
                  initial_vertical_routing_map[index] += ceil(intersect_ratio * track_num);
                  // track_axis.get_x_grid_list().push_back(track_grid);
                } else if (idb_track_grid->get_direction() == idb::IdbTrackDirection::kDirectionY) {
                  // int track_num = static_cast<int32_t>((routing_grid_xh - routing_grid_xl) / track_pitch);
                  initial_horizontal_routing_map[index] += ceil(intersect_ratio * track_num);
                  // track_axis.get_y_grid_list().push_back(track_grid);
                }
              }
            }
            // ECCLOG.info(ecc::Loc::current(), "Instance ", node->get_name(), ", coordinate (",
            //              node->get_coordinate()->get_x(), ", ", node->get_coordinate()->get_y(), ", ",
            //              node->get_bounding_box()->get_high_x(), ", ", node->get_bounding_box()->get_high_y(), ").");
          }
        }
      }
    }
  }

  for (auto blockage : db->get_idb_design()->get_blockage_list()->get_blockage_list()) {
    if (!blockage->is_routing_blockage()) {
      continue;
    }
    IdbRoutingBlockage* routing_blockage = dynamic_cast<IdbRoutingBlockage*>(blockage);
    // auto rect = routing_blockage->get_rect();

    index_type layer = routing_blockage->get_layer()->get_id();
    idb::IdbLayerRouting* idb_routing_layer = dynamic_cast<idb::IdbLayerRouting*>(routing_blockage->get_layer());
    for (auto rect : blockage->get_rect_list()) {
      // convert to absolute box
      Box box(rect->get_low_x(), rect->get_low_y(), rect->get_high_x(), rect->get_high_y());
      index_type grid_index_xl = std::max(int((box.xl - routing_grid_xl) / routing_grids_size_x), 0);
      index_type grid_index_yl = std::max(int((box.yl - routing_grid_yl) / routing_grids_size_y), 0);
      index_type grid_index_xh = std::min(unsigned((box.xh - routing_grid_xl) / routing_grids_size_x) + 1, num_routing_grids_x);
      index_type grid_index_yh = std::min(unsigned((box.yh - routing_grid_yl) / routing_grids_size_y) + 1, num_routing_grids_y);
      for (index_type k = grid_index_xl; k < grid_index_xh; ++k) {
        coordinate_type grid_xl = routing_grid_xl + k * routing_grids_size_x;
        coordinate_type grid_xh = grid_xl + routing_grids_size_x;
        for (index_type h = grid_index_yl; h < grid_index_yh; ++h) {
          coordinate_type grid_yl = routing_grid_yl + h * routing_grids_size_y;
          coordinate_type grid_yh = grid_yl + routing_grids_size_y;
          Box grid_box(grid_xl, grid_yl, grid_xh, grid_yh);
          index_type index = layer * num_routing_grids_x * num_routing_grids_y + (k * num_routing_grids_y + h);
          double intersect_ratio = intersectArea(box, grid_box) / routing_grid_area;
          // dreamplaceAssert(intersect_ratio <= 1);
          for (IdbTrackGrid* track_grid : idb_routing_layer->get_track_grid_list()) {
            auto idb_track_grid = track_grid->get_track();
            int track_num = track_grid->get_track_num();
            if (idb_track_grid->get_direction() == idb::IdbTrackDirection::kDirectionX) {
              // track_axis.get_x_grid_list().push_back(track_grid);
              initial_vertical_routing_map[index] += ceil(intersect_ratio * track_num);
            } else if (idb_track_grid->get_direction() == idb::IdbTrackDirection::kDirectionY) {
              // int track_num = static_cast<int32_t>((routing_grid_xh - routing_grid_xl) / track_pitch);
              initial_horizontal_routing_map[index] += ceil(intersect_ratio * track_num);
              // track_axis.get_y_grid_list().push_back(track_grid);
            }
          }
          // initial_horizontal_routing_map[index] += ceil(intersect_ratio * db.numRoutingTracks(PlanarDirectEnum::HORIZONTAL, layer));
          // initial_vertical_routing_map[index] += ceil(intersect_ratio * db.numRoutingTracks(PlanarDirectEnum::VERTICAL, layer));
          if (layer == 2) {
            // dreamplaceAssert(db.numRoutingTracks(PlanarDirectEnum::VERTICAL, layer) == 0);
            // dreamplaceAssertMsg(initial_vertical_routing_map[index] == 0,
            //                     "intersect_ratio %g, initial_vertical_routing_map[%u] = %d, capacity %u, product %g",
            //                     intersect_ratio, index, initial_vertical_routing_map[index],
            //                     db.numRoutingTracks(PlanarDirectEnum::VERTICAL, layer), intersect_ratio *
            //                     db.numRoutingTracks(PlanarDirectEnum::VERTICAL, layer));
          }
        }
      }
    }
  }
  // clamp maximum for overlapping fixed cells
  for (index_type layer = 0; layer < all_layer_num; ++layer) {
    for (int i = 0, ie = num_routing_grids_x * num_routing_grids_y; i < ie; ++i) {
      auto idb_layer = db->get_idb_layout()->get_layers()->get_routing_layers().at(layer);
      idb::IdbLayerRouting* idb_routing_layer = dynamic_cast<idb::IdbLayerRouting*>(idb_layer);
      for (IdbTrackGrid* track_grid : idb_routing_layer->get_track_grid_list()) {
        auto idb_track_grid = track_grid->get_track();
        int track_num = track_grid->get_track_num();
        if (idb_track_grid->get_direction() == idb::IdbTrackDirection::kDirectionX) {
          auto& vvalue = initial_vertical_routing_map[layer * ie + i];
          vvalue = std::min(vvalue, track_num);
        } else if (idb_track_grid->get_direction() == idb::IdbTrackDirection::kDirectionY) {
          auto& hvalue = initial_horizontal_routing_map[layer * ie + i];
          hvalue = std::min(hvalue, track_num);
        }
      }
    }
  }
  r.initial_horizontal_demand_map = std::move(initial_horizontal_routing_map);
  r.initial_vertical_demand_map = std::move(initial_vertical_routing_map);
  return r;
}


}  // namespace python_interface
