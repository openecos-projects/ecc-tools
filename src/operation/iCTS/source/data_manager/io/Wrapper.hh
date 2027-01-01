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
 * @file Wrapper.hh
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-01-11
 * @brief DB wrapper for iCTS
 */

#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "constraints/ElectricalLimits.hh"
#include "design/CellPlacement.hh"
#include "geometry/Point.hh"
#include "wire/ClockWireGeometry.hh"
#include "wire/ClockWireTechnology.hh"
#include "wire/RcModelProvider.hh"

namespace idb {
enum class IdbConnectDirection : std::uint8_t;
class IdbBuilder;
class IdbCellMaster;
class IdbDesign;
class IdbInstance;
class IdbLayout;
class IdbLayerRouting;
class IdbNet;
class IdbPin;
template <typename T>
class IdbCoordinate;
class LibCell;
}  // namespace idb

namespace idm {
class RawLibertyGeneration;
}  // namespace idm

namespace icts {

class Clock;
struct FastStaParasiticNetFact;
using IdbObjectRetireCallback = std::function<void(std::span<const idb::IdbPin* const>, std::span<const idb::IdbNet* const>)>;
class Config;
class Design;
class Inst;
class Net;
class Pin;
struct SdcClockTraceInput;
struct ClockTraceBuild;
struct ClockTraceClockTarget;
struct ClockRouteSegmentRc;
struct PreexistingInstEdit;
struct WrapperCellGeometry
{
  std::string name;
  std::string cell_master;
  Point<int> origin = Point<int>(-1, -1);
  int32_t width_dbu = 0;
  int32_t height_dbu = 0;
};

// Physical master geometry is an owned spatial value, never a borrowed IDB object.
using WrapperClockBufferGeometry = ClockCellGeometry;

struct WrapperCellMasterGeometry
{
  ClockCellGeometry footprint;
  std::map<std::string, Point<int>> signal_pin_offsets;
  auto oriented(CellOrientation orientation) const -> std::optional<WrapperCellMasterGeometry>;
};

struct WrapperCombinationalClockGate
{
  std::string control_port;
  bool active_clock_level;
  bool active_control_level;
};

struct WrapperInputDriverNet
{
  std::string net_name;
  std::string driver_master;
  std::string driver_port;
  std::vector<std::string> driver_input_ports;
  Point<int> original_input_location;
  Point<int> driver_location;
  double other_load_cap_pf = 0.0;
  double other_wire_cap_pf = 0.0;
  std::optional<double> driver_cap_limit_pf;
  std::optional<double> driver_slew_limit_ns;
  bool top_level = false;
};
struct WrapperWriteSummary
{
  bool success = false;
  std::string failed_clock;
  std::string failed_net;
  bool idb_clock_tree_restored = false;
  std::size_t inserted_inst_count = 0U;
  std::size_t inserted_net_count = 0U;
  std::string reason;
};

enum class WrapperRoutingDirection
{
  kHorizontal,
  kVertical
};

enum class ClockMacroBypassPolicy
{
  kCapacityAwareUpperBypass,
  kConfiguredLayersOnly
};

struct WrapperSignalRoutingLayer
{
  std::string name;
  int32_t id = -1;
  uint32_t order = 0U;
  WrapperRoutingDirection direction = WrapperRoutingDirection::kHorizontal;
  int32_t width_dbu = 0;
  double width_um = 0.0;
  double sheet_resistance_ohm_per_square = 0.0;
  double area_capacitance_pf_per_um2 = 0.0;
  double edge_capacitance_pf_per_um = 0.0;
  double resistance_ohm_per_um = 0.0;
  double capacitance_pf_per_um = 0.0;
};

enum class WrapperSignalRoutingStatus
{
  kComplete,
  kLayoutUnavailable,
  kAnchorUnavailable,
  kAnchorNotRouting,
  kInvalidDbu,
  kDirectionalLayerUnavailable
};

struct WrapperSignalRoutingAuthority
{
  WrapperSignalRoutingStatus status = WrapperSignalRoutingStatus::kLayoutUnavailable;
  std::string policy_version = "idb-signal-routing-rc-v1";
  std::string anchor_name;
  int32_t anchor_id = -1;
  uint32_t anchor_order = 0U;
  std::optional<WrapperSignalRoutingLayer> horizontal;
  std::optional<WrapperSignalRoutingLayer> vertical;
  std::string diagnostic;

