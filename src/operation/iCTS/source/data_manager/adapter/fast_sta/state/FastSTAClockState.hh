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
 * @file FastSTAClockState.hh
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-05-19
 * @brief CTS fast STA resident graph state.
 */

#pragma once

#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "FastSTAClockNetParasitic.hh"
#include "FastSTAClockTiming.hh"
#include "FastSTATypes.hh"
#include "constraints/ElectricalLimits.hh"
#include "constraints/TimingConstraints.hh"
#include "design/CellPlacement.hh"
#include "liberty_model/FastSTALibertyModel.hh"
#include "wire/ClockWireTechnology.hh"

namespace idb {
class IdbNet;
class IdbPin;
}  // namespace idb

namespace icts {

enum class FastStaNodeKind : std::uint8_t
{
  kSource,
  kBufferInput,
  kBufferOutput,
  kSink
};

enum class FastStaNodeDomain : std::uint8_t
{
  kClock,
  kLogic,
  kAbsorbed
};

enum class FastStaNetDomain : std::uint8_t
{
  kClock,
  kLogic,
  kAbsorbed
};

// The outer vector allocates the early/late matrices only for clock propagation.
template <typename State>
using FastStaClockSlewStates = std::vector<std::array<std::array<State, 2U>, 2U>>;

// Logic pins and nets do not need the per-source clock waveforms. Copies
// (including rollback records) retain independent value semantics.
template <typename Matrix>
class FastStaClockMatrix
{
 public:
  FastStaClockMatrix() = default;
  FastStaClockMatrix(const FastStaClockMatrix& other) : _values(other._values ? std::make_unique<Matrix>(*other._values) : nullptr) {}
  FastStaClockMatrix(FastStaClockMatrix&&) noexcept = default;
  auto operator=(FastStaClockMatrix&&) noexcept -> FastStaClockMatrix& = default;
  auto operator=(const FastStaClockMatrix& other) -> FastStaClockMatrix&
  {
    if (this != &other) {
      _values = other._values ? std::make_unique<Matrix>(*other._values) : nullptr;
    }
    return *this;
  }

  [[nodiscard]] auto hasValue() const -> bool { return static_cast<bool>(_values); }

  [[nodiscard]] auto values() const -> const Matrix&
  {
    static const Matrix empty{};
    return _values ? *_values : empty;
  }
  [[nodiscard]] auto size() const -> std::size_t { return std::tuple_size_v<Matrix>; }
  [[nodiscard]] auto at(std::size_t index) const -> const typename Matrix::value_type& { return values().at(index); }
  auto at(std::size_t index) -> typename Matrix::value_type&
  {
    if (!_values) {
      _values = std::make_unique<Matrix>();
    }
    return _values->at(index);
  }

  [[nodiscard]] auto operator[](std::size_t index) const -> const typename Matrix::value_type& { return at(index); }

 private:
  std::unique_ptr<Matrix> _values;
};

using FastStaTimingEdges = std::array<FastStaTimingPoint, 2U>;
using FastStaLogicTags = FastStaClockMatrix<std::array<std::vector<FastStaTimingPoint>, 2U>>;

using FastStaPinCaps = std::array<std::array<double, 2U>, 2U>;

class FastStaOutputNets
{
 public:
  FastStaOutputNets() = default;
  FastStaOutputNets(std::initializer_list<FastStaNetId> ids) { assign(ids); }
  FastStaOutputNets(const FastStaOutputNets& other) { assign(other.values()); }
  FastStaOutputNets(FastStaOutputNets&& other) noexcept : _value(std::exchange(other._value, kInvalidFastStaNetId)) {}
  ~FastStaOutputNets() { clear(); }

  auto operator=(const FastStaOutputNets& other) -> FastStaOutputNets&
  {
    if (this != &other) {
      assign(other.values());
    }
    return *this;
  }

  auto operator=(FastStaOutputNets&& other) noexcept -> FastStaOutputNets&
  {
    if (this != &other) {
      clear();
      _value = std::exchange(other._value, kInvalidFastStaNetId);
    }
    return *this;
  }

  auto operator=(const std::vector<FastStaNetId>& ids) -> FastStaOutputNets&
  {
    assign(ids);
    return *this;
  }

  auto operator=(std::initializer_list<FastStaNetId> ids) -> FastStaOutputNets&
  {
    assign(ids);
    return *this;
  }

  [[nodiscard]] auto values() const -> std::span<const FastStaNetId>
  {
    if (isMultiple()) {
      return std::span<const FastStaNetId>(*multipleValues());
    }
    return {&_value, _value == kInvalidFastStaNetId ? 0U : 1U};
  }

  [[nodiscard]] auto begin() const { return values().begin(); }
  [[nodiscard]] auto end() const { return values().end(); }
  [[nodiscard]] auto size() const -> std::size_t { return values().size(); }
  [[nodiscard]] auto empty() const -> bool { return _value == kInvalidFastStaNetId; }
  [[nodiscard]] auto front() const -> FastStaNetId { return values().front(); }

  auto push_back(FastStaNetId id) -> void
  {
    if (isMultiple()) {
      multipleValues()->push_back(id);
    } else if (empty()) {
      setSingle(id);
    } else {
      setMultiple(std::make_unique<NetList>(std::initializer_list<FastStaNetId>{_value, id}));
    }
  }

  auto erase(FastStaNetId id) -> void
  {
    if (isMultiple()) {
      auto* values = multipleValues();
      std::erase(*values, id);
      if (values->size() <= 1U) {
        const auto remaining = values->empty() ? kInvalidFastStaNetId : values->front();
        delete values;
        setSingle(remaining);
      }
    } else if (_value == id) {
      _value = kInvalidFastStaNetId;
    }
  }

  auto clear() noexcept -> void
  {
    if (isMultiple()) {
      delete multipleValues();
    }
    _value = kInvalidFastStaNetId;
  }

 private:
  using NetList = std::vector<FastStaNetId>;
  static constexpr auto kListFlag = FastStaNetId{1} << (std::numeric_limits<FastStaNetId>::digits - 1U);
  static_assert(sizeof(FastStaNetId) == sizeof(std::uintptr_t));

  [[nodiscard]] auto isMultiple() const -> bool { return !empty() && (_value & kListFlag) != 0U; }
  [[nodiscard]] auto multipleValues() const -> NetList* { return reinterpret_cast<NetList*>(_value & ~kListFlag); }

  auto setSingle(FastStaNetId id) -> void
  {
    if (id != kInvalidFastStaNetId && id >= kListFlag) {
      throw std::length_error("FastSTA output net index out of range");
    }
    _value = id;
  }

