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
 * @file Design.hh
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-01-11
 * @brief Aggregated design database for iCTS
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "ClockDAG.hh"
#include "Inst.hh"
#include "Net.hh"
#include "Pin.hh"

namespace icts {

class Clock;
class ClockGateResize;
class ClockPlacementCache;
struct ClockCellPlacementPlan;
struct ClockCellPlacementStatus;
struct InstEditContext;

namespace optimization {
class ClockPlacementJournal;
}

struct DesignTopologyRetirementStatus
{
  bool valid = false;
  std::size_t retirement_id = 0U;
  std::string failure_reason;
};
struct SdcClockData;

struct PreexistingPinBinding
{
  std::string net;
  std::string special_net;
  auto operator==(const PreexistingPinBinding&) const -> bool = default;
};

struct PreexistingInstEdit
{
  std::string inst_name;
  std::string original_master;
  std::string new_master;
  Point<int> original_location;
  Point<int> new_location;
  std::optional<CellOrientation> original_orientation;
  std::optional<CellOrientation> new_orientation;
  // Empty for ordinary mux normalization. Resize candidates carry the exact
  // active arc and original iDB pin membership even for pins outside CTS.
  std::string resize_input{};
  std::string resize_output{};
  std::map<std::string, PreexistingPinBinding> resize_pin_bindings{};
  bool placement_only = false;
  // A row insertion may consume at most its own width of whitespace.
  // Zero denotes an edit outside the synthesis row allocator.
  int slot_width_dbu = 0;
};

struct AbsorbedPreexistingInst
{
  std::string inst_name;
  std::set<std::string> pin_names;
  std::string original_master;
  Point<int> original_location;
};

struct ClockGateBufferMove
{
  std::string inst_name;
  std::string master;
  Point<int> original_origin;
  Point<int> new_origin;
  CellOrientation orientation;
  std::map<std::string, std::string> pin_nets;
};

struct ClockGateResizeReceipt
{
  std::string gate;
  std::vector<std::string> resized_instances;
  std::vector<ClockGateBufferMove> buffer_moves;
  std::vector<std::string> moved_neighbors;
};

struct PreexistingClockEdits
{
  std::map<std::string, PreexistingInstEdit> inst_edits;
  std::vector<ClockGateResizeReceipt> gate_resizes;
  std::map<std::string, AbsorbedPreexistingInst> absorbed_insts;
  std::set<std::string> absorbed_preexisting_net_names;
  std::set<std::string> rewired_preexisting_net_names;

  [[nodiscard]] auto absorbsPin(const std::string& pin_name) const -> bool;
};

class Design
{
 public:
  Design();
  ~Design();

  // Delete copy and move constructors
  Design(const Design& rhs) = delete;
  Design(Design&& rhs) = delete;
  auto operator=(const Design& rhs) -> Design& = delete;
  auto operator=(Design&& rhs) -> Design& = delete;

  // Reset design data
  auto reset() -> void;
  enum class ClockGraphClone
  {
    kRebuild,
    // Use for unpublished edits that rebuild and validate the resulting graph.
    kDeferRebuild,
  };
  auto clone(ClockGraphClone clock_graph = ClockGraphClone::kRebuild) const -> std::unique_ptr<Design>;
  auto swap(Design& other) noexcept -> void;

  // Getter
  auto get_clocks() const -> std::vector<Clock*>;
  auto hasNullClock() const -> bool;
  auto get_insts() const -> std::vector<Inst*>;
  auto get_pins() const -> std::vector<Pin*>;
  auto containsPin(const Pin* pin) const -> bool { return _pin_full_name_by_pin.contains(pin); }
  auto get_nets() const -> std::vector<Net*>;

