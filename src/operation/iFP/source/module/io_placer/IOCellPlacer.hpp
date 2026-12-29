// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
//
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FITNESS FOR A PARTICULAR PURPOSE.
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#pragma once

#include <array>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "FPHeader.hpp"
#include "IOEdgeType.hpp"
#include "IOPadSource.hpp"
#include "IOPort.hpp"
#include "Instance.hpp"
#include "PlacementOrientation.hpp"

namespace ifp {

class Config;

struct IOSideCapacity
{
  IOEdgeType edge = IOEdgeType::kNone;
  std::string edge_name;
  int64_t line_length = 0;
  int64_t package_span = 0;
  int64_t group_count = 0;
  int64_t power_length = 0;
  int64_t signal_length = 0;
  int64_t free_length = 0;
  int64_t deficit = 0;
  int64_t required_line = 0;
  std::string error;
};

struct IOCapacityReport
{
  bool fits = true;
  bool active_spans_fit = true;
  std::string error;
  std::array<IOSideCapacity, 4> sides;
  int32_t required_die_width_dbu = -1;
  int32_t required_die_height_dbu = -1;
};

class IOCellPlacer
{
 public:
  explicit IOCellPlacer(const Config& config) : _config(config) {}
  bool place();
  IOCapacityReport checkCapacity();
  static std::optional<IOPort> buildEmbeddedPadPort(const Instance& instance, const std::vector<InstancePinShape>& local_shapes, const std::string& pin_name,
                                                    bool prefer_non_core_port = false);

 private:
  const Config& _config;
  struct IOCellPowerMember
  {
    std::string master_name;
    std::string pin_name;
    std::vector<std::string> net_patterns;
    std::string net_name;
    std::string prefix;
    std::optional<IOPadSourceSpec> source;
  };

  struct IOCellRingMember
  {
    std::string master_name;
    int32_t count = 1;
  };

  struct IOCellFillerMaster
  {
    std::string master_name;
    double width_micron = 0.0;
  };

  struct BondPadMasterSpec
  {
    // Local GDS bonding footprints in DBU: [ll_x, ll_y, ur_x, ur_y] in unrotated master coordinates.
    std::vector<PlanarRect> footprints;
  };

  struct BondPadScheme
  {
    std::string name;
    // Host kind ("standard", "osc", ...) -> candidate bondpad masters (1 = single-row, 2 = [outer, inner]).
    std::map<std::string, std::vector<std::string>> variants;
  };

  struct BondPadDefinition
  {
    bool configured = false;
    double min_spacing_micron = 5.0;
    double rdl_spacing_micron = 5.0;
    double outer_overhang_micron = 0.4;
    std::map<std::string, BondPadMasterSpec> masters;
    std::vector<BondPadScheme> schemes;
    std::map<std::string, std::string> hosts;
  };

  struct IOCellVssFillerSpec
  {
    bool enabled = false;
    std::string master_name;
    std::string pin_name;
    std::string net_name;
  };

  struct IOCellDefinition
  {
    std::string corner_master_name;
    std::vector<std::string> signal_master_names;
    std::vector<IOCellPowerMember> power_members;
    std::optional<int32_t> min_groups_per_side;
    std::optional<double> max_spacing_micron;
    std::vector<IOPadSourceDeclaration> pad_sources;
    std::vector<IOCellRingMember> ring_members;
    std::vector<IOCellFillerMaster> filler_masters;
    std::set<std::pair<std::string, std::string>> forbidden_adjacencies;
    BondPadDefinition bond_pads;
    IOCellVssFillerSpec vss_filler;
  };

  struct Edge
  {
    IOEdgeType type;
    const char* name;
    const char* corner_name;
    PlacementOrientation orient;
    bool horizontal;
    bool reverse_package;
    int64_t length() const;
  };
  static constexpr std::array<Edge, 4> kEdges{{{IOEdgeType::kBottom, "bottom", "IO_CORNER_BL", PlacementOrientation::kN, true, false},
                                               {IOEdgeType::kRight, "right", "IO_CORNER_BR", PlacementOrientation::kW, false, true},
                                               {IOEdgeType::kTop, "top", "IO_CORNER_TR", PlacementOrientation::kS, true, true},
                                               {IOEdgeType::kLeft, "left", "IO_CORNER_TL", PlacementOrientation::kE, false, false}}};