  auto setMultiple(std::unique_ptr<NetList> values) -> void
  {
    const auto address = reinterpret_cast<std::uintptr_t>(values.get());
    if ((address & kListFlag) != 0U) {
      throw std::overflow_error("FastSTA output net list address out of range");
    }
    clear();
    _value = address | kListFlag;
    (void) values.release();
  }

  auto assign(std::span<const FastStaNetId> ids) -> void
  {
    if (ids.size() > 1U) {
      setMultiple(std::make_unique<NetList>(ids.begin(), ids.end()));
    } else {
      clear();
      setSingle(ids.empty() ? kInvalidFastStaNetId : ids.front());
    }
  }

  FastStaNetId _value = kInvalidFastStaNetId;
};

class FastStaIncomingNet
{
 public:
  FastStaIncomingNet() = default;
  FastStaIncomingNet(FastStaNetId id) { *this = id; }

  auto operator=(FastStaNetId id) -> FastStaIncomingNet&
  {
    if (id == kInvalidFastStaNetId) {
      _id = kInvalidFastStaPointIndex;
    } else if (id < kInvalidFastStaPointIndex) {
      _id = static_cast<FastStaPointIndex>(id);
    } else {
      throw std::length_error("FastSTA incoming net index out of range");
    }
    return *this;
  }

  [[nodiscard]] operator FastStaNetId() const { return _id == kInvalidFastStaPointIndex ? kInvalidFastStaNetId : _id; }

 private:
  FastStaPointIndex _id = kInvalidFastStaPointIndex;
};

struct FastStaPinModel
{
  const std::string* master;
  const std::string* port;
  const std::string* function;
  const std::string* three_state;
  FastStaPinCaps capacitance;
  double input_cap_pf;
  double max_slew_ns;
};

struct FastStaNodeSide
{
  std::string name;
  std::string inst_name;
  std::string pin_alias;
  std::optional<std::string> master;
  std::optional<std::string> port;
  std::optional<std::string> function;
  std::optional<std::string> three_state;
  std::optional<FastStaPinCaps> caps;
  std::optional<double> input_cap_pf;
  std::optional<double> max_slew_ns;
  std::string clock_name;
  std::string clock_from_port;
  std::string clock_to_port;
  FastStaClockMatrix<std::array<FastStaTimingPoint, 1U>> clock_scalar_timing;
  FastStaClockMatrix<FastStaTimingEdges> early_timing;
  FastStaClockMatrix<FastStaTimingEdges> late_timing;
  FastStaClockMatrix<std::array<std::array<FastStaTimingPoint, 2U>, 2U>> clock_early_timing;
  FastStaClockMatrix<std::array<std::array<FastStaTimingPoint, 2U>, 2U>> clock_late_timing;
  FastStaClockSlewStates<FastStaClockWorstWaveform> clock_worst_slew_timing;
  double internal_power_w = 0.0;
  double leakage_power_w = 0.0;
  double area_um2 = 0.0;
  double arrival_seed_early_ns = 0.0;
  double arrival_seed_late_ns = 0.0;
  double slew_seed_early_ns = 0.0;
  double slew_seed_late_ns = 0.0;
};

class FastStaNodeSideRef
{
 public:
  FastStaNodeSideRef() = default;
  FastStaNodeSideRef(const FastStaNodeSideRef& other) : _shared(other._shared) { retain(); }
  FastStaNodeSideRef(FastStaNodeSideRef&& other) noexcept : _shared(std::exchange(other._shared, nullptr)) {}
  ~FastStaNodeSideRef() { release(); }

  auto operator=(FastStaNodeSideRef other) noexcept -> FastStaNodeSideRef&
  {
    swap(other);
    return *this;
  }

  [[nodiscard]] static auto make() -> FastStaNodeSideRef { return FastStaNodeSideRef(new Shared); }
  [[nodiscard]] auto clone() const -> FastStaNodeSideRef { return FastStaNodeSideRef(_shared == nullptr ? nullptr : new Shared(_shared->value)); }
  [[nodiscard]] auto unique() const -> bool { return _shared == nullptr || _shared->references.load(std::memory_order_acquire) == 1U; }
  [[nodiscard]] explicit operator bool() const { return _shared != nullptr; }
  [[nodiscard]] auto operator*() -> FastStaNodeSide& { return _shared->value; }
  [[nodiscard]] auto operator*() const -> const FastStaNodeSide& { return _shared->value; }

  auto swap(FastStaNodeSideRef& other) noexcept -> void { std::swap(_shared, other._shared); }

 private:
  struct Shared
  {
    Shared() = default;
    explicit Shared(const FastStaNodeSide& source) : value(source) {}
    std::atomic<std::size_t> references{1U};
    FastStaNodeSide value;
  };

  explicit FastStaNodeSideRef(Shared* shared) : _shared(shared) {}

  auto retain() -> void
  {
    if (_shared != nullptr) {
      _shared->references.fetch_add(1U, std::memory_order_relaxed);
    }
  }

  auto release() -> void
  {
    if (_shared != nullptr && _shared->references.fetch_sub(1U, std::memory_order_acq_rel) == 1U) {
      delete _shared;
    }
  }

  Shared* _shared = nullptr;
};

class FastStaOptionalOrientation
{
 public:
  FastStaOptionalOrientation() = default;
  FastStaOptionalOrientation(std::nullopt_t) {}
  FastStaOptionalOrientation(CellOrientation value) { *this = value; }
  FastStaOptionalOrientation(std::optional<CellOrientation> value) { *this = value; }

  auto operator=(CellOrientation value) -> FastStaOptionalOrientation&
  {
    _value = static_cast<std::uint8_t>(value) + 1U;
    return *this;
  }
  auto operator=(std::optional<CellOrientation> value) -> FastStaOptionalOrientation&
  {
    _value = value ? static_cast<std::uint8_t>(*value) + 1U : 0U;
    return *this;
  }
  auto operator=(std::nullopt_t) -> FastStaOptionalOrientation&
  {
    _value = 0U;
    return *this;
  }

  [[nodiscard]] auto has_value() const -> bool { return _value != 0U; }
  [[nodiscard]] explicit operator bool() const { return has_value(); }
  [[nodiscard]] auto value() const -> CellOrientation { return static_cast<CellOrientation>(_value - 1U); }
  [[nodiscard]] auto operator*() const -> CellOrientation { return value(); }
  [[nodiscard]] auto value_or(CellOrientation fallback) const -> CellOrientation { return has_value() ? value() : fallback; }
  auto reset() -> void { _value = 0U; }
  [[nodiscard]] operator std::optional<CellOrientation>() const { return has_value() ? std::optional<CellOrientation>{value()} : std::nullopt; }