  [[nodiscard]] auto complete() const -> bool { return status == WrapperSignalRoutingStatus::kComplete && horizontal.has_value() && vertical.has_value(); }
};

struct WrapperLogicTerminal
{
  std::string pin_name;
  int32_t x_dbu = 0;
  int32_t y_dbu = 0;
  bool driver = false;
};

struct WrapperLogicNetGeometry
{
  std::string net_name;
  bool clock_net = false;
  std::vector<WrapperLogicTerminal> terminals;
};

enum class WrapperLogicGeometryStatus
{
  kComplete,
  kDesignUnavailable,
  kInvalidTerminal,
  kDriverUnavailable,
  kMultipleDrivers
};

struct WrapperLogicGeometryResult
{
  WrapperLogicGeometryStatus status = WrapperLogicGeometryStatus::kDesignUnavailable;
  std::vector<WrapperLogicNetGeometry> nets;
  std::size_t excluded_clock_net_count = 0U;
  std::size_t excluded_nonlogic_net_count = 0U;
  std::size_t excluded_singleton_net_count = 0U;
  std::string normalization_algorithm_version = "raw-idb-connectivity-v1";
  std::size_t normalization_repair_count = 0U;
  std::string normalization_receipt_fingerprint;
  std::string normalized_membership_fingerprint;
  std::string diagnostic;

  [[nodiscard]] auto complete() const -> bool { return status == WrapperLogicGeometryStatus::kComplete; }
};

struct WrapperTimingNode
{
  std::string pin_name = "";
  std::string inst_name = "";
  std::string cell_master = "";
  int32_t x_dbu = 0;
  int32_t y_dbu = 0;
  std::optional<CellOrientation> physical_orientation = std::nullopt;
  double input_cap_pf = 0.0;
  std::array<std::array<double, 2U>, 2U> input_cap_pf_by_timing{};
  double max_slew_ns = 0.0;
  bool input = false;
  bool output = false;
  bool inout = false;
  bool top_level = false;
  std::string port_name = "";
  std::string logic_function = "";
  std::string three_state_function = "";
  bool clock_pin = false;
  bool input_cap_profile_available = false;
  bool slew_limit_from_master = false;
  const idb::IdbPin* source_pin = nullptr;
};

struct WrapperTimingRcSegment
{
  int32_t begin_x_dbu = 0;
  int32_t begin_y_dbu = 0;
  int32_t end_x_dbu = 0;
  int32_t end_y_dbu = 0;
  double resistance_ohm = 0.0;
  double capacitance_pf = 0.0;
};

struct WrapperTimingNet
{
  std::string net_name = "";
  std::string driver_pin = "";
  std::vector<std::string> load_pins;
  double wire_resistance_ohm = 0.0;
  double wire_cap_pf = 0.0;
  int64_t total_wirelength_dbu = 0;
  std::vector<WrapperTimingRcSegment> rc_segments;
  bool physically_zero_length = false;
  const idb::IdbNet* source_net = nullptr;
  const idb::IdbPin* source_driver = nullptr;
  std::vector<const idb::IdbPin*> source_loads;
};

struct WrapperTimingArc
{
  std::string inst_name = "";
  std::string cell_master = "";
  std::string input_port = "";
  std::string output_port = "";
  std::string input_pin = "";
  std::string output_pin = "";
  bool positive_unate = false;
  bool negative_unate = false;
  bool clock_gate_boundary = false;
  const idb::IdbPin* source_input = nullptr;
  const idb::IdbPin* source_output = nullptr;
};

enum class WrapperTimingTransition
{
  kRise,
  kFall
};

struct WrapperTimingLaunch
{
  std::string inst_name = "";
  std::string cell_master = "";
  std::string clock_port = "";
  std::string output_port = "";
  std::string clock_pin = "";
  std::string output_pin = "";
  WrapperTimingTransition clock_transition = WrapperTimingTransition::kRise;
  const idb::IdbPin* source_clock = nullptr;
  const idb::IdbPin* source_output = nullptr;
};

enum class WrapperTimingCheckKind
{
  kSetup,
  kHold
};

struct WrapperTimingCheck
{
  std::string inst_name = "";
  std::string cell_master = "";
  std::string clock_port = "";
  std::string data_port = "";
  std::string clock_pin = "";
  std::string data_pin = "";
  WrapperTimingCheckKind kind = WrapperTimingCheckKind::kSetup;
  WrapperTimingTransition clock_transition = WrapperTimingTransition::kRise;
  bool clock_gating = false;
  bool asynchronous = false;
  const idb::IdbPin* source_clock = nullptr;
  const idb::IdbPin* source_data = nullptr;
};

enum class WrapperTimingGraphStatus
{
  kComplete,
  kDesignUnavailable,
  kLibraryUnavailable,
  kConnectivityInvalid,
  kUnsupported
};

struct WrapperTimingGraph
{
  WrapperTimingGraphStatus status = WrapperTimingGraphStatus::kDesignUnavailable;
  std::vector<WrapperTimingNode> nodes;
  std::vector<WrapperTimingNet> nets;
  std::vector<WrapperTimingArc> arcs;
  std::vector<WrapperTimingLaunch> launches;
  std::vector<WrapperTimingCheck> checks;
  WrapperSignalRoutingAuthority signal_routing_authority{};
  std::size_t unsupported_arc_count = 0U;
  std::vector<std::string> unsupported_arc_samples;
  double graph_construction_runtime_s = 0.0;
  double logic_rc_construction_runtime_s = 0.0;
  std::string diagnostic = "";

