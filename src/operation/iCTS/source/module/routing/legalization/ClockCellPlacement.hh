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

class ClockPlacementCache
{
 public:
  auto environment(const Wrapper& wrapper) -> std::shared_ptr<const CellPlacementEnvironment>;
  auto spatialEnvironment(const Wrapper& wrapper) -> std::shared_ptr<const CellPlacementEnvironment>;
  auto prepared(const Wrapper& wrapper) -> std::shared_ptr<const LocalLegalization::PreparedCellEnvironment>;
  auto unoccupied(const Wrapper& wrapper) -> std::shared_ptr<const LocalLegalization::PreparedCellEnvironment>;
  auto nearby(const Wrapper& wrapper, const Rect<int>& bounds) -> std::vector<const PlacementInstance*>;
  auto nearbyGenerated(const Design& design, const Wrapper& wrapper, std::span<const Rect<int>> bounds, std::vector<const PlacementInstance*>& overlaps)
      -> ClockCellPlacementStatus;
  auto release() -> void;
  auto releaseInputInstances() -> void;

 private:
  struct PlacementIndex;
  std::shared_ptr<const PlacementIndex> _index;
  struct GeneratedPlacement;
  std::shared_ptr<const GeneratedPlacement> _generated;
  std::shared_ptr<const CellPlacementEnvironment> _environment;
  std::shared_ptr<const CellPlacementEnvironment> _spatial_environment;
  std::shared_ptr<const LocalLegalization::PreparedCellEnvironment> _unoccupied;
  std::shared_ptr<const LocalLegalization::PreparedCellEnvironment> _prepared;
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
};

struct ClockCellPlacementStatus
{
  bool valid = false;
  std::string failure_reason;
};

auto PlanClockCellPlacements(const Design& design, const Wrapper& wrapper, const std::vector<ClockCellPlacementTarget>& targets,
                             bool reserve_placed_occupancy = false, ClockPlacementCache* cache = nullptr) -> ClockCellPlacementPlan;
auto ValidateClockGateResizePlacements(const Design& design, const Wrapper& wrapper, const std::vector<PreexistingInstEdit>& edits,
                                       std::vector<std::string>* overlapping_buffers = nullptr, ClockPlacementCache* cache = nullptr)
    -> ClockCellPlacementStatus;
auto ApplyClockCellPlacementPlan(Design& design, const ClockCellPlacementPlan& plan) -> ClockCellPlacementStatus;
// Verify current footprint/pin feasibility of explicitly edited generated cells
// against input hard obstacles. This does not certify final overlap-free layout;
// ordinary placed cells and provisional clock overlaps use external legalization.
auto ValidateClockCellPlacements(const Design& design, const Wrapper& wrapper, const std::vector<std::string>& inst_names) -> ClockCellPlacementStatus;
}  // namespace icts
