// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <numeric>
#include <string>
#include <utility>
#include <vector>

#include "Design.hpp"
#include "PowerGrid.hpp"
#include "Technology.hpp"

namespace iemir {

struct Polygon2D
{
  std::vector<Point> vertices;  // Local cell-frame integer DBU.
};

struct RawViaCut
{
  Rect box;
  Point center;
  double area_um2 = 0.0;
};

struct RawMasterGeometry
{
  std::string master_name;
  int32_t width = 0;
  int32_t height = 0;
  // Routing layer name -> merged metal polygons in local [0, width] x [0, height] DBU.
  std::map<std::string, std::vector<Polygon2D>> metal_polygons;
  // Cut layer name -> flattened raw via cuts in local [0, width] x [0, height] DBU.
  std::map<std::string, std::vector<RawViaCut>> via_cuts;
};

enum class BoundarySide : uint8_t
{
  kLeft = 0,   // x == 0, outward normal -X
  kRight,      // x == width, outward normal +X
  kBottom,     // y == 0, outward normal -Y
  kTop,        // y == height, outward normal +Y
};

struct MasterTile
{
  std::size_t id = 0;
  int32_t layer_id = -1;
  std::string layer_name;
  std::size_t polygon_id = 0;     // Per-layer merged polygon index (for PLOC landing electrode).
  std::size_t conductor_id = 0;   // 3D connected component index within this master.
  // Exact horizontal trapezoid geometry in local DBU (supports orthogonal and 45-degree polygons).
  double y_lo = 0.0;
  double y_hi = 0.0;
  double x_lo_l = 0.0;
  double x_lo_r = 0.0;
  double x_hi_l = 0.0;
  double x_hi_r = 0.0;
  Point center;                   // Integer DBU centroid for GridNode placement.
  double cx = 0.0;
  double cy = 0.0;
  double area_dbu2 = 0.0;

  bool containsPoint(double x, double y, double eps = 1.e-6) const;
  Rect boundingBox() const;
  bool isRectangular() const;
  double averageWidth() const { return 0.5 * ((x_lo_r - x_lo_l) + (x_hi_r - x_hi_l)); }
  double height() const { return y_hi - y_lo; }
};

struct TileOverlapResult
{
  double area_dbu2 = 0.0;
  double min_x = 0.0;
  double min_y = 0.0;
  double max_x = 0.0;
  double max_y = 0.0;
  double centroid_x = 0.0;
  double centroid_y = 0.0;
};

// Exact analytical positive-area intersection between a horizontal trapezoid tile and an axis-aligned rectangle.
// Rejects zero-area corner/edge contacts and handles arbitrary diagonal slopes without sampling error.
TileOverlapResult exactTileRectOverlap(const MasterTile& tile, const Rect& rect);

// Exact half-branch sheet resistance squares from tile centroid to an interface midpoint (if_x, if_y)
// of width if_width. Shared by intra-master wire branches and inter-instance abutting seams.
double halfBranchSquares(const MasterTile& tile, double if_x, double if_y, double if_width, bool horiz_interface);

struct MasterBranch
{
  EdgeKind kind = EdgeKind::kWire;
  std::size_t first_tile = 0;
  std::size_t second_tile = 0;
  double resistance_ohm = 0.0;
  bool em_checkable = true;

  // Wire metadata (when kind == kWire).
  int32_t layer_id = -1;
  std::string layer_name;
  int32_t width_dbu = 0;
  int32_t length_dbu = 0;

  // Via metadata (when kind == kVia).
  std::string cut_layer_name;
  std::string bottom_layer_name;
  Point via_center;
  int32_t cut_count = 0;
  double cut_area_um2 = 0.0;
  Rect cut_box;  // Relative to via_center in local DBU.
};

struct BoundaryPort
{
  BoundarySide side = BoundarySide::kLeft;
  int32_t layer_id = -1;
  std::string layer_name;
  std::size_t tile_id = 0;
  std::size_t conductor_id = 0;
  // Interval along the boundary axis (Y for Left/Right, X for Bottom/Top) in local DBU.
  double lo = 0.0;
  double hi = 0.0;
};

struct MasterPinBinding
{
  std::string pin_name;
  std::vector<std::size_t> tile_ids;       // Sorted unique tiles overlapping LEF pin rectangles.
  std::vector<std::size_t> conductor_ids;  // Sorted unique conductors touched by this pin.
};

struct MasterLayerIndex;

struct MasterNetwork
{
  std::string master_name;
  int32_t width = 0;
  int32_t height = 0;
  std::size_t conductor_count = 0;
  std::vector<MasterTile> tiles;
  std::vector<MasterBranch> branches;
  std::vector<BoundaryPort> boundary_ports;
  std::map<std::string, MasterPinBinding> pin_bindings;
  std::vector<std::vector<std::size_t>> conductor_tiles;
  std::map<std::pair<std::string, std::size_t>, std::vector<std::size_t>> polygon_tiles;
  std::map<std::string, int32_t> layer_ids;
  std::shared_ptr<MasterLayerIndex> spatial_index;

  void queryLayerBox(const std::string& layer_name, const Rect& local_box, std::vector<std::size_t>& out_tiles) const;
};

class DisjointSet
{
 public:
  explicit DisjointSet(std::size_t n) : _parent(n) { std::iota(_parent.begin(), _parent.end(), 0); }

  std::size_t find(std::size_t x)
  {
    while (_parent[x] != x) {
      _parent[x] = _parent[_parent[x]];
      x = _parent[x];
    }
    return x;
  }

  void unite(std::size_t a, std::size_t b)
  {
    a = find(a);
    b = find(b);
    if (a != b) {
      if (a > b) {
        std::swap(a, b);
      }
      _parent[b] = a;
    }
  }

 private:
  std::vector<std::size_t> _parent;
};

MasterNetwork buildMasterNetwork(const RawMasterGeometry& raw, const std::vector<LocalPinRect>& local_pins,
                                 const Design& design, const Technology& technology, double temperature_c);

}  // namespace iemir