  std::size_t node_capacity_hint = 0U;
  std::size_t net_capacity_hint = 0U;
  std::size_t arc_capacity_hint = 0U;

  [[nodiscard]] auto complete() const -> bool { return status == WrapperTimingGraphStatus::kComplete; }
};

class Wrapper
{
 public:
  struct ClockRouteObstructionWork;
  Wrapper();
  ~Wrapper();

  // Delete copy and move constructors
  Wrapper(const Wrapper& rhs) = delete;
  Wrapper(Wrapper&& rhs) = delete;
  auto operator=(const Wrapper& rhs) -> Wrapper& = delete;
  auto operator=(Wrapper&& rhs) -> Wrapper& = delete;

  // Initialize with idb builder
  auto init(idb::IdbBuilder* idb) -> void;

  // Reset wrapper
  auto reset() -> void;
  auto clearCtsBindings() -> void;

  struct BufferPorts
  {
    std::string input;
    std::string output;
  };

  struct ClockSourceDriveCapLimitInput
  {
    const Pin* clock_source = nullptr;
    std::optional<double> configured_max_cap_pf = std::nullopt;
    // A design-wide SDC capacitance limit. It may only tighten the source's own Liberty
    // rule, never relax it, and it outranks the configured fallback.
    std::optional<double> sdc_max_cap_pf = std::nullopt;
  };

  struct PinSlewLimitInput
  {
    const Pin* pin = nullptr;
    double configured_max_sink_tran_ns = 0.0;
    // A design-wide SDC transition limit. It may only tighten the receiving cell's own
    // rule, never relax it, and it outranks the configured fallback.
    std::optional<double> sdc_max_transition_ns = std::nullopt;
  };

  // LEF-only area/perimeter queries form a grounded pre-route surrogate.
  // Zero modeled coupling does not assert zero extracted coupling or SI parity.
  // timing_effective_cap_pf is the modeled driver wire load, not solved Ceff.
  struct WireCapacitanceProfile
  {
    double area_cap_pf = 0.0;
    double edge_cap_pf = 0.0;
    double ground_cap_pf = 0.0;
    double coupling_cap_pf = 0.0;
    double timing_coupling_factor = 0.0;
    double total_cap_pf = 0.0;
    double timing_effective_cap_pf = 0.0;
  };

  struct LefCapacitanceWarningLog
  {
    std::mutex mutex;
    std::set<std::string> reported;
  };