  // Adder
  auto makeClock(const std::string& clock_name, const std::string& clock_net_name) -> Clock*;
  auto findClock(const std::string& clock_name, const std::string& clock_net_name) const -> Clock*;
  auto makeInst(const std::string& name) -> Inst*;
  auto commitInst(std::unique_ptr<Inst> inst) -> Inst*;
  auto findInst(const std::string& name) const -> Inst*;
  auto makePin(const std::string& name) -> Pin*;
  auto commitPin(std::unique_ptr<Pin> pin) -> Pin*;
  auto indexPin(Pin* pin) -> bool;
  auto findPin(const std::string& pin_full_name) const -> Pin*;
  auto makeNet(const std::string& name) -> Net*;
  auto commitNet(std::unique_ptr<Net> net) -> Net*;
  auto findNet(const std::string& name) const -> Net*;
  auto clearClocks() -> void;
  auto clearTopologyObjects() -> void;
  auto removeClockSynthesizedObjects(Clock& clock) -> void;
  // Ownership transfer only, after the complete reconnection has detached the
  // stage input and emptied its output net. Retired objects are NOT active design
  // members, but remain alive in this Design until reset/destruction so enclosing
  // timing undo journals cannot retain dangling instance/pin/net references.
  auto retireDisconnectedClockBuffer(Clock& clock, Inst& inst, Net& output_net, const InstEditContext& constraints) -> DesignTopologyRetirementStatus;
  // Only the reader may register endpoints outside the clock model. Opaque
  // generation-bearing handles keep later name reuse from authorizing a pin.
  struct InputBypassPin
  {
    std::uint64_t net;
    std::uint64_t term;
    bool is_instance;
    auto operator==(const InputBypassPin&) const -> bool = default;
  };
  using InputNetBypass = std::map<std::string, std::vector<InputBypassPin>>;
  auto inputNetBypass() const -> const InputNetBypass& { return _input_net_bypass; }
  // Only traced input stages can disappear during normalization. A chain
  // can be contracted in several steps, so keep the original physical IDs
  // separately from the mutable clock graph.
  using InputStagePins = std::map<std::string, InputBypassPin>;
  auto inputStagePins() const -> const InputStagePins& { return _input_stage_pins; }
  void rememberInputObjects(InputNetBypass bypass = {}, InputStagePins stages = {});
  // Only call after physical commit. Transfer preallocated nodes without
  // changing the reader's bypass table or accepting unrelated name collisions.
  void rememberPublishedObjects(std::set<std::string>&& instances, std::set<std::string>&& nets) noexcept
  {
    _input_insts.merge(instances);
    _input_nets.merge(nets);
  }
  auto isInputInst(const std::string& name) const -> bool { return _input_insts.contains(name); }
  auto isInputNet(const std::string& name) const -> bool { return _input_nets.contains(name); }
  auto protectsConnections(const Net& net) const -> bool;
  auto applyEditConstraints(const SdcClockData& constraints) -> void;
  auto edit_constraints_resolved() const -> bool { return _edit_constraints_resolved; }
  auto dont_touch_insts() const -> const std::set<std::string>& { return _dont_touch_insts; }
  auto size_only_insts() const -> const std::set<std::string>& { return _size_only_insts; }
  auto dont_touch_nets() const -> const std::set<std::string>& { return _dont_touch_nets; }
  auto constrained_nets() const -> const std::set<std::string>& { return _constrained_nets; }
  auto preexisting_clock_edits() const -> const PreexistingClockEdits& { return _preexisting_clock_edits; }
  auto absorbPreexistingClockBuffer(Clock& clock, Inst& inst, Net& retired_net, const InstEditContext& context) -> bool;
  auto absorbPreexistingInverterPair(Clock& clock, Inst& first, Inst& second, const InstEditContext& context) -> bool;
  auto editPreexistingClockMux(Clock& clock, Inst& inst, PreexistingInstEdit edit, const std::map<std::string, Point<int>>& pin_locations,
                               const InstEditContext& context) -> bool;
  auto get_clock_dag() const -> const ClockDAG& { return _clock_dag; }
  auto rebuildClockDAG() -> bool;
  static auto getPinFullName(const Pin* pin) -> std::string;

 private:
  friend class ClockGateResize;
  friend class ClockRowRepair;
  friend auto ApplyClockCellPlacementPlan(Design&, const ClockCellPlacementPlan&, ClockPlacementCache*) -> ClockCellPlacementStatus;
  friend class optimization::ClockPlacementJournal;
  auto stageClockGateResize(const Clock& clock, const PreexistingInstEdit& edit, bool gate, const std::map<std::string, Point<int>>& pin_locations) -> bool;

  friend struct DesignClockGraphTestAccess;

  auto removeInst(Inst* inst) -> void;
  auto removePin(Pin* pin) -> void;
  auto removeNet(Net* net) -> void;

  struct RetiredClockBuffer;
  std::vector<std::unique_ptr<RetiredClockBuffer>> _retired_clock_buffers;
  std::vector<std::unique_ptr<Clock>> _clocks;
  std::vector<std::unique_ptr<Inst>> _insts;
  std::vector<std::unique_ptr<Pin>> _pins;
  std::vector<std::unique_ptr<Net>> _nets;
  std::unordered_map<std::string, std::unordered_map<std::string, Clock*>> _clock_by_name_and_net;
  std::unordered_map<const Inst*, std::string> _inst_name_by_inst;
  std::unordered_map<std::string_view, Inst*> _inst_by_name;
  std::unordered_map<const Pin*, std::string> _pin_full_name_by_pin;
  std::unordered_map<std::string_view, Pin*> _pin_by_full_name;
  std::unordered_map<const Net*, std::string> _net_name_by_net;
  std::unordered_map<std::string_view, Net*> _net_by_name;
  ClockDAG _clock_dag;
  bool _edit_constraints_resolved = false;
  InputNetBypass _input_net_bypass;
  InputStagePins _input_stage_pins;
  std::set<std::string> _input_insts;
  std::set<std::string> _input_nets;
  std::set<std::string> _dont_touch_insts;
  std::set<std::string> _size_only_insts;
  std::set<std::string> _dont_touch_nets;
  std::set<std::string> _constrained_nets;
  PreexistingClockEdits _preexisting_clock_edits;
};

}  // namespace icts
