/**
 * @file   PlaceDB.h
 * @brief  Placement geometry snapshot of an iDB design, without Python types
 *
 * Holds the geometry and connectivity part of PyPlaceDB (nodes, pins, nets,
 * rows, regions, M2 PG rails). PyPlaceDB::set() builds one of these and
 * converts it to Python lists; native callers use it directly. Timing and
 * routability exports are not part of this snapshot yet.
 */

#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include "IdbEnum.h"

namespace idm {
class DataManager;
}

namespace python_interface {

struct PlaceDBOptions
{
  bool with_sta = false;
  bool include_m2_pg_rail_blockage = false;
  bool include_m2_pg_rail_density = true;
  bool include_clock_nets = false;
};

/// One instance-terminal node chosen for macro placement write-back.
struct MacroWritebackCandidate
{
  int32_t node_id;
  std::string instance_name;
  uint64_t instance_id;
  idb::IdbOrient orient;
};

struct PlaceDB
{
  using Rect = std::array<int32_t, 4>;  ///< xl, yl, xh, yh

  int32_t num_nodes = 0;         ///< number of nodes, including terminals and terminal_NIs
  int32_t num_terminals = 0;     ///< fixed instances plus synthetic obstacle rectangles
  int32_t num_terminal_NIs = 0;  ///< IO pins
  int32_t num_movable_pins = 0;

  // nodes, in PyPlaceDB order: movable instances, fixed instances, obstacle
  // rectangles, IO pins
  std::vector<std::string> node_names;
  std::vector<std::string> node_master_names;
  std::vector<int32_t> node_x;
  std::vector<int32_t> node_y;
  std::vector<std::string> node_orient;
  std::vector<int32_t> node_size_x;
  std::vector<int32_t> node_size_y;
  std::vector<int64_t> node2orig_node_map;  ///< iDB instance id, -1 for synthetic nodes
  std::vector<bool> node_is_hard_macro;
  std::vector<bool> macro_writeback_candidate;
  std::vector<MacroWritebackCandidate> macro_writeback_candidates;

  // pins
  std::vector<std::string> pin_names;
  std::vector<std::string> pin_direct;
  std::vector<int32_t> pin_offset_x;
  std::vector<int32_t> pin_offset_y;
  std::vector<int32_t> pin2node_map;
  std::vector<int32_t> pin2net_map;

  // nets
  std::vector<std::string> net_names;
  std::vector<std::string> clock_net_names;
  std::vector<int32_t> net_weights;
  std::vector<std::vector<int32_t>> net2pin_map;
  std::vector<int32_t> flat_net2pin_map;  ///< driver pin first in each net
  std::vector<int32_t> flat_net2pin_start_map;
  std::vector<std::vector<int32_t>> node2pin_map;
  std::vector<int32_t> flat_node2pin_map;
  std::vector<int32_t> flat_node2pin_start_map;

  // layout
  std::vector<Rect> rows;
  std::vector<std::vector<Rect>> regions;
  std::vector<Rect> flat_region_boxes;
  std::vector<int32_t> flat_region_boxes_start;
  std::vector<int32_t> node2fence_region_map;
  int32_t m2_pg_rail_blockage_rects = 0;
  std::vector<Rect> m2_pg_rail_boxes;
  std::vector<Rect> m2_pg_rail_density_boxes;

  int32_t xl = 0;
  int32_t yl = 0;
  int32_t xh = 0;
  int32_t yh = 0;
  int32_t row_height = 0;
  int32_t site_width = 0;
  int32_t dbu = 0;
  double total_fixed_node_area = 0;
  double total_space_area = 0;  ///< placeable area excluding fixed cells (approximate)

  /// Build the snapshot from the design loaded in db. Also refreshes
  /// IdbDesign::m_instID2Name with the node names, as PyPlaceDB always did.
  static PlaceDB build(idm::DataManager* db, const PlaceDBOptions& options);

  /// Refresh movable instance coordinates, orientations and pin offsets from iDB.
  void syncPlacementFromIdb(idm::DataManager* db);

  /// Refresh master names, cell sizes and pin offsets for resized node_ids from iDB.
  void syncInstancesGeometryFromIdb(idm::DataManager* db, const std::vector<int>& node_ids);
};

}  // namespace python_interface