  friend auto operator==(FastStaOptionalOrientation, FastStaOptionalOrientation) -> bool = default;
  friend auto operator==(FastStaOptionalOrientation lhs, CellOrientation rhs) -> bool { return lhs.has_value() && *lhs == rhs; }
  friend auto operator==(FastStaOptionalOrientation lhs, std::optional<CellOrientation> rhs) -> bool
  {
    return lhs.operator std::optional<CellOrientation>() == rhs;
  }
  friend auto operator==(std::optional<CellOrientation> lhs, FastStaOptionalOrientation rhs) -> bool
  {
    return lhs == rhs.operator std::optional<CellOrientation>();
  }

 private:
  std::uint8_t _value = 0U;
};

class FastStaOptionalBool
{
 public:
  FastStaOptionalBool() = default;
  FastStaOptionalBool(std::nullopt_t) {}
  FastStaOptionalBool(bool value) { *this = value; }
  FastStaOptionalBool(std::optional<bool> value) { *this = value; }

  auto operator=(bool value) -> FastStaOptionalBool&
  {
    _value = value ? 2U : 1U;
    return *this;
  }
  auto operator=(std::optional<bool> value) -> FastStaOptionalBool&
  {
    _value = value ? (*value ? 2U : 1U) : 0U;
    return *this;
  }
  auto operator=(std::nullopt_t) -> FastStaOptionalBool&
  {
    _value = 0U;
    return *this;
  }

  [[nodiscard]] auto has_value() const -> bool { return _value != 0U; }
  [[nodiscard]] explicit operator bool() const { return has_value(); }
  [[nodiscard]] auto value() const -> bool { return _value == 2U; }
  [[nodiscard]] auto operator*() const -> bool { return value(); }
  [[nodiscard]] auto value_or(bool fallback) const -> bool { return has_value() ? value() : fallback; }
  auto reset() -> void { _value = 0U; }
  [[nodiscard]] operator std::optional<bool>() const { return has_value() ? std::optional<bool>{value()} : std::nullopt; }

  friend auto operator==(FastStaOptionalBool, FastStaOptionalBool) -> bool = default;
  friend auto operator==(FastStaOptionalBool lhs, bool rhs) -> bool { return lhs.has_value() && *lhs == rhs; }
  friend auto operator==(FastStaOptionalBool lhs, std::optional<bool> rhs) -> bool { return lhs.operator std::optional<bool>() == rhs; }
  friend auto operator==(std::optional<bool> lhs, FastStaOptionalBool rhs) -> bool { return lhs == rhs.operator std::optional<bool>(); }

 private:
  std::uint8_t _value = 0U;
};

struct FastStaNode
{
  FastStaOutputNets output_net_ids;
  const idb::IdbPin* source_pin = nullptr;
  const FastStaPinModel* source_model = nullptr;

 private:
  FastStaNodeSideRef _side;

 public:
  FastStaPoint location{};
  FastStaIncomingNet incoming_net_id;

  FastStaOptionalOrientation physical_orientation;
  FastStaOptionalBool case_value;
  FastStaNodeKind kind : 2 = FastStaNodeKind::kSink;
  FastStaNodeDomain domain : 2 = FastStaNodeDomain::kClock;
  FastStaTransition clock_trigger_transition : 1 = FastStaTransition::kRise;
  bool pin_name_is_canonical : 1 = false;
  bool top_level : 1 = false;
  bool input : 1 = false;
  bool output : 1 = false;
  bool inout : 1 = false;
  bool clock_pin : 1 = false;
  bool clock_inactive : 1 = false;
  bool clock_edge_triggered : 1 = false;
  bool input_cap_profile_available : 1 = false;
  bool slew_limit_from_master : 1 = false;

  [[nodiscard]] auto side() const -> const FastStaNodeSide&
  {
    static const FastStaNodeSide empty;
    return _side ? *_side : empty;
  }
  auto editSide() -> FastStaNodeSide&
  {
    if (!_side) {
      _side = FastStaNodeSideRef::make();
    } else if (!_side.unique()) {
      _side = _side.clone();
    }
    return *_side;
  }
  [[nodiscard]] auto hasSide() const -> bool { return static_cast<bool>(_side); }

  [[nodiscard]] auto name() const -> std::string;
  [[nodiscard]] auto instName() const -> const std::string&;

  // Synthetic records and retired live pins own their identity.
  auto setName(std::string name) -> void { editSide().name = std::move(name); }
  auto setInstName(std::string name) -> void { editSide().inst_name = std::move(name); }
  auto retainIdentity() -> void
  {
    if (source_pin != nullptr) {
      setName(name());
      setInstName(instName());
      source_pin = nullptr;
    }
  }

  [[nodiscard]] auto cellMaster() const -> const std::string& { return text(side().master, &FastStaPinModel::master); }
  [[nodiscard]] auto portName() const -> const std::string& { return text(side().port, &FastStaPinModel::port); }
  [[nodiscard]] auto logicFunction() const -> const std::string& { return text(side().function, &FastStaPinModel::function); }
  [[nodiscard]] auto threeStateFunction() const -> const std::string& { return text(side().three_state, &FastStaPinModel::three_state); }
  [[nodiscard]] auto inputCaps() const -> const FastStaPinCaps&
  {
    static const FastStaPinCaps empty{};
    const auto& caps = side().caps;
    return caps ? *caps : source_model ? source_model->capacitance : empty;
  }

  auto setCellMaster(std::string name) -> void { editSide().master = std::move(name); }
  auto setPortName(std::string name) -> void { editSide().port = std::move(name); }
  auto setLogicFunction(std::string value) -> void { editSide().function = std::move(value); }
  auto setThreeStateFunction(std::string value) -> void { editSide().three_state = std::move(value); }
  auto setInputCaps(const FastStaPinCaps& caps) -> void { editSide().caps = caps; }

  [[nodiscard]] auto pinName() const -> std::string { return pin_name_is_canonical ? name() : side().pin_alias; }
  auto setPinName(const std::string& value) -> void
  {
    pin_name_is_canonical = value == name();
    if (hasSide() || (!pin_name_is_canonical && !value.empty())) {
      editSide().pin_alias = pin_name_is_canonical ? std::string{} : value;
    }
  }

  [[nodiscard]] auto clockTiming() const -> const FastStaTimingPoint& { return side().clock_scalar_timing.at(0U); }
  auto setClockTiming(const FastStaTimingPoint& value) -> void
  {
    if (value.valid) {
      editSide().clock_scalar_timing.at(0U) = value;
    } else if (hasSide()) {
      editSide().clock_scalar_timing = {};
    }
  }

  [[nodiscard]] auto inputCapPf() const -> double { return side().input_cap_pf.value_or(source_model ? source_model->input_cap_pf : 0.0); }

  auto setInputCapPf(double cap) -> void
  {
    if (cap != inputCapPf()) {
      editSide().input_cap_pf = cap;
    }
  }