  enum class Role
  {
    kSignal,
    kPower,
    kRing,
    kFiller,
    kGroundFiller,
    kFile
  };
  struct CellRun
  {
    Role role;
    std::string master;
    int64_t offset = 0;  // From the die corner in counterclockwise traversal order.
    int32_t count = 1;
    int32_t instance_idx = -1;
    std::string name{};
    PlacementOrientation orient = PlacementOrientation::kNone;
  };
  struct SidePlan
  {
    std::vector<CellRun> runs;
    int64_t depth = 0;
    int64_t active_span = 0;
  };
  struct IORingPlan
  {
    PlanarRect die;
    PlanarRect core;
    IOCapacityReport capacity;
    std::array<SidePlan, 4> sides;
  };

  struct FillerDecomposition
  {
    int64_t length = 0;
    std::vector<int64_t> counts;
  };

  // Precomputed residue-table exact coin-change filler solver (O(1) exactness queries, minimum-coin decomposition).
  struct FillerSolver
  {
    std::vector<size_t> active_indices;
    std::vector<int64_t> widths;
    std::vector<int64_t> units;
    int64_t gcd = 1;
    int64_t min_unit = 1;
    int64_t max_unit = 1;
    size_t min_idx = 0;
    size_t max_idx = 0;
    std::unordered_map<int64_t, std::pair<int64_t, size_t>> reached;

    bool isExact(int64_t gap) const;
    FillerDecomposition decompose(int64_t gap) const;
    std::optional<int64_t> snapExactGap(int64_t want, int64_t lo, int64_t hi, int64_t remaining) const;
    void fitOppositeSides(int32_t& required, int64_t first, int64_t second) const;
  };

  struct SignalSlot
  {
    int32_t instance_idx = -1;
    int32_t cluster_id = -1;
  };

  struct SideSignalPlan
  {
    std::vector<SignalSlot> slots;
    std::optional<int64_t> desired_cluster_center;
    int32_t desired_cluster_id = -1;
  };

  struct AtomicSignalUnit
  {
    std::vector<SignalSlot> slots;
    int64_t width = 0;
    int32_t cluster_id = -1;
  };

  // Contiguous active block on one side (each CellRun inside `cells` has count == 1 and pre-assigned planned name).
  struct SideBlock
  {
    std::vector<CellRun> cells;
    int64_t width = 0;
    bool has_power = false;
    bool has_desired_cluster = false;
    size_t cluster_begin_idx = 0;
    size_t cluster_end_idx = 0;
  };

  struct SideLayoutResult
  {
    bool fits = false;
    bool spacing_ok = true;
    bool pg_ok = true;
    int64_t required_line = 0;
    SidePlan plan;
  };

  struct BondPadHost
  {
    int32_t instance_idx = -1;
    std::string name;
    std::string kind;
    size_t edge_idx = 0;
    int64_t offset = 0;
    int32_t ll_x = 0;
    int32_t ll_y = 0;
    int32_t width = 0;
    int32_t height = 0;
    PlacementOrientation orient = PlacementOrientation::kN;
    bool prefer_outer = false;
  };

  struct BondPadPlacement
  {
    int32_t host_instance_idx = -1;
    std::string bond_master;
  };

  struct BondPadSolution
  {
    bool valid = false;
    std::string scheme_name;
    std::vector<BondPadPlacement> assignments;
    std::string error;
    bool core_margin_violation = false;
  };

  static bool isRotated(PlacementOrientation orient);
  static bool isGeneratedBondPad(const Instance& instance);
  static std::pair<int32_t, int32_t> edgeOffsetToDieCoord(const Edge& edge, const PlanarRect& die, int64_t offset, int32_t placed_w, int32_t placed_h);

  const IOCellPowerMember* powerMember(const std::string& master) const;
  bool isRingMaster(const std::string& master) const;
  bool isBondPadMaster(const std::string& master) const;
  bool isSignalMaster(const std::string& master) const;
  bool isIOMaster(const std::string& master) const;
  bool isCorePGMaster(const std::string& master) const;
  bool isCoreOrSourcePGMaster(const std::string& master) const;
  bool isExcludedBondHost(int32_t instance_idx, const std::string& instance_name) const;
  bool isCellBonded(const CellRun& cell) const;

  void loadDefinition(IOCellDefinition& definition);
  void validateDefinition(IOCellDefinition& definition);
  void prepareDefinition();
  std::set<std::string> powerGroundIOPinNames() const;
  void warnUnusedPowerPads() const;
  int32_t micronToDbu(double micron) const;
  double effectivePowerSpacingMicron() const;
  int32_t effectivePowerSpacingDbu() const;
  int32_t effectiveMinGroupsPerSide() const;

