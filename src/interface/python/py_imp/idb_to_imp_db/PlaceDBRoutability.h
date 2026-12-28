/**
 * @file   PlaceDBRoutability.h
 * @brief  Routing-grid capacities and fixed-cell demand of an iDB design,
 *         without Python types (moved from PyPlaceDB::init_routability)
 */

#pragma once

#include <cstdint>
#include <vector>

namespace idm {
class DataManager;
}

namespace python_interface {

struct PlaceDB;

struct PlaceDBRoutability
{
  uint32_t num_routing_grids_x = 0;
  uint32_t num_routing_grids_y = 0;
  int32_t routing_grid_xl = 0;
  int32_t routing_grid_yl = 0;
  int32_t routing_grid_xh = 0;
  int32_t routing_grid_yh = 0;
  int32_t routing_grids_size_x = 0;
  int32_t routing_grids_size_y = 0;
  std::vector<double> unit_horizontal_capacities;  ///< per routing layer, tracks per unit distance
  std::vector<double> unit_vertical_capacities;
  std::vector<int32_t> initial_horizontal_demand_map;  ///< (layer, grid x, grid y), fixed cells and routing blockages
  std::vector<int32_t> initial_vertical_demand_map;
  std::vector<int32_t> min_wire_widths;
  std::vector<int32_t> min_wire_spacings;

  /// The routability export for the design in db over geometry's die box
  /// (geometry gives xl/yl/xh/yh).
  static PlaceDBRoutability build(idm::DataManager* db, const PlaceDB& geometry, int num_routing_grids_x,
                                  int num_routing_grids_y);
};

}  // namespace python_interface