  [[nodiscard]] auto maxSlewNs() const -> double { return side().max_slew_ns.value_or(source_model ? source_model->max_slew_ns : 0.0); }

  auto setUniformSlewLimit(double limit_ns, bool from_master) -> void
  {
    if (limit_ns != maxSlewNs()) {
      editSide().max_slew_ns = limit_ns;
    }
    slew_limit_from_master = from_master;
  }

 private:
  [[nodiscard]] auto text(const std::optional<std::string>& custom, const std::string* FastStaPinModel::* model) const -> const std::string&
  {
    static const std::string empty;
    return custom ? *custom : source_model != nullptr ? *(source_model->*model) : empty;
  }
};

static_assert(sizeof(FastStaOutputNets) == 8U);
static_assert(sizeof(FastStaNodeSideRef) == 8U);
static_assert(sizeof(FastStaNode) <= 48U);

struct FastStaNodeInit
{
  FastStaNodeKind kind = FastStaNodeKind::kSink;
  std::string name = "";
  std::string inst_name = "";
  std::string cell_master = "";
  FastStaPoint location{};
  std::optional<CellOrientation> physical_orientation = std::nullopt;
  double input_cap_pf = 0.0;
  std::array<std::array<double, 2U>, 2U> input_cap_pf_by_timing{};
  double max_slew_ns = 0.0;
  FastStaNetId incoming_net_id = kInvalidFastStaNetId;
  std::vector<FastStaNetId> output_net_ids;
  double internal_power_w = 0.0;
  double leakage_power_w = 0.0;
  double area_um2 = 0.0;
  double arrival_seed_early_ns = 0.0;
  double arrival_seed_late_ns = 0.0;
  double slew_seed_early_ns = 0.0;
  double slew_seed_late_ns = 0.0;
  bool top_level = false;
  FastStaNodeDomain domain = FastStaNodeDomain::kClock;
  std::string port_name = "";
  std::string logic_function = "";
  std::string three_state_function = "";
  std::string clock_name = "";
  std::optional<bool> case_value = std::nullopt;
  bool input = false;
  bool output = false;
  bool inout = false;
  bool clock_pin = false;
  bool clock_inactive = false;
  std::string clock_from_port = "";
  std::string clock_to_port = "";
  bool clock_edge_triggered = false;
  FastStaTransition clock_trigger_transition = FastStaTransition::kRise;
  bool input_cap_profile_available = false;
  bool slew_limit_from_master = false;
};

inline auto MakeFastStaNode(FastStaNodeInit input) -> FastStaNode
{
  FastStaNode node;
  node.kind = input.kind;
  node.domain = input.domain;
  node.location = input.location;
  node.physical_orientation = input.physical_orientation;
  node.incoming_net_id = input.incoming_net_id;
  node.output_net_ids = input.output_net_ids;
  node.case_value = input.case_value;
  node.top_level = input.top_level;
  node.input = input.input;
  node.output = input.output;
  node.inout = input.inout;
  node.clock_pin = input.clock_pin;
  node.clock_inactive = input.clock_inactive;
  node.clock_edge_triggered = input.clock_edge_triggered;
  node.clock_trigger_transition = input.clock_trigger_transition;
  node.setInputCapPf(input.input_cap_pf);
  node.input_cap_profile_available = input.input_cap_profile_available;
  node.setUniformSlewLimit(input.max_slew_ns, input.slew_limit_from_master);
  auto& side = node.editSide();
  side.name = std::move(input.name);
  side.inst_name = std::move(input.inst_name);
  side.master = std::move(input.cell_master);
  side.port = std::move(input.port_name);
  side.function = std::move(input.logic_function);
  side.three_state = std::move(input.three_state_function);
  side.caps = input.input_cap_pf_by_timing;
  side.clock_name = std::move(input.clock_name);
  side.clock_from_port = std::move(input.clock_from_port);
  side.clock_to_port = std::move(input.clock_to_port);
  side.area_um2 = input.area_um2;
  side.internal_power_w = input.internal_power_w;
  side.leakage_power_w = input.leakage_power_w;
  side.arrival_seed_early_ns = input.arrival_seed_early_ns;
  side.arrival_seed_late_ns = input.arrival_seed_late_ns;
  side.slew_seed_early_ns = input.slew_seed_early_ns;
  side.slew_seed_late_ns = input.slew_seed_late_ns;
  return node;
}

// A top-level IO pin retained outside the balanced timing-node roster. Its
// identity and location participate in input-graph matching and its physical
// connection counts toward fanout. RC-terminal/load propagation is separate.
struct FastStaNetIgnoreTerminal
{
  std::string name = "";
  FastStaPoint location{};
};

struct FastStaNet
{
  FastStaPointIndex driver_node_id = kInvalidFastStaPointIndex;
  std::uint32_t load_begin = kInvalidFastStaPointIndex;
  std::uint32_t load_count = 0U;
  FastStaNetDomain domain = FastStaNetDomain::kClock;
  // External PAD aliases have electrical terminals but no in-chip wire.
  bool external_pad_boundary = false;
  bool has_routed_clock_geometry = false;
  bool reuse_clock_reduction = false;
  bool reduction_captured = false;
  double wire_cap_pf = 0.0;
  double load_cap_pf = 0.0;
  const idb::IdbNet* source_net = nullptr;
  // RC storage is owned by the context in contiguous import/reduction batches.
  const FastStaSignalRc* signal_rc = nullptr;

  struct ClockState
  {
    std::string name;
    std::vector<FastStaNodeId> load_node_ids;
    std::shared_ptr<std::vector<FastStaRcNodeId>> load_rc_node_ids;
    std::vector<FastStaNetIgnoreTerminal> ignore_terminals;
    std::vector<std::array<FastStaDmpDriverResult, 2U>> driver_timing_by_state;
    FastStaClockMatrix<std::array<std::array<std::array<FastStaDmpDriverResult, 2U>, 2U>, 2U>> clock_driver_timing_by_state;
    FastStaClockSlewStates<FastStaDmpDriverResult> clock_worst_slew_driver_timing;
    std::shared_ptr<FastStaNetParasitic> parasitic;
    double max_cap_pf = 0.0;
    double max_fanout = 0.0;
    double switching_power_w = 0.0;
    double wire_resistance_ohm = 0.0;
    int64_t total_wirelength_dbu = 0;
  };

  [[nodiscard]] auto clockState() const -> const ClockState& { return _clock.at(0U); }
  auto editClockState() -> ClockState& { return _clock.at(0U); }

  [[nodiscard]] auto name() const -> const std::string&;
  auto setDriver(FastStaNodeId id) -> void { driver_node_id = id == kInvalidFastStaNodeId ? kInvalidFastStaPointIndex : FastStaPointIndexOf(id); }
  auto setName(std::string name) -> void { editClockState().name = std::move(name); }

