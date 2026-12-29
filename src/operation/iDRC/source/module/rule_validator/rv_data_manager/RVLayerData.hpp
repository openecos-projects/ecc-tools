#pragma once

#include <algorithm>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <vector>

#include "../../../../../../database/interaction/RT_DRC/ids.hpp"
#include "PlanarRect.hpp"

namespace boost::geometry::traits {

template <>
struct tag<GTLRectInt>
{
  using type = box_tag;
};

template <>
struct point_type<GTLRectInt>
{
  using type = BGPointInt;
};

template <>
struct indexed_access<GTLRectInt, min_corner, 0>
{
  static int32_t get(GTLRectInt const& r) { return gtl::xl(r); }
  static void set(GTLRectInt& r, int32_t const& v) { r = GTLRectInt(v, gtl::yl(r), gtl::xh(r), gtl::yh(r)); }
};

template <>
struct indexed_access<GTLRectInt, min_corner, 1>
{
  static int32_t get(GTLRectInt const& r) { return gtl::yl(r); }
  static void set(GTLRectInt& r, int32_t const& v) { r = GTLRectInt(gtl::xl(r), v, gtl::xh(r), gtl::yh(r)); }
};

template <>
struct indexed_access<GTLRectInt, max_corner, 0>
{
  static int32_t get(GTLRectInt const& r) { return gtl::xh(r); }
  static void set(GTLRectInt& r, int32_t const& v) { r = GTLRectInt(gtl::xl(r), gtl::yl(r), v, gtl::yh(r)); }
};

template <>
struct indexed_access<GTLRectInt, max_corner, 1>
{
  static int32_t get(GTLRectInt const& r) { return gtl::yh(r); }
  static void set(GTLRectInt& r, int32_t const& v) { r = GTLRectInt(gtl::xl(r), gtl::yl(r), gtl::xh(r), v); }
};
}  // namespace boost::geometry::traits

namespace idrc {

struct CutData
{
  GTLRectInt rect;
  int32_t net_idx = -1;
  bool isEnv = false;
  ids::Shape::SourceType source_type = ids::Shape::SourceType::kUnknown;

  bool operator==(const CutData& other) const = default;
};

// R-tree packed on first use, because one check rarely needs every index. Not thread-safe: a cluster runs on one thread.
template <typename Tree>
class LazyRTree
{
 public:
  using value_type = typename Tree::value_type;

  LazyRTree() = default;
  explicit LazyRTree(std::vector<value_type> values) : _values(std::move(values)) {}

  bool empty() const { return _values.empty(); }
  auto begin() const { return _values.begin(); }
  auto end() const { return _values.end(); }
  const Tree* operator->() const
  {
    if (!_tree) {
      _tree.emplace(_values);
    }
    return &*_tree;
  }

 private:
  std::vector<value_type> _values;
  mutable std::optional<Tree> _tree;
};

struct CutDataIndexable
{
  using result_type = GTLRectInt const&;

  GTLRectInt const& operator()(CutData const& cut_data) const { return cut_data.rect; }
};

struct MaxRectData
{
  GTLRectInt rect;
  int32_t polygon_id = -1;
  bool isEnv = false;
};

struct BoundaryData
{
  GTLRectInt edge;
  PlanarCoord begin_coord;
  PlanarCoord end_coord;
  Orientation orient = Orientation::kNone;
  int32_t polygon_id;
  int32_t prev_boundary_id = -1;
  int32_t next_boundary_id = -1;
  int32_t edge_length = 0;
  bool isConvex = false;
  bool isHole = false;
};

struct PolygonData
{
  int32_t net_id = -1;
  int32_t max_rect_begin = 0;
  int32_t max_rect_count = 0;
  int32_t boundary_begin = 0;
  int32_t boundary_count = 0;
  GTLHolePolyInt hole_poly;
  bool isEnv = false;
  int32_t max_rect_width = 0;
  int32_t min_span = 0;  // shortest horizontal or vertical run, 0 when not measured

