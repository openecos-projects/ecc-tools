// Nearest-neighbor geometry and duplicate ownership for P-grid queries.
#pragma once

#include <atomic>
#include <boost/geometry.hpp>
#include <boost/geometry/index/rtree.hpp>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

#include "NearestNeighbors.hpp"
#include "TopoPool.hpp"

namespace ircx::pattern {

class GridNeighborhood
{
 public:
  struct Piece
  {
    std::int64_t lo = 0;
    std::int64_t hi = 0;
    std::vector<ircx::TopoEdge*> neighbors;
    bool duplicate = false;
    std::size_t nleft = 0;
  };

  explicit GridNeighborhood(ircx::TopoPool& pool);

  void recordGridCoverage(std::int64_t length, bool width_clamped, bool gap_clamped);
  void recordQuery(ircx::TopoEdge& master, std::int64_t lo, std::int64_t hi, double micron_per_dbu);
  void writeStats() const;

  std::vector<Piece> pieces(ircx::TopoEdge& master, std::int64_t lo, std::int64_t hi, double micron_per_dbu,
                            bool record = true);

 private:
  struct Entry
  {
    ircx::TopoEdge* edge;
    std::int64_t x0;
    std::int64_t x1;
  };
  using Point = boost::geometry::model::point<std::int64_t, 2, boost::geometry::cs::cartesian>;
  using Box = boost::geometry::model::box<Point>;
  using SpatialValue = std::pair<Box, std::size_t>;
  using SpatialIndex = boost::geometry::index::rtree<SpatialValue, boost::geometry::index::quadratic<16>>;
  struct LayerIndex
  {
    std::vector<std::size_t> ids;
    SpatialIndex spatial;
  };

  static std::size_t owner(const ircx::TopoEdge& e);
  void excludeBridges(const Entry& master, std::vector<NearestRun>& runs) const;

  std::vector<Entry> entries_;
  std::unordered_map<ircx::TopoEdge*, std::size_t> entry_ids_;
  std::atomic<std::int64_t> spans_{0}, total_dbu_{0}, duplicate_dbu_{0}, overlap_spans_{0}, overlap_dbu_{0};
  std::atomic<std::int64_t> grid_dbu_{0}, grid_width_clamped_dbu_{0}, grid_gap_clamped_dbu_{0};
  std::map<std::pair<int32_t, bool>, LayerIndex> index_;
  std::optional<std::filesystem::path> report_directory_;
};

}  // namespace ircx::pattern
