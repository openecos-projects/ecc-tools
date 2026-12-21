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
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
/**
 * @file LocalLegalization.hh
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-03-17
 * @brief Standalone point-based local legalization.
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "Point.hh"
#include "Rect.hh"
#include "Region.hh"
#include "design/CellPlacement.hh"

namespace icts {

class LocalLegalization
{
 public:
  using PointType = Point<int>;
  using RectType = Rect<int>;
  using RegionType = Region<int>;

  enum class FailurePolicy
  {
    kFail,
    kKeepOriginal,
  };

  struct Config
  {
    std::size_t candidate_budget = 32;
    int local_search_radius = 6;
    int max_expansion_rounds = 8;
    FailurePolicy failure_policy = FailurePolicy::kFail;
  };

  struct Problem
  {
    std::vector<PointType> movable_points;
    std::vector<PointType> fixed_points;
    RegionType feasible_region;
    RegionType block_region;
  };

  struct Output
  {
    std::vector<PointType> legalized_points;
    long long total_displacement = 0;
    bool success = false;
  };

  struct CellPose
  {
    PointType origin;
    std::optional<CellOrientation> orientation;
    CellPose(PointType cell_origin, std::optional<CellOrientation> cell_orientation) : origin(cell_origin), orientation(cell_orientation) {}
  };

  struct CellRequest
  {
    std::string name;
    PointType desired_output;
    ClockCellGeometry geometry;
    // A hard physical pose constraint, not a nearby placement objective.
    std::optional<CellPose> required_pose = std::nullopt;
    // A declared edit may move its origin while preserving its known facing.
    std::optional<CellOrientation> required_orientation = std::nullopt;
    // Optional DEF FENCE union constraint; when non-empty, cell footprint must lie inside it.
    std::vector<RectType> allowed_region_rects = {};
    // Other terminals of the two adjacent physical nets. Their HPWL growth is
    // a separable convex placement objective; it does not certify routed RC.
    std::optional<RectType> output_net_bounds = std::nullopt;
    std::optional<RectType> input_net_bounds = std::nullopt;
  };

  struct PreparedCellEnvironment;

  struct CellProblem
  {
    CellPlacementEnvironment environment{};
    std::vector<CellRequest> cells;
    // Owned immutable preparation. When present it supplies the environment;
    // the original mutable input is not borrowed or reread between proposals.
    std::shared_ptr<const PreparedCellEnvironment> prepared_environment;
    std::vector<RectType> additional_reserved_rects;
  };

  struct CellPlacement
  {
    PointType origin;
    CellOrientation orientation = CellOrientation::kN;
    ClockCellGeometry geometry;
  };

  struct CellOutput
  {
    bool success = false;
    std::string failure_reason;
    std::vector<CellPlacement> placements;
    int64_t total_displacement = 0;
  };

  // The immutable row preparation represents the input placement. A trial
  // can read these committed clock sites but publishes nothing until accept.
  class OccupiedRows
  {
   public:
    void insert(std::size_t id, const CellPlacement& pose);
    void erase(std::size_t id, const CellPlacement& pose);
    [[nodiscard]] auto overlaps(const CellPlacement& pose, std::span<const std::size_t> moving = {}) const -> std::size_t;
    [[nodiscard]] auto plan(CellProblem problem, std::span<const std::size_t> moving = {}) const -> CellOutput;

   private:
    template <class Visitor>
    void visit(const CellPlacement& pose, std::int64_t halo, std::span<const std::size_t> moving, const Visitor& visitor) const;
    using Key = std::pair<int, std::size_t>;
    std::map<int, std::map<Key, RectType>> _sites;
    int _width = 0;
    int _height = 0;
  };

  static auto prepareCellEnvironment(const CellPlacementEnvironment& environment) -> std::shared_ptr<const PreparedCellEnvironment>;
  // Overlay a successful batch on the immutable row index. Sibling trials
  // can keep using the original preparation without any rollback.
  static auto reserveCellPlacements(std::shared_ptr<const PreparedCellEnvironment> prepared, std::span<const CellPlacement> cells)
      -> std::shared_ptr<const PreparedCellEnvironment>;
  static auto planCellAnchors(const CellProblem& problem) -> CellOutput;
  // Check individual pin geometry. Use planCellAnchors for simultaneous placement.
  static auto checkCellAnchors(const CellProblem& problem) -> CellOutput;
  struct RowReflowCell
  {
    std::string name;
    RectType bounds;
    // A caller-supplied, already validated edit-authority fact. This primitive
    // never infers movability from placement status, instance name or geometry.
    bool movable = false;
  };

  struct RowReflowProblem
  {
    PlacementRow row;
    std::vector<RowReflowCell> cells;
    std::string inserted_name;
    RectType inserted_bounds;
  };

  struct RowReflowOutput
  {
    bool success = false;
    std::string failure_reason;
    // Same order as problem.cells. Failed results contain no partial poses.
    std::vector<PointType> original_origins;
    PointType inserted_origin = PointType(-1, -1);
    int64_t total_displacement = 0;
  };

  // In either mode preserve order, orientation and row. Nearest insertion
  // first minimizes anchor distance with a per-cell limit of one inserted
  // width. For any fixed origin minimize the total input-cell displacement.
  enum class RowInsertion
  {
    kFixed,
    kNearestBounded
  };
  static auto reflowRow(const RowReflowProblem& problem, RowInsertion mode = RowInsertion::kFixed) -> RowReflowOutput;
  LocalLegalization() = delete;
  ~LocalLegalization() = default;

  static auto legalize(const Problem& problem) -> Output;
  static auto legalize(const Problem& problem, const Config& config) -> Output;
  static auto legalize(std::vector<PointType>& movable_points, const std::vector<PointType>& fixed_points = {},
                       const RegionType& feasible_region = RegionType{}, const RegionType& block_region = RegionType{}) -> Output;
  static auto legalize(std::vector<PointType>& movable_points, const std::vector<PointType>& fixed_points, const RegionType& feasible_region,
                       const RegionType& block_region, const Config& config) -> Output;

 private:
  static auto planCellAnchorsImpl(const CellProblem& problem, bool reserve_cells) -> CellOutput;
  struct CandidateSite
  {
    PointType point = PointType(-1, -1);
  };

  static auto buildLegalRegion(const Problem& problem) -> RegionType;

  static auto generateCandidates(const PointType& origin, const RegionType& legal_region, const std::vector<PointType>& fixed_points,
                                 std::size_t candidate_budget, int local_search_radius) -> std::vector<CandidateSite>;
  static auto enumerateProjectedNeighbors(const PointType& seed, const RegionType& legal_region, const std::vector<PointType>& fixed_points, int max_radius,
                                          std::size_t candidate_budget) -> std::vector<CandidateSite>;
  static auto enumerateBoundaryBreakpoints(const PointType& origin, const RegionType& legal_region, const std::vector<PointType>& fixed_points,
                                           std::size_t candidate_budget) -> std::vector<CandidateSite>;
  static auto solveAssignment(const std::vector<PointType>& movable_points, const std::vector<std::vector<CandidateSite>>& candidate_sets)
      -> std::vector<PointType>;
  static auto computeTotalDisplacement(const std::vector<PointType>& original_points, const std::vector<PointType>& legalized_points) -> long long;
  static auto appendCandidate(std::vector<CandidateSite>& candidates, const PointType& point, const RegionType& legal_region,
                              const std::vector<PointType>& fixed_points, std::size_t candidate_budget) -> void;
};

}  // namespace icts
