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
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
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

  struct IOCellDefinition
  {
    std::string corner_master_name;
    std::vector<std::string> signal_master_names;
    std::vector<IOCellPowerMember> power_members;
    std::vector<IOPadSourceDeclaration> pad_sources;
    std::vector<IOCellRingMember> ring_members;
    std::vector<IOCellFillerMaster> filler_masters;
    std::set<std::pair<std::string, std::string>> forbidden_adjacencies;
    BondPadDefinition bond_pads;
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
    kFile
  };
  struct CellRun
  {
    Role role;
    std::string master;
    int64_t offset;  // From the die corner in counterclockwise traversal order.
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
  const IOCellPowerMember* powerMember(const std::string& master) const;
  bool isRingMaster(const std::string& master) const;
  bool isBondPadMaster(const std::string& master) const;
  bool isSignalMaster(const std::string& master) const;
  bool isIOMaster(const std::string& master) const;
  bool isCorePGMaster(const std::string& master) const;
  bool isCoreOrSourcePGMaster(const std::string& master) const;
  bool isExcludedBondHost(int32_t instance_idx, const std::string& instance_name) const;
  void loadDefinition(IOCellDefinition& definition);
  void validateDefinition(IOCellDefinition& definition);
  void prepareDefinition();
  std::set<std::string> powerGroundIOPinNames() const;
  void warnUnusedPowerPads() const;
  int32_t micronToDbu(double micron) const;

  using FillerDecomposer = std::function<std::pair<int64_t, std::vector<int64_t>>(int64_t)>;
  BondPadSolution solveBondPads(const std::vector<BondPadHost>& hosts, const std::string& only_scheme = "") const;
  BondPadSolution solveBondPadsForSidePlans(const std::array<SidePlan, 4>& sides, const std::string& only_scheme = "") const;
  BondPadSolution solveBondPadsForPlacedHosts(const std::string& only_scheme = "") const;
  void finalizeAutoBondPadPlan(IORingPlan& plan, const std::array<SidePlan, 4>& base_sides, const std::array<int64_t, 4>& base_free,
                               const std::array<int64_t, 4>& tails, const std::array<std::optional<int64_t>, 4>& desired_centers,
                               const std::vector<size_t>& active_filler_indices, const std::vector<int64_t>& filler_widths, int64_t filler_gcd,
                               const FillerDecomposer& decompose_filler) const;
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