  auto queryDbUnit() const -> std::optional<int32_t>;
  auto queryCellSupplyVoltage(const std::string& cell_master) const -> std::optional<double>;
  auto prepareClockLiberty(const Config& config) -> std::shared_ptr<const idm::RawLibertyGeneration>;
  auto queryLibertyRevision() const -> std::uint64_t;
  static auto queryParallelWorkerCount() -> std::size_t;
  auto is_design_ready() const -> bool { return _idb_design != nullptr; }
  auto is_layout_ready() const -> bool { return _idb != nullptr && _idb_layout != nullptr; }
  auto queryRequiredWireResistance(int routing_layer, double length_um, std::optional<double> wire_width_um = std::nullopt) const -> double;
  auto queryRequiredWireCapacitance(int routing_layer, double length_um, std::optional<double> wire_width_um = std::nullopt) const -> double;
  auto queryRequiredWireCapacitanceProfile(int routing_layer, double length_um, std::optional<double> wire_width_um = std::nullopt) const
      -> WireCapacitanceProfile;
  auto queryRequiredClockTimingWireCapacitanceProfile(int routing_layer, double length_um, std::optional<double> wire_width_um = std::nullopt) const
      -> WireCapacitanceProfile;
  auto queryConfiguredClockRouteSegmentRc(const Config& config) const -> ClockRouteSegmentRc;
  auto queryConfiguredClockRouteSegmentRcAffine(const Config& config, const ClockWireTechnology* technology = nullptr) const -> ClockRouteSegmentRc;
  auto queryConfiguredSignalRoutingAuthority() const -> WrapperSignalRoutingAuthority;
  auto queryClockWireTechnology(int configured_layer, const std::vector<unsigned>& clock_layers = {}, const Config* config = nullptr) const
      -> std::optional<ClockWireTechnology>;
  auto setRcModelOptions(std::optional<RcModelOptions> options) -> void { _rc_model_options = std::move(options); }
  void releaseClockSignalBounds() const { _clock_signal_bounds.reset(); }
  void releaseClockSynthesisGeometry() const
  {
    _clock_bypass_cache.reset();
    _special_net_routing_metal.reset();
  }
  auto queryClockWireOccupancy(const ClockWireTechnology& technology, const WrapperTimingGraph* signal_graph = nullptr) const
      -> std::shared_ptr<const ClockWireOccupancyMap>;
  auto buildClockWireOccupancy(const ClockWireTechnology& technology, std::span<const ClockWireRect> signal_bounds) const
      -> std::shared_ptr<const ClockWireOccupancyMap>;
  auto queryPinRoutingLayers(const std::string& master, const std::string& pin_name) const -> std::vector<int32_t>;
  // A caller needing immutable obstacles can collect movable-cell identities
  // separately, without materializing their discarded routing rectangles.
  // Where the placed hard macros close the configured clock layers (1-based routing-layer orders)
  // to a vertical wire and to a horizontal one: the box of a macro's obstructions on those layers.
  auto queryClockRouteObstructions(const std::vector<unsigned>& clock_layers, std::optional<double> wire_width_um = std::nullopt,
                                   ClockMacroBypassPolicy bypass_policy = ClockMacroBypassPolicy::kCapacityAwareUpperBypass) const -> ClockRouteObstructions;
  auto queryClockBypassFixedMetal(const ClockWireTechnology& technology, std::optional<double> wire_width_um) const -> std::vector<ClockWirePinMetal>;
  auto queryPlacedPinRoutingMetal(std::unordered_set<std::string>* movable_core_instances = nullptr,
                                  const std::unordered_set<std::string_view>* relevant_instances = nullptr,
                                  const ClockWireTechnology* technology = nullptr) const -> std::optional<std::vector<ClockWireFixedMetal>>;
  auto queryClockPinAccessObstructions(const ClockWireTechnology& technology, std::optional<double> width_um) const -> ClockRouteObstructions;
  auto queryClockPinLayers(const Pin& pin) const -> std::vector<int32_t>;
  auto queryClockPinAccess(const std::string& inst_name, const std::string& master, const std::string& pin_name, const Point<int>& canonical_location,
                           std::optional<CellOrientation> orientation) const -> std::optional<std::vector<ClockWirePinMetal>>;
  auto querySignalRoutingAuthority(std::string_view anchor_name) const -> WrapperSignalRoutingAuthority;
  static auto deriveSignalRoutingLayer(idb::IdbLayerRouting& layer, int32_t dbu_per_um) -> std::optional<WrapperSignalRoutingLayer>;
  auto queryCellOutPinCapTableAxisMax(const std::string& cell_master) const -> std::optional<double>;
  auto queryClockSourceDriveCapLimit(const ClockSourceDriveCapLimitInput& input) const -> std::optional<double>;
  auto queryClockSourceDriveCapLimit(const Config& config, const Pin* clock_source) const -> std::optional<double>;
  auto queryCellAreaUm2(const std::string& cell_master) const -> std::optional<double>;
  auto queryPinCapacitance(const Pin* pin) const -> std::optional<double>;
  auto queryPinCapacitance(const Pin* pin, bool early, WrapperTimingTransition transition) const -> std::optional<double>;
  auto queryPinSlewLimit(const PinSlewLimitInput& input) const -> std::optional<double>;
  // The receiving pin's own Liberty transition rule, or nothing when the cell, the pin
  // or its rule is unavailable.
  auto queryLibertyPinSlewLimit(const Pin* pin) const -> std::optional<double>;
  auto queryLibertyElectricalPin(std::string_view master, std::string_view port) const -> const LibertyElectricalPin&;
  // The timing build has already bound the Liberty generation. This lookup
  // reads that generation without modifying the wrapper's electrical cache.
  auto readLibertyElectricalPin(std::string_view master, std::string_view port) const -> LibertyElectricalPin;
  // The clock source's own Liberty output capacitance limit, or nothing when the cell,
  // the pin or its rule is unavailable.
  auto queryLibertyClockSourceDriveCapLimit(const Pin* clock_source) const -> std::optional<double>;
  auto queryPinSlewLimit(const Config& config, const Pin* pin) const -> std::optional<double>;
  auto queryBufferPorts(const std::string& cell_master) const -> std::optional<BufferPorts>;
  auto queryClockBufferGeometry(const std::string& cell_master, const std::string& input_pin, const std::string& output_pin) const
      -> std::optional<WrapperClockBufferGeometry>;
  auto queryCellMasterGeometry(const std::string& master_name) const -> std::optional<WrapperCellMasterGeometry>;
  auto queryCompatibleMasters(const std::string& master, const std::string& active_input, const std::string& active_output) const -> std::vector<std::string>;
  auto queryCombinationalClockGate(const std::string& master, const std::string& clock_port, const std::string& output_port) const
      -> std::optional<WrapperCombinationalClockGate>;
  auto queryClockResizeMasters(const std::string& master, const std::string& active_input, const std::string& active_output) const -> std::vector<std::string>;
  void preloadClockResizeMasters(std::span<const PreexistingInstEdit> edits) const;
  auto queryIntegratedClockGateControls(const std::string& master, const std::string& clock_port, const std::string& output_port) const
      -> std::optional<std::vector<std::string>>;
  auto queryIntegratedClockGateControlsForTiming(const std::string& master, const std::string& clock_port, const std::string& output_port) const
      -> std::optional<std::vector<std::string>>;
  auto queryClockResizePulseMargin(const std::string& master, const std::string& port, bool high, double slew_ns, double other_slew_ns, double width_ns,
                                   double period_ns) const -> std::optional<double>;
  auto queryLibertyFanoutLoad(const std::string& master, const std::string& port) const -> std::optional<double>;
  auto queryLibertyFanoutLimit(const std::string& master, const std::string& port) const -> std::optional<double>;
  auto captureClockResizePinBindings(PreexistingInstEdit& edit) const -> bool;
  auto queryInstInputDriverNet(const std::string& instance, const std::string& port) const -> std::optional<WrapperInputDriverNet>;
  auto queryMasterPinCapacitance(const std::string& master, const std::string& port) const -> std::optional<double>;
  auto countClockNetDrivers(const std::string& name) const -> std::size_t;
  auto hasOnlyClockDesignNetPins(const Design& design, const std::string& name) const -> bool;
  auto hasPreexistingNetRouting(const std::string& name) const -> bool;
  auto hasSignalTrunk(const std::string& name) const -> bool;
  auto isPreexistingRoutedNet(const std::string& name) const -> bool;
  auto hasPreexistingClockEditName(const std::string& instance, const std::string& net) const -> bool;
  auto hasPreexistingRoutedInstConnection(const std::string& inst_name) const -> bool;
  auto hasNonPgSpecialNetConnection(const std::string& inst_name) const -> bool;
  auto findLibertyCell(const std::string& cell_master) const -> idb::LibCell*;
  auto getClockLibertyMasters(const Config& config) const -> std::set<std::string>;