  [[nodiscard]] auto loads(std::span<const FastStaNodeId> signal_loads) const -> std::span<const FastStaNodeId>
  {
    return load_begin == kInvalidFastStaPointIndex ? std::span<const FastStaNodeId>(clockState().load_node_ids) : signal_loads.subspan(load_begin, load_count);
  }

  [[nodiscard]] auto mutableLoads() -> std::vector<FastStaNodeId>&
  {
    load_begin = kInvalidFastStaPointIndex;
    load_count = 0U;
    return editClockState().load_node_ids;
  }

  [[nodiscard]] auto loadRcNodes() const -> const std::vector<FastStaRcNodeId>&
  {
    static const std::vector<FastStaRcNodeId> empty;
    const auto& ids = clockState().load_rc_node_ids;
    return ids ? *ids : empty;
  }

  auto editLoadRcNodes() -> std::vector<FastStaRcNodeId>&
  {
    auto& ids = editClockState().load_rc_node_ids;
    if (!ids) {
      ids = std::make_shared<std::vector<FastStaRcNodeId>>();
    } else if (!ids.unique()) {
      ids = std::make_shared<std::vector<FastStaRcNodeId>>(*ids);
    }
    return *ids;
  }

  void clearLoadRcNodes() { editClockState().load_rc_node_ids.reset(); }

  void shareLoadRcNodes(const FastStaNet& source) { editClockState().load_rc_node_ids = source.clockState().load_rc_node_ids; }

  [[nodiscard]] auto parasitic() const -> const FastStaNetParasitic&
  {
    static const FastStaNetParasitic empty;
    const auto& rc = clockState().parasitic;
    return rc ? *rc : empty;
  }
  auto editParasitic() -> FastStaNetParasitic&
  {
    auto& rc = editClockState().parasitic;
    if (!rc) {
      rc = std::make_shared<FastStaNetParasitic>();
    } else if (!rc.unique()) {
      rc = std::make_shared<FastStaNetParasitic>(*rc);
    }
    return *rc;
  }
  auto shareParasitic(const FastStaNet& source) -> void { editClockState().parasitic = source.clockState().parasitic; }

  auto clearParasitic() -> void
  {
    if (_clock.hasValue()) {
      editClockState().parasitic = {};
      clearLoadRcNodes();
    }
  }

  auto releaseSignalScratch() -> void
  {
    if (source_net && clockState().name.empty() && clockState().ignore_terminals.empty() && clockState().load_node_ids.empty() && clockState().max_cap_pf == 0.0
        && clockState().max_fanout == 0.0 && clockState().switching_power_w == 0.0) {
      _clock = {};
    } else {
      clearParasitic();
    }
  }

  [[nodiscard]] auto reducedSignal() const -> const FastStaSignalReduction* { return signal_rc ? signal_rc->reduction : nullptr; }

  [[nodiscard]] auto resolveRcTerminal(FastStaNodeId terminal, std::span<const FastStaNodeId> loads) const -> FastStaNodeId
  {
    if (!parasitic().terminals_are_slots) {
      return terminal;
    }
    return terminal == 0U ? driver_node_id : terminal <= loads.size() ? loads[terminal - 1U] : kInvalidFastStaNodeId;
  }

  [[nodiscard]] auto parasiticValid() const -> bool { return reducedSignal() != nullptr || parasitic().valid; }

  [[nodiscard]] auto maxFanout() const -> double { return signal_rc ? signal_rc->max_fanout : clockState().max_fanout; }

  [[nodiscard]] auto wireResistanceOhm() const -> double { return signal_rc ? signal_rc->wire_resistance_ohm : clockState().wire_resistance_ohm; }

  [[nodiscard]] auto totalWirelengthDbu() const -> int64_t { return signal_rc ? signal_rc->total_wirelength_dbu : clockState().total_wirelength_dbu; }

  [[nodiscard]] auto driverPi(std::size_t analysis, std::size_t edge) const -> const FastStaPiModel&
  {
    const auto* reduced = reducedSignal();
    return reduced ? reduced->pi(analysis, edge) : parasitic().driverPiByTiming().at(analysis).at(edge);
  }

  [[nodiscard]] auto driverPiByTiming() const -> FastStaTimingPiModels
  {
    return {{{driverPi(0U, 0U), driverPi(0U, 1U)}, {driverPi(1U, 0U), driverPi(1U, 1U)}}};
  }

  [[nodiscard]] auto lateralCapPf() const -> double
  {
    const auto* reduced = reducedSignal();
    return reduced ? reduced->lateral_cap_pf : parasitic().lateral_cap_pf;
  }

  auto resetDriverTiming() -> void
  {
    if (_clock.hasValue()) {
      auto& states = editClockState();
      states.driver_timing_by_state.clear();
      states.clock_driver_timing_by_state = {};
      states.clock_worst_slew_driver_timing.clear();
    }
  }

 private:
  FastStaClockMatrix<std::array<ClockState, 1U>> _clock;
};

using FastStaSymbolId = std::uint32_t;

class FastStaSymbols
{
 public:
  auto intern(const std::string& name) -> FastStaSymbolId
  {
    if (name.empty()) {
      return 0U;
    }
    const auto next = FastStaPointIndexOf(_names.size());
    auto [entry, inserted] = _ids.try_emplace(name, next);
    if (inserted) {
      _names.push_back(&entry->first);
    }
    return entry->second;
  }

  [[nodiscard]] auto get(FastStaSymbolId id) const -> const std::string& { return *_names.at(id); }

 private:
  inline static const std::string _empty;
  std::unordered_map<std::string, FastStaSymbolId> _ids;
  std::vector<const std::string*> _names{&_empty};
};

struct FastStaTimingArc
{
  FastStaPointIndex from_node_id = kInvalidFastStaPointIndex;
  FastStaPointIndex to_node_id = kInvalidFastStaPointIndex;
  FastStaSymbolId cell_master = 0U;
  FastStaSymbolId from_port = 0U;
  FastStaSymbolId to_port = 0U;
  bool positive_unate = false;
  bool negative_unate = false;
  bool clock_gate_boundary = false;
};

struct FastStaTimingLaunch
{
  FastStaPointIndex output_node_id = kInvalidFastStaPointIndex;
  FastStaPointIndex clock_node_id = kInvalidFastStaPointIndex;
  FastStaSymbolId cell_master = 0U;
  FastStaSymbolId clock_port = 0U;
  FastStaSymbolId output_port = 0U;
  FastStaTransition clock_transition = FastStaTransition::kRise;
};

struct FastStaTimingCheck
{
  FastStaPointIndex data_node_id = kInvalidFastStaPointIndex;
  FastStaPointIndex clock_node_id = kInvalidFastStaPointIndex;
  FastStaSymbolId cell_master = 0U;
  FastStaSymbolId clock_port = 0U;
  FastStaSymbolId data_port = 0U;
  FastStaTimingCheckKind kind = FastStaTimingCheckKind::kSetup;
  FastStaTransition clock_transition = FastStaTransition::kRise;
  bool clock_gating = false;
  bool asynchronous = false;
  double requirement_override_ns = std::numeric_limits<double>::quiet_NaN();
};

static_assert(sizeof(FastStaTimingArc) <= 24U);
static_assert(sizeof(FastStaTimingLaunch) <= 24U);
static_assert(sizeof(FastStaTimingCheck) <= 32U);

struct FastStaLogicEdge
{
  FastStaPointIndex to_node_id = kInvalidFastStaPointIndex;
  FastStaPointIndex model_index = 0U;
  // Cell arcs have no load slot. All stored net slots are checked indexes.
  FastStaPointIndex load_index = kInvalidFastStaPointIndex;