  void assignPlannedPowerNames(size_t side_idx, std::vector<CellRun>& cells) const;
  std::vector<std::pair<int64_t, int64_t>> corePGLayerSpans(const std::string& master_name) const;
  std::pair<int64_t, int64_t> singleCellCorePGBounds(const Edge& edge, const PlanarRect& die, const PlanarRect& core, int64_t corner,
                                                     const std::string& master_name) const;
  bool checkSidePowerSpacing(size_t side_idx, const std::vector<CellRun>& cells, const std::vector<int64_t>& gaps) const;
  std::pair<int64_t, int64_t> bondPadLocalXRange(const std::string& bp_name) const;

  // 5-stage IO cell ring planning pipeline.
  std::array<SideSignalPlan, 4> planSideSignals(const PlanarRect& die, int64_t corner, int64_t single_pkg_span, int64_t spacing) const;
  std::array<int64_t, 4> sizePowerGroups(const std::array<std::vector<AtomicSignalUnit>, 4>& side_units, const std::array<int64_t, 4>& side_line_len,
                                         const std::array<int64_t, 4>& side_sig_width, const std::array<int64_t, 4>& side_sig_count,
                                         int64_t single_pkg_span, int64_t spacing) const;
  std::array<std::vector<SideBlock>, 4> buildSideBlocks(const std::array<SideSignalPlan, 4>& signal_plans,
                                                        const std::array<std::vector<AtomicSignalUnit>, 4>& side_units,
                                                        const std::array<int64_t, 4>& side_line_len, const std::array<int64_t, 4>& side_sig_width,
                                                        const std::array<int64_t, 4>& side_sig_count, std::array<int64_t, 4>& target_groups,
                                                        std::array<int64_t, 4>& free, int64_t corner, int64_t single_pkg_span, int64_t spacing) const;
  FillerSolver buildFillerSolver() const;
  SideLayoutResult solveSideLayout(size_t side_idx, const std::vector<SideBlock>& blocks, const SideSignalPlan& sig_plan,
                                   const std::vector<int64_t>& min_cell_gaps, int64_t tail, int64_t corner_reserve, bool center_when_free,
                                   bool strict_pg_projection, const PlanarRect& die, const PlanarRect& core, const FillerSolver& filler_solver) const;

  BondPadSolution solveBondPads(const std::vector<BondPadHost>& hosts, const std::string& only_scheme = "") const;
  BondPadSolution solveBondPadsForSidePlans(const std::array<SidePlan, 4>& sides, const std::string& only_scheme = "") const;
  BondPadSolution solveBondPadsForPlacedHosts(const std::string& only_scheme = "") const;
  void finalizeAutoBondPadPlan(IORingPlan& plan, const std::array<std::vector<SideBlock>, 4>& side_blocks,
                               const std::array<SideSignalPlan, 4>& signal_plans, const std::array<int64_t, 4>& base_free,
                               const std::array<int64_t, 4>& tails, const FillerSolver& filler_solver) const;
  void placeBondPads();

  IORingPlan buildRingPlan() const;
  IORingPlan planFromFile() const;
  void validateFileSide(const Edge& edge, SidePlan& side) const;
  void placeAuto(const IORingPlan& plan);
  void placeFromFile(const IORingPlan& plan);
  void placeCorners();
  void placeCell(Instance& instance, const Edge& edge, int64_t offset, PlacementOrientation orient);
  Instance& createPhysicalInstance(const std::string& name, const std::string& master_name);
  void normalizePowerInstanceNames();
  void bindIOPins();
  void resetExistingPlacement();
  void verifyPlacement() const;
  void verifyAdjacencies() const;

  // Indices stay valid when createPhysicalInstance grows the instance vector;
  // raw pointers would dangle after the next reallocation.
  std::vector<int32_t> _power_instance_indices;
  std::vector<int32_t> _ring_instance_indices;
  std::set<int32_t> _excluded_bond_instance_indices;
  // The definition file is parsed once per placer; checkCapacity() may run
  // several resize attempts against the same technology data.
  IOCellDefinition _definition;
  bool _definition_ready = false;
  std::unique_ptr<const IORingPlan> _plan;
};

}  // namespace ifp