  // Setter
  auto set_idb_design(idb::IdbDesign* design) -> void
  {
    _idb_design = design;
    clearClockWireGeometry();
  }
  auto set_idb_layout(idb::IdbLayout* layout) -> void
  {
    _idb_layout = layout;
    clearClockWireGeometry();
  }

  // Interface
  auto read(Design& design) -> void;
  auto readClocks(Design& design, const std::vector<std::pair<std::string, std::string>>& clock_net_pairs) -> bool;
  auto readTraceClockTargets(Design& design, const std::vector<ClockTraceClockTarget>& clock_targets) -> bool;
  auto traceSdcClocks(const SdcClockTraceInput& input) const -> ClockTraceBuild;
  auto writeClocksDetailed(Design& design, const std::vector<Clock*>& clocks, const ClockWireTechnology* technology = nullptr,
                           std::span<const FastStaParasiticNetFact> routes = {}, IdbObjectRetireCallback pre_retire = {}) -> WrapperWriteSummary;
  auto collectLogicCellGeometries() const -> std::vector<WrapperCellGeometry>;
  auto queryInstGeometry(const std::string& inst_name) const -> std::optional<WrapperCellGeometry>;
  auto queryInstOrientation(const std::string& name) const -> std::optional<CellOrientation>;
  // The consumer receives nodes, nets, and cell records in canonical order.
  // Each batch remains valid only until the consumer returns.
  auto collectTimingGraph(const std::function<bool(const WrapperTimingGraph&)>& consume = {}, std::vector<ClockWireRect>* ordered_signal_bounds = nullptr) const
      -> WrapperTimingGraph;
  static auto timingPinName(const idb::IdbPin* pin) -> std::string;
  static auto timingPinInstance(const idb::IdbPin* pin) -> const std::string&;
  static auto timingNetName(const idb::IdbNet* net) -> const std::string&;
  [[nodiscard]] auto findTimingNet(const std::string& name) const -> const idb::IdbNet*;
  [[nodiscard]] auto findTimingPin(const std::string& name) const -> const idb::IdbPin*;
  auto rebuildSignalNetRc(const std::vector<Point<int>>& terminal_locations, WrapperTimingNet& net) const -> bool;