  [[nodiscard]] auto isNet() const -> bool { return load_index != kInvalidFastStaPointIndex; }
};

static_assert(sizeof(FastStaLogicEdge) == 3U * sizeof(FastStaPointIndex));

template <typename Edge>
struct FastStaLogicAdjacency
{
  std::vector<std::size_t> offsets;
  std::vector<Edge> edges;

  [[nodiscard]] auto size() const -> std::size_t { return offsets.empty() ? 0U : offsets.size() - 1U; }
  [[nodiscard]] auto at(std::size_t node) const -> std::span<const Edge>
  {
    const auto begin = offsets.at(node);
    return std::span{edges}.subspan(begin, offsets.at(node + 1U) - begin);
  }
};

struct FastStaLogicTraversal
{
  FastStaLogicAdjacency<std::pair<FastStaPointIndex, FastStaLogicEdge>> incoming;
  std::vector<std::vector<FastStaPointIndex>> nodes_by_level;
};

struct FastStaLogicPreparation
{
  // Exact domain inputs for the immutable ordering/traversal, not timing values.
  std::vector<FastStaNodeDomain> node_domains;
  FastStaLogicAdjacency<FastStaLogicEdge> outgoing;
  FastStaLogicTraversal traversal;
  std::string diagnostic;
  // Number of back edges disabled to make the logic graph orderable. Non-zero
  // means the netlist contains a combinational loop; propagation continues on
  // the acyclic remainder. Reported by the layer that owns the logger.
  std::size_t disabled_loop_edge_count = 0U;
};

struct FastStaClockCellArc
{
  FastStaNodeId input_node_id = kInvalidFastStaNodeId;
  std::string from_port = "";
  std::string to_port = "";
  bool edge_triggered = false;
  FastStaTransition trigger_transition = FastStaTransition::kRise;
};

struct FastStaClockScopeCellEdge
{
  FastStaNodeId from_node_id = kInvalidFastStaNodeId;
  FastStaNodeId to_node_id = kInvalidFastStaNodeId;
  std::string cell_master = "";
  bool negative_unate = false;
};

struct FastStaClockScope
{
  std::string clock_name = "";
  std::string clock_net_name = "";
  double clock_period_ns = 0.0;
  FastStaNodeId source_node_id = kInvalidFastStaNodeId;
  std::vector<FastStaNodeId> owned_clock_node_ids;
  std::vector<FastStaNodeId> owned_clock_sink_node_ids;
  std::vector<FastStaNodeId> indexed_clock_node_ids;
  std::vector<FastStaNetId> indexed_clock_net_ids;
  std::vector<FastStaClockScopeCellEdge> indexed_cell_edges;
  std::vector<FastStaNetId> electrical_net_ids;
  std::vector<FastStaNetId> electrical_external_pad_boundary_net_ids;
  std::vector<FastStaNetId> electrical_declaration_only_net_ids;
  std::vector<FastStaNodeId> electrical_candidate_node_ids;
  bool query_index_valid = false;
  bool has_owner = true;
  std::optional<FastStaSkewSummary> skew;
  std::optional<FastStaPowerSummary> power;
  bool has_resident_owned_nodes = false;
  bool has_reconvergent_clock_cells = false;
};

struct FastStaClockOverlayMembership
{
  std::vector<bool> nodes;
  std::vector<bool> nets;
};

struct FastStaClockWirePhysicalEnvironment;
class FastStaDriverResponseMemo;
class FastStaLivePins;

struct LogicTimingBuffers
{
  std::vector<FastStaTimingEdges> early;
  std::vector<FastStaTimingEdges> late;

  [[nodiscard]] auto find(FastStaNodeId id, bool is_early) const -> const FastStaTimingEdges*
  {
    const auto& states = is_early ? early : late;
    return id < states.size() ? &states[id] : nullptr;
  }

  auto resize(std::size_t count) -> void
  {
    early.resize(count);
    late.resize(count);
  }
};

namespace fast_sta {
struct LogicAnalysis;
}

struct FastStaContext;

struct FastStaStoredCheck
{
  double slack_ns;
  double arrival_ns;
  double required_ns;
  double requirement_ns;
  double adverse_clock_skew_ns;
  FastStaPointIndex launch_node_id;
  FastStaPointIndex capture_node_id;
  FastStaPointIndex launch_clock_node_id;
  FastStaPointIndex capture_clock_node_id;
  std::uint32_t clocks;
  FastStaTimingCheckKind check : 1;
  FastStaTransition data_transition : 1;
  FastStaTransition launch_clock_transition : 1;
  FastStaTransition capture_clock_transition : 1;
  FastStaTransition reference_transition : 1;
  bool clock_gating : 1;
  bool asynchronous : 1;
  static constexpr bool output_delay = false;

  auto launchClock(const FastStaContext& context) const -> const std::string&;
  auto captureClock(const FastStaContext& context) const -> const std::string&;
  auto identity(const FastStaContext& context) const -> std::string;
  auto materialize(const FastStaContext& context) const -> FastStaTimingRelationFact;
};
static_assert(sizeof(FastStaStoredCheck) <= 64U);

struct FastStaRouteTerminal
{
  std::string name;
  std::string master;
  FastStaPoint location;
  std::optional<CellOrientation> orientation;
  FastStaNodeKind kind;
};

struct FastStaLogicGraph
{
  std::vector<FastStaTimingArc> arcs;
  std::vector<FastStaTimingLaunch> launches;
  std::vector<FastStaTimingCheck> checks;
  std::vector<FastStaNodeId> signal_net_loads;
};

struct FastStaClockTerminalTiming
{
  struct State
  {
    double arrival_ns = 0.0;
    double slew_ns = 0.0;
    std::uint8_t matrix_slot = 0U;
  };
  std::array<State, 4U> states;
  std::uint8_t count = 0U;
};

struct FastStaNodeLogicTags
{
  FastStaLogicTags early;
  FastStaLogicTags late;
};

struct FastStaContext
{
  [[nodiscard]] auto logicGraph() const -> const FastStaLogicGraph&
  {
    static const FastStaLogicGraph empty;
    return _logic_graph ? *_logic_graph : empty;
  }