  void updateMaxRectWidth(const GTLRectInt& rect)
  {
    const int32_t width = std::min(gtl::xh(rect) - gtl::xl(rect), gtl::yh(rect) - gtl::yl(rect));
    max_rect_width = std::max(max_rect_width, width);
  }
};

struct RVRoutingNet
{
  bool has_env = false;
  bool has_result = false;
  bool has_obs = false;
  bool has_non_obs = false;
  bool result_is_special = false;
  std::vector<GTLRectInt> env_rect_list;
  std::vector<GTLRectInt> result_rect_list;
  int32_t polygon_begin = 0;
  int32_t polygon_count = 0;
  int32_t max_rect_begin = 0;
  int32_t max_rect_count = 0;
  int32_t boundary_begin = 0;
  int32_t boundary_count = 0;

  void deferPolyset(std::vector<GTLRectInt> rects) { _deferred_rects = std::move(rects); }

  void setPolyset(const GTLPolySetInt& polyset)
  {
    _polyset = polyset;
    _deferred_rects.clear();
  }

  const GTLPolySetInt& buildPolyset(const std::vector<GTLRectInt>& env_rects, const std::vector<GTLRectInt>& result_rects)
  {
    _polyset.insert(env_rects.begin(), env_rects.end());
    _polyset.insert(result_rects.begin(), result_rects.end());
    return _polyset;
  }

  const GTLPolySetInt& getPolyset() const
  {
    // Layer data belongs to one cluster, which evaluates its rules sequentially.
    if (!_deferred_rects.empty()) {
      _polyset.insert(_deferred_rects.begin(), _deferred_rects.end());
      _deferred_rects.clear();
    }
    return _polyset;
  }

 private:
  mutable GTLPolySetInt _polyset;
  mutable std::vector<GTLRectInt> _deferred_rects;
};

class DRCShape;

struct RVLayerData
{
  using MetalShortMetalRTree = bgi::rtree<std::pair<GTLRectInt, int32_t>, bgi::quadratic<16>>;

  // Polygon union can join an NDR path to a TAPER. Keep the original extents.
  std::vector<const DRCShape*> ndr_shapes;
  bool has_obs_shapes = false;
  std::map<int32_t, RVRoutingNet> nets;
  std::vector<CutData> cut_pool;
  std::vector<PolygonData> polygon_pool;
  std::vector<MaxRectData> max_rect_pool;
  std::vector<BoundaryData> boundary_pool;
  LazyRTree<bgi::rtree<std::pair<GTLRectInt, int32_t>, bgi::quadratic<16>>> rect_rtrees;
  LazyRTree<bgi::rtree<std::pair<GTLRectInt, int32_t>, bgi::quadratic<16>>> env_rect_rtree;
  LazyRTree<bgi::rtree<std::pair<GTLRectInt, int32_t>, bgi::quadratic<16>>> boundary_rtrees;
  LazyRTree<bgi::rtree<CutData, bgi::quadratic<16>, CutDataIndexable>> cut_rtrees;
  MetalShortMetalRTree metal_short_metal_rtree;
  bgi::rtree<GTLRectInt, bgi::quadratic<16>> metal_short_obs_rtree;

  const CutData& getCut(int32_t cut_id) const { return cut_pool[cut_id]; }
  int32_t getCutId(const CutData& cut_data) const { return static_cast<int32_t>(&cut_data - cut_pool.data()); }
  const PolygonData& getPolygon(int32_t polygon_id) const { return polygon_pool[polygon_id]; }
  int32_t getPolygonId(const PolygonData& polygon_data) const { return static_cast<int32_t>(&polygon_data - polygon_pool.data()); }
  const MaxRectData& getMaxRect(int32_t max_rect_id) const { return max_rect_pool[max_rect_id]; }
  const BoundaryData& getBoundary(int32_t boundary_id) const { return boundary_pool[boundary_id]; }
  int32_t getBoundaryId(const BoundaryData& boundary_data) const { return static_cast<int32_t>(&boundary_data - boundary_pool.data()); }
  const BoundaryData& getPrevBoundary(int32_t boundary_id) const { return getBoundary(getBoundary(boundary_id).prev_boundary_id); }
  const BoundaryData& getNextBoundary(int32_t boundary_id) const { return getBoundary(getBoundary(boundary_id).next_boundary_id); }