  auto queryClockPlacementEnvironment(bool footprints_only = false) const -> std::optional<CellPlacementEnvironment>;
  auto queryInstFenceRects(const std::string& inst_name) const -> std::optional<std::vector<Rect<int>>>;

 private:
  auto queryLefClockRouteSegmentRc(const Config& config) const -> ClockRouteSegmentRc;
  auto prepareClockRouteObstructionWork(ClockRouteObstructionWork& work) const -> bool;
  static auto collectClockRouteMacroObstructions(ClockRouteObstructionWork& work) -> void;
  auto finalizeClockRouteObstructions(ClockRouteObstructionWork& work) const -> ClockRouteObstructions;
  static auto isClockRouteMacro(idb::IdbInstance* inst) -> bool;
  static auto collectClockRouteMacroMetal(ClockRouteObstructionWork& work, std::size_t index) -> void;

  class CtsClockReader;
  class CtsClockIdbWriter;
  friend class CtsClockReader;
  friend class CtsClockIdbWriter;
  using MacroBypassKeepouts = std::map<std::string, std::vector<ClockWirePinMetal>>;
  struct ClockBypassCache
  {
    std::vector<int32_t> configured_ids;
    std::optional<double> wire_width_um;
    MacroBypassKeepouts keepouts;
  };

  auto clearClockWireGeometry() -> void
  {
    const std::scoped_lock guard(_clock_route_obstruction_mutex);
    _clock_route_obstructions.clear();
    _clock_route_macro_geometry.clear();
    _clock_wire_occupancy.reset();
    _clock_signal_bounds.reset();
    _special_net_routing_metal.reset();
    _clock_bypass_cache.reset();
  }