  auto editLogicGraph() -> FastStaLogicGraph&
  {
    if (!_logic_graph) {
      _logic_graph = std::make_shared<FastStaLogicGraph>();
    } else if (!_logic_graph.unique()) {
      _logic_graph = std::make_shared<FastStaLogicGraph>(*_logic_graph);
    }
    return *_logic_graph;
  }

  struct TimingClockNames
  {
    std::unordered_map<std::string, std::size_t> ids;
    std::vector<const std::string*> names{nullptr};
  };
  // Only retained clock-only proposals use this compact terminal snapshot.
  std::vector<FastStaPointIndex> retained_clock_terminal_slots;
  std::vector<FastStaClockTerminalTiming> retained_clock_terminals;
  std::shared_ptr<TimingClockNames> timing_clock_names;

  [[nodiscard]] auto timingClockIndex(const std::string& name) const -> std::uint16_t { return name.empty() ? 0U : timing_clock_names->ids.at(name); }

  [[nodiscard]] auto indexedTimingClock(std::uint16_t id) const -> const std::string&
  {
    static const std::string empty;
    return id == 0U ? empty : *timing_clock_names->names.at(id);
  }

  auto timingClockName(const std::string& name) -> const std::string*
  {
    if (name.empty()) {
      return nullptr;
    }
    if (!timing_clock_names) {
      timing_clock_names = std::make_shared<TimingClockNames>();
    }
    auto& index = *timing_clock_names;
    if (const auto found = index.ids.find(name); found != index.ids.end()) {
      return &found->first;
    }
    const auto [entry, inserted] = index.ids.try_emplace(name, index.names.size());
    index.names.push_back(&entry->first);
    return &entry->first;
  }

  using PinModelKey = std::tuple<FastStaSymbolId, FastStaSymbolId, FastStaSymbolId, FastStaSymbolId, FastStaPinCaps, double, double>;
  std::shared_ptr<FastStaSymbols> symbols;
  std::shared_ptr<std::map<PinModelKey, FastStaPinModel>> pin_models;

  auto pinModel(const std::string& master, const std::string& port, const std::string& function, const std::string& three_state, const FastStaPinCaps& caps,
                double input_cap_pf, double max_slew_ns) -> const FastStaPinModel*
  {
    if (!pin_models) {
      pin_models = std::make_shared<std::map<PinModelKey, FastStaPinModel>>();
    }
    const PinModelKey key{intern(master), intern(port), intern(function), intern(three_state), caps, input_cap_pf, max_slew_ns};
    const auto& [m, p, f, t, profile, cap, slew] = key;
    return &pin_models->try_emplace(key, FastStaPinModel{&symbol(m), &symbol(p), &symbol(f), &symbol(t), profile, cap, slew}).first->second;
  }

  auto intern(const std::string& name) -> FastStaSymbolId
  {
    if (name.empty()) {
      return 0U;
    }
    if (!symbols) {
      symbols = std::make_shared<FastStaSymbols>();
    }
    return symbols->intern(name);
  }

  [[nodiscard]] auto symbol(FastStaSymbolId id) const -> const std::string&
  {
    static const FastStaSymbols empty;
    return (symbols ? *symbols : empty).get(id);
  }

  Wrapper* wrapper = nullptr;
  std::shared_ptr<FastStaDriverResponseMemo> driver_response_memo;
  std::shared_ptr<const ClockWireTechnology> clock_wire_technology;
  std::shared_ptr<const ClockWireOccupancyMap> clock_wire_occupancy;
  std::shared_ptr<const FastStaClockWirePhysicalEnvironment> clock_wire_physical_environment;
  std::unordered_map<std::string, std::vector<ClockWirePinMetal>> clock_pin_access_by_key;
  // Temporary read-only view during expansion of independent clock nets.
  std::span<const std::vector<ClockWirePinMetal>* const> clock_pin_access_batch{};

  std::string clock_name = "";
  std::string clock_net_name = "";
  double clock_period_ns = 0.0;
  double root_input_slew_ns = 0.0;
  std::size_t worker_count = 4U;
  int32_t dbu_per_um = 0;
  int routing_layer = 0;
  std::vector<unsigned> clock_layers;
  std::optional<double> wire_width_um = std::nullopt;
  // Design-wide SDC capacitance limit, empty when no SDC rule governs the nets. It
  // survives incremental resizing because a new master may only tighten it.
  std::optional<double> sdc_max_cap_pf = std::nullopt;
  std::optional<double> sdc_max_transition_ns = std::nullopt;
  std::optional<double> configured_max_cap_pf = std::nullopt;
  double configured_buffer_slew_ns = 0.0;
  double configured_sink_slew_ns = 0.0;
  std::optional<std::map<std::string, double>> clock_slew_targets_ns;
  std::shared_ptr<const ScopedElectricalLimits> electrical_limits;
  FastStaNodeId source_node_id = kInvalidFastStaNodeId;
  // Complete logic waveforms are published separately from physical nodes.
  LogicTimingBuffers logic_timing;

  std::shared_ptr<const fast_sta::LogicAnalysis> compact_logic_timing;

  [[nodiscard]] auto nodeTiming(FastStaNodeId id, bool early) const -> FastStaTimingEdges;
  [[nodiscard]] auto logicTimingSources(FastStaNodeId id, bool early, std::size_t edge, FastStaTimingPoint& scratch) const
      -> std::span<const FastStaTimingPoint>;
  void expandLogicTiming();

  [[nodiscard]] auto logicTags(FastStaNodeId id, bool early) const -> const FastStaLogicTags&
  {
    static const FastStaLogicTags empty;
    const auto found = logic_tags_by_node.find(id);
    if (found == logic_tags_by_node.end()) {
      return empty;
    }
    return early ? found->second.early : found->second.late;
  }

  auto takeLogicTags(FastStaNodeId id, bool early) -> FastStaLogicTags
  {
    const auto found = logic_tags_by_node.find(id);
    if (found == logic_tags_by_node.end()) {
      return {};
    }
    auto& tags = early ? found->second.early : found->second.late;
    FastStaLogicTags result = std::move(tags);
    if (!found->second.early.hasValue() && !found->second.late.hasValue()) {
      logic_tags_by_node.erase(found);
    }
    return result;
  }

