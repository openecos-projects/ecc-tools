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
/** @file ClockCellPlacement.hh @brief Owned clock-cell plans over existing Design and Wrapper facts. */
#pragma once

#include <optional>
#include <span>
#include <string>
#include <vector>

#include "LocalLegalization.hh"

namespace icts {
class Design;
class Inst;
class Pin;
class Wrapper;
struct PreexistingInstEdit;
struct ClockCellPlacementStatus;
struct ClockCellPlacementPlan;
struct ClockCellPlacementTarget;
struct ClockRowShiftPlan;

class ClockPlacementCache
{
 public:
  auto environment(const Wrapper& wrapper) -> std::shared_ptr<const CellPlacementEnvironment>;
  auto spatialEnvironment(const Wrapper& wrapper) -> std::shared_ptr<const CellPlacementEnvironment>;
  auto prepared(const Wrapper& wrapper) -> std::shared_ptr<const LocalLegalization::PreparedCellEnvironment>;
  auto preparedOccupied(const Wrapper& wrapper) -> std::shared_ptr<const LocalLegalization::PreparedCellEnvironment>;
  auto unoccupied(const Wrapper& wrapper) -> std::shared_ptr<const LocalLegalization::PreparedCellEnvironment>;
  auto nearby(const Wrapper& wrapper, const Rect<int>& bounds) -> std::vector<const PlacementInstance*>;
  auto nearbyGenerated(const Design& design, const Wrapper& wrapper, std::span<const Rect<int>> bounds, std::vector<const PlacementInstance*>& overlaps)
      -> ClockCellPlacementStatus;
  auto checkOccupancy(const Design& design, const Wrapper& wrapper, std::vector<ClockCellPlacementTarget>* conflicts = nullptr) -> ClockCellPlacementStatus;
  auto release() -> void;
  auto releaseInputInstances() -> void;
  auto releaseGenerated() -> void;
  auto refreshOccupied(const Design& design, const Wrapper& wrapper) -> bool;

 private:
  friend auto ApplyClockCellPlacementPlan(Design&, const ClockCellPlacementPlan&, ClockPlacementCache*) -> ClockCellPlacementStatus;
  friend class ClockRowRepair;
  struct PlacementIndex;
  std::shared_ptr<const PlacementIndex> _index;
  struct GeneratedPlacement;
  std::shared_ptr<const GeneratedPlacement> _generated;
  std::shared_ptr<const CellPlacementEnvironment> _environment;
  std::shared_ptr<const CellPlacementEnvironment> _spatial_environment;
  std::shared_ptr<const LocalLegalization::PreparedCellEnvironment> _unoccupied;
  std::shared_ptr<const LocalLegalization::PreparedCellEnvironment> _prepared;
  std::shared_ptr<const LocalLegalization::PreparedCellEnvironment> _prepared_occupied;
};

// Only a stalled electrical repair may borrow a local slot. Trial
// placements are private until the entire edit passes timing and routing.
class ClockRowRepair
{
 public:
  ClockRowRepair(const Design& design, const Wrapper& wrapper, std::span<const LocalLegalization::CellPlacement> foreign);
  ~ClockRowRepair();
  ClockRowRepair(const ClockRowRepair&) = delete;
  auto operator=(const ClockRowRepair&) -> ClockRowRepair& = delete;
  auto plan(const LocalLegalization::OccupiedRows& occupied, LocalLegalization::CellProblem problem, std::span<const std::size_t> moving)
      -> LocalLegalization::CellOutput;
  auto stage(Design& design, std::span<const LocalLegalization::CellPlacement> generated) -> bool;
  auto commit(ClockPlacementCache& cache) -> void;

 private:
  struct State;
  std::unique_ptr<State> _state;
  Design* _staged = nullptr;
  std::vector<std::string> _names;
  std::shared_ptr<const LocalLegalization::PreparedCellEnvironment> _after;
};

struct ClockCellPlacementTarget
{
  std::string inst_name;
  std::optional<LocalLegalization::CellPose> required_pose = std::nullopt;
  std::optional<Point<int>> desired_output = std::nullopt;
  std::optional<CellOrientation> required_orientation = std::nullopt;
};

// Physical values are owned. These model-object bindings are borrowed from the
// one Design, which must outlive the plan; no unrelated edit may interleave.
struct ClockCellPlacementUpdate
{
  Inst* inst = nullptr;
  Pin* input = nullptr;
  Pin* output = nullptr;
  std::string inst_name;
  std::string cell_master;
  std::string input_name;
  std::string output_name;
  Point<int> original_origin;
  Point<int> original_input;
  Point<int> original_output;
  std::optional<CellOrientation> original_orientation;
  bool original_master_geometry = false;
  LocalLegalization::CellPlacement placement;
};

struct ClockCellPlacementPlan
{
  bool success = false;
  std::string failure_reason;
  std::vector<ClockCellPlacementUpdate> updates;
  std::shared_ptr<const ClockRowShiftPlan> shifts{};
};

struct ClockCellPlacementStatus
{
  bool valid = false;
  std::string failure_reason;
};

auto PlanClockCellPlacements(const Design& design, const Wrapper& wrapper, const std::vector<ClockCellPlacementTarget>& targets,
                             bool reserve_placed_occupancy = false, ClockPlacementCache* cache = nullptr) -> ClockCellPlacementPlan;
// Returns a local, uncommitted plan. In row-displacement mode the gates stay
// at their original poses and only standard cells intersecting a gate move.
auto PlanClockGateResizePlacement(const Design& design, const Wrapper& wrapper, std::span<const PreexistingInstEdit> targets, bool displace_neighbors,
                                  ClockPlacementCache& cache) -> std::optional<std::vector<PreexistingInstEdit>>;
auto ValidateClockGateResizePlacements(const Design& design, const Wrapper& wrapper, const std::vector<PreexistingInstEdit>& edits,
                                       std::vector<std::string>* overlapping_buffers = nullptr, ClockPlacementCache* cache = nullptr)
    -> ClockCellPlacementStatus;
auto ApplyClockCellPlacementPlan(Design& design, const ClockCellPlacementPlan& plan, ClockPlacementCache* cache = nullptr) -> ClockCellPlacementStatus;
// Verify current footprint/pin feasibility of explicitly edited generated cells
// against input hard obstacles. This does not certify final overlap-free layout;
// ordinary placed cells and provisional clock overlaps use external legalization.
auto ValidateClockCellPlacements(const Design& design, const Wrapper& wrapper, const std::vector<std::string>& inst_names) -> ClockCellPlacementStatus;
}  // namespace icts