  auto collectFixedMacroObstructions() const -> std::vector<ClockWirePinMetal>;
  auto collectSpecialNetRoutingMetal() const -> const std::vector<ClockWirePinMetal>&;
  auto collectSignalNetBounds(const WrapperTimingGraph* signal_graph) const -> std::vector<ClockWireRect>;
  auto appendSignalNetBounds(idb::IdbNet* net, const WrapperTimingNet* route, std::vector<ClockWireRect>& bounds) const -> void;
  auto placedSignalNetBounds() const -> const std::vector<ClockWireRect>&;
  auto collectSaturatedMacroBypassKeepouts(const ClockWireTechnology& technology, std::optional<double> wire_width_um) const -> const MacroBypassKeepouts&;

  // DB to CTS
  static auto idbToCts(idb::IdbCoordinate<int32_t>& coord) -> Point<int>;

  // cross reference
  auto crossRef(idb::IdbPin* idb_pin, Pin* cts_pin) -> void
  {
    _idb2cts_pin_map[idb_pin] = cts_pin;
    _cts2idb_pin_map[cts_pin] = idb_pin;
  }
  auto crossRef(idb::IdbInstance* idb_inst, Inst* cts_inst) -> void
  {
    _idb2cts_inst_map[idb_inst] = cts_inst;
    _cts2idb_inst_map[cts_inst] = idb_inst;
  }
  auto crossRef(idb::IdbNet* idb_net, Net* cts_net) -> void
  {
    _idb2cts_net_map[idb_net] = cts_net;
    _cts2idb_net_map[cts_net] = idb_net;
  }

  auto loadLibertyIfNeeded() const -> void;
  auto clockLibertyMasters(const Config& config) const -> std::set<std::string>;

  idb::IdbBuilder* _idb = nullptr;
  idb::IdbDesign* _idb_design = nullptr;
  idb::IdbLayout* _idb_layout = nullptr;
  mutable std::optional<std::shared_ptr<const ClockWireOccupancyMap>> _clock_wire_occupancy;
  mutable std::optional<std::vector<ClockWireRect>> _clock_signal_bounds;
  mutable std::optional<std::vector<ClockWirePinMetal>> _special_net_routing_metal;
  mutable std::optional<ClockBypassCache> _clock_bypass_cache;
  using RouteObstructionKey = std::tuple<std::vector<unsigned>, std::optional<std::uint64_t>, ClockMacroBypassPolicy>;
  mutable std::mutex _clock_route_obstruction_mutex;
  mutable std::map<RouteObstructionKey, ClockRouteObstructions> _clock_route_obstructions;
  mutable std::vector<std::int64_t> _clock_route_macro_geometry;
  mutable bool _liberty_loaded = false;
  mutable std::uint64_t _liberty_revision = 0U;
  mutable std::shared_ptr<const idm::RawLibertyGeneration> _liberty_generation;
  std::shared_ptr<const idm::RawLibertyGeneration> _clock_liberty_generation;
  mutable std::optional<RcModelOptions> _rc_model_options;
  mutable std::unordered_map<std::string, idb::LibCell*> _lib_cell_by_master;
  mutable std::vector<std::shared_ptr<const idm::RawLibertyGeneration>> _clock_replacement_liberty;
  void loadClockReplacementMasters(const std::set<std::string>& reference_masters) const;
  auto resolveClockResizeMasters(const std::string& master, const std::string& active_input, const std::string& active_output,
                                 std::set<std::string>* prefetch) const -> std::vector<std::string>;
  void loadMissingClockMasters(const std::set<std::string>& missing) const;
  mutable std::set<std::map<std::string, idb::IdbConnectDirection>> _loaded_replacement_signatures;
  mutable std::set<std::string> _requested_clock_replacement_masters;
  mutable std::map<std::string, std::map<std::string, LibertyElectricalPin, std::less<>>, std::less<>> _liberty_electrical_pins;
  mutable LefCapacitanceWarningLog _lef_capacitance_warning_log;

  std::unordered_map<Inst*, idb::IdbInstance*> _cts2idb_inst_map;
  std::unordered_map<idb::IdbInstance*, Inst*> _idb2cts_inst_map;

  std::unordered_map<Net*, idb::IdbNet*> _cts2idb_net_map;
  std::unordered_map<idb::IdbNet*, Net*> _idb2cts_net_map;

  std::unordered_map<Pin*, idb::IdbPin*> _cts2idb_pin_map;
  std::unordered_map<idb::IdbPin*, Pin*> _idb2cts_pin_map;
};

}  // namespace icts