  auto setLogicTags(FastStaNodeId id, bool early, FastStaLogicTags tags) -> void
  {
    const auto found = logic_tags_by_node.find(id);
    if (!tags.hasValue()) {
      if (found != logic_tags_by_node.end()) {
        auto& destination = early ? found->second.early : found->second.late;
        destination = {};
        if (!found->second.early.hasValue() && !found->second.late.hasValue()) {
          logic_tags_by_node.erase(found);
        }
      }
      return;
    }
    auto& destination = early ? logic_tags_by_node[id].early : logic_tags_by_node[id].late;
    destination = std::move(tags);
  }

  auto swapLogicTags(FastStaNodeId id, bool early, FastStaLogicTags& tags) -> void
  {
    auto found = logic_tags_by_node.find(id);
    if (found == logic_tags_by_node.end() && !tags.hasValue()) {
      return;
    }
    auto& entry = logic_tags_by_node[id];
    auto& destination = early ? entry.early : entry.late;
    std::swap(destination, tags);
    if (!entry.early.hasValue() && !entry.late.hasValue()) {
      logic_tags_by_node.erase(id);
    }
  }

  std::vector<FastStaNode> nodes;
  std::unordered_map<FastStaNodeId, FastStaNodeLogicTags> logic_tags_by_node;
  // A route-only snapshot can preserve resident terminal IDs without keeping
  // a dense copy of all signal pins.
  std::unordered_map<FastStaNodeId, FastStaRouteTerminal> route_source_nodes;
  std::vector<FastStaNet> nets;
  std::vector<std::shared_ptr<const void>> signal_rc_storage;
  [[nodiscard]] auto netLoads(const FastStaNet& net) const -> std::span<const FastStaNodeId> { return net.loads(logicGraph().signal_net_loads); }

  std::unordered_map<std::string, FastStaNodeId> node_id_by_name;
  std::shared_ptr<FastStaLivePins> live_pins;
  [[nodiscard]] auto findNodeId(const std::string& name) const -> FastStaNodeId;
  std::unordered_map<std::string, FastStaNodeId> buffer_input_node_id_by_inst;
  std::unordered_map<std::string, FastStaNodeId> buffer_output_node_id_by_inst;
  std::unordered_map<FastStaNodeId, std::vector<FastStaClockCellArc>> clock_cell_inputs_by_output;
  std::unordered_map<FastStaNodeId, FastStaNodeId> clock_cell_output_by_input;
  std::unordered_map<std::string, FastStaNetId> net_id_by_name;
  [[nodiscard]] auto findNetId(const std::string& name) const -> FastStaNetId;
  std::unordered_map<std::string, FastStaLibertyCell> liberty_cell_by_master;
  // Receiving-only models have no propagation arcs or power authority.
  std::unordered_map<std::string, FastStaLibertyCell> clock_receiver_liberty_by_master;
  FastStaSkewSummary skew{};
  FastStaPowerSummary power{};
  bool timing_valid = false;
  bool logic_tags_valid = false;
  bool power_valid = false;
  // Clock-only candidate propagation is usable for skew/electrical screening;
  // a complete timing publication still requires FastStaTiming::update.
  bool clock_timing_valid = false;
  std::vector<FastStaTimingRelationFact> timing_relations;
  std::vector<FastStaStoredCheck> stored_checks;

  // Deferred synthesis publication keeps the exact numeric facts and resolves
  // display names only when a caller requests a full relation.
  auto materializeTimingRelations() const -> std::vector<FastStaTimingRelationFact>
  {
    if (stored_checks.empty()) {
      return timing_relations;
    }
    std::vector<FastStaTimingRelationFact> result;
    result.reserve(stored_checks.size());
    for (const auto& check : stored_checks) {
      result.push_back(check.materialize(*this));
    }
    return result;
  }
  FastStaTimingSeedSet timing_relation_seeds{};
  FastStaTimingSummary timing_summary{};
  SdcClockData constraints{};
  // Preserve declarations before generated-clock inference and resolution.
  SdcClockData input_constraints{};
  std::unordered_map<std::string, bool> case_values;
  std::vector<FastStaNodeId> clock_source_node_ids;
  using InitialNodeState = std::pair<FastStaNodeKind, FastStaNodeDomain>;
  std::unordered_map<FastStaNodeId, InitialNodeState> initial_clock_nodes;
  std::unordered_map<FastStaNetId, FastStaNetDomain> initial_clock_nets;
  bool clock_domain_initialized = false;
  // Scoped to constraint preparation of an in-place topology transaction.
  const std::function<void(FastStaNodeId)>* prepare_node_undo = nullptr;

  auto editPreparedNode(FastStaNodeId id) -> FastStaNode&
  {
    if (prepare_node_undo) {
      (*prepare_node_undo)(id);
    }
    return nodes.at(id);
  }

  [[nodiscard]] auto initialNodeState(FastStaNodeId id) const -> InitialNodeState
  {
    if (const auto found = initial_clock_nodes.find(id); found != initial_clock_nodes.end()) {
      return found->second;
    }
    return {nodes[id].kind, nodes[id].domain};
  }

  auto editClockDomainNode(FastStaNodeId id) -> FastStaNode&
  {
    auto& node = editPreparedNode(id);
    initial_clock_nodes.try_emplace(id, InitialNodeState{static_cast<FastStaNodeKind>(node.kind), static_cast<FastStaNodeDomain>(node.domain)});
    return node;
  }

  std::unordered_map<std::string, FastStaNodeId> initial_buffer_inputs;
  std::unordered_map<std::string, FastStaNodeId> initial_buffer_outputs;
  std::uint64_t liberty_revision = 0U;
  std::unordered_map<FastStaNodeId, std::array<std::array<double, 2U>, 2U>> unconstrained_io_caps;
  std::vector<FastStaNodeId> owned_clock_node_ids;
  std::vector<FastStaNodeId> owned_clock_sink_node_ids;
  bool owner_clock_scope_available = false;
  bool has_resident_owned_clock_nodes = false;
  bool has_reconvergent_clock_cells = false;
  std::shared_ptr<const FastStaClockOverlayMembership> clock_overlay_membership;
  std::vector<FastStaClockScope> clock_scopes;
  std::optional<std::size_t> active_clock_scope_index = std::nullopt;
  bool propagate_all_clocks = false;
  // Original input objects retain their IDs; CTS-only objects occupy the suffix.
  std::size_t input_node_count = 0U;
  std::size_t input_net_count = 0U;
  std::vector<FastStaNodeId> clock_overlay_node_ids;
  std::vector<FastStaNetId> clock_overlay_net_ids;
  std::vector<FastStaClockRouteGeometry> clock_routes;
  bool clock_routes_complete = true;
  std::shared_ptr<const FastStaLogicPreparation> logic_preparation;

 private:
  std::shared_ptr<FastStaLogicGraph> _logic_graph;
};

}  // namespace icts