  int32_t getNetIdxByCutId(int32_t cut_id) const { return getCut(cut_id).net_idx; }
  int32_t getNetIdxByPolygonId(int32_t polygon_id) const { return getPolygon(polygon_id).net_id; }
  int32_t getNetIdxByMaxRectId(int32_t max_rect_id) const { return getNetIdxByPolygonId(getMaxRect(max_rect_id).polygon_id); }
  int32_t getNetIdxByBoundaryId(int32_t boundary_id) const { return getNetIdxByPolygonId(getBoundary(boundary_id).polygon_id); }

  std::span<const CutData> getCuts() const { return std::span<const CutData>(cut_pool.data(), cut_pool.size()); }

  std::span<const PolygonData> getPolygons(const RVRoutingNet& routing_net) const
  {
    return makeSpan(polygon_pool, routing_net.polygon_begin, routing_net.polygon_count);
  }

  std::span<const MaxRectData> getMaxRects(const RVRoutingNet& routing_net) const
  {
    return makeSpan(max_rect_pool, routing_net.max_rect_begin, routing_net.max_rect_count);
  }

  std::span<const BoundaryData> getBoundaries(const RVRoutingNet& routing_net) const
  {
    return makeSpan(boundary_pool, routing_net.boundary_begin, routing_net.boundary_count);
  }

  std::span<const MaxRectData> getMaxRects(const PolygonData& polygon_data) const
  {
    return makeSpan(max_rect_pool, polygon_data.max_rect_begin, polygon_data.max_rect_count);
  }

  std::span<const BoundaryData> getBoundaries(const PolygonData& polygon_data) const
  {
    return makeSpan(boundary_pool, polygon_data.boundary_begin, polygon_data.boundary_count);
  }

  int32_t getOuterBoundaryCount(const PolygonData& polygon_data) const
  {
    int32_t outer_boundary_count = 0;
    for (const BoundaryData& boundary_data : getBoundaries(polygon_data)) {
      if (!boundary_data.isHole) {
        outer_boundary_count++;
      }
    }
    return outer_boundary_count;
  }

  template <typename OutputIt>
  void queryMaxRects(const GTLRectInt& query_rect, OutputIt out) const
  {
    rect_rtrees->query(bgi::intersects(query_rect), out);
  }

  template <typename OutputIt>
  void queryEnvRects(const GTLRectInt& query_rect, OutputIt out) const
  {
    env_rect_rtree->query(bgi::intersects(query_rect), out);
  }

  template <typename OutputIt>
  void queryMetalShortMetalRects(const GTLRectInt& query_rect, OutputIt out) const
  {
    if (has_obs_shapes) {
      metal_short_metal_rtree.query(bgi::intersects(query_rect), out);
      return;
    }
    for (auto it = rect_rtrees->qbegin(bgi::intersects(query_rect)); it != rect_rtrees->qend(); ++it) {
      *out++ = std::pair{it->first, getNetIdxByMaxRectId(it->second)};
    }
  }

  template <typename OutputIt>
  void queryMetalShortObsRects(const GTLRectInt& query_rect, OutputIt out) const
  {
    metal_short_obs_rtree.query(bgi::intersects(query_rect), out);
  }

  template <typename OutputIt>
  void queryBoundaries(const GTLRectInt& query_rect, OutputIt out) const
  {
    boundary_rtrees->query(bgi::intersects(query_rect), out);
  }

  template <typename OutputIt>
  void queryCuts(const GTLRectInt& query_rect, OutputIt out) const
  {
    cut_rtrees->query(bgi::intersects(query_rect), out);
  }

 private:
  template <typename T>
  static std::span<const T> makeSpan(const std::vector<T>& data, int32_t begin, int32_t count)
  {
    if (count <= 0) {
      return {};
    }
    return std::span<const T>(data.data() + begin, static_cast<size_t>(count));
  }
};

}  // namespace idrc
