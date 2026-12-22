// SPDX-License-Identifier: MulanPSL-2.0
#include "Wrapper.hh"

#include <algorithm>
#include <cmath>

#include "CtsDesignSource.hh"
#include "design/Design.hh"
#include "design/Pin.hh"
#include "liberty/Lib.hh"

namespace icts {

auto Wrapper::captureClockResizePinBindings(PreexistingInstEdit& edit) const -> bool
{
  const auto data = _source ? _source->clockInstanceConnections(edit.inst_name) : std::nullopt;
  if (!data || !data->placed || data->master != edit.original_master || data->origin != edit.original_location
      || queryInstOrientation(edit.inst_name) != edit.original_orientation) {
    return false;
  }
  const auto original = _source->clockMaster(data->master);
  const auto replacement = _source->clockMaster(edit.new_master);
  if (!original || !replacement || data->pins.empty()) {
    return false;
  }
  std::map<std::string, PreexistingPinBinding> bindings;
  for (const auto& pin : data->pins) {
    const auto term = original->pins.find(pin.name);
    if (term == original->pins.end() || pin.routed || pin.non_pg_special || (term->second.signal && pin.net.empty())) {
      return false;
    }
    if (pin.special_routed) {
      const auto candidate = replacement->pins.find(pin.name);
      if (candidate == replacement->pins.end() || replacement->width != original->width || !candidate->second.shapes
          || term->second.shapes != candidate->second.shapes) {
        return false;
      }
    }
    if (!bindings.emplace(pin.name, PreexistingPinBinding{.net = pin.net, .special_net = pin.special_net}).second) {
      return false;
    }
  }
  edit.resize_pin_bindings = std::move(bindings);
  return true;
}

auto Wrapper::countClockNetDrivers(const std::string& name) const -> std::size_t
{
  return _source ? _source->countClockNetDrivers(name) : 0U;
}

auto Wrapper::hasOnlyClockDesignNetPins(const Design& design, const std::string& name) const -> bool
{
  const auto* model_net = design.findNet(name);
  const auto pins = _source ? _source->clockNetPinNames(name) : std::nullopt;
  return pins && model_net && std::ranges::all_of(*pins, [&](const std::string& pin_name) {
    const auto* pin = design.findPin(pin_name);
    return design.preexisting_clock_edits().absorbsPin(pin_name) || (pin && pin->get_net() == model_net);
  });
}

auto Wrapper::hasPreexistingNetRouting(const std::string& name) const -> bool
{
  return !_source || _source->hasPreexistingNetRouting(name);
}

auto Wrapper::hasSignalTrunk(const std::string& name) const -> bool
{
  return _source && _source->hasSignalTrunk(name);
}

auto Wrapper::isPreexistingRoutedNet(const std::string& name) const -> bool
{
  // Standalone FastSTA snapshots have no physical design. A bound source
  // still vetoes edits when its design is unavailable or routing is unsafe.
  return _source && _source->isPreexistingRoutedNet(name);
}

auto Wrapper::hasPreexistingClockEditName(const std::string& instance, const std::string& net) const -> bool
{
  return _source && _source->hasPreexistingClockEditName(instance, net);
}

auto Wrapper::hasPreexistingRoutedInstConnection(const std::string& inst_name) const -> bool
{
  if (inst_name.empty() || !_source || !_source->isDesignReady()) {
    return true;
  }
  const auto data = _source->clockInstanceConnections(inst_name);
  if (!data) {
    // A new buffer has no input routes. A preexisting instance whose pin
    // membership could not be verified must remain protected.
    return _source->hasPreexistingClockEditName(inst_name, {});
  }
  return std::ranges::any_of(data->pins, &ClockPinConnection::routed);
}

auto Wrapper::hasNonPgSpecialNetConnection(const std::string& inst_name) const -> bool
{
  if (inst_name.empty() || !_source || !_source->isDesignReady()) {
    return true;
  }
  const auto data = _source->clockInstanceConnections(inst_name);
  return !data || std::ranges::any_of(data->pins, &ClockPinConnection::non_pg_special);
}

auto Wrapper::queryInstInputDriverNet(const std::string& instance, const std::string& port) const -> std::optional<WrapperInputDriverNet>
{
  auto data = _source ? _source->clockInputConnections(instance, port) : std::nullopt;
  if (!data) {
    return std::nullopt;
  }
  auto& result = data->driver;
  if (auto* cell = findLibertyCell(result.driver_master); cell != nullptr) {
    auto* output = cell->get_cell_port_or_port_bus(result.driver_port.c_str());
    if (output == nullptr) {
      return std::nullopt;
    }
    for (const auto& candidate : cell->get_cell_ports()) {
      if (candidate && (candidate->isInput() != 0U || candidate->isInout() != 0U)
          && hasClockDelayArc(*cell, candidate->get_port_name(), result.driver_port)) {
        result.driver_input_ports.emplace_back(candidate->get_port_name());
      }
    }
    if (const auto cap = output->get_port_cap_limit(eccdb::AnalysisMode::kMax); cap && *cap > 0.0) {
      result.driver_cap_limit_pf = cap;
    }
    if (const auto slew = output->get_port_slew_limit(eccdb::AnalysisMode::kMax); slew && *slew > 0.0) {
      result.driver_slew_limit_ns = slew;
    } else if (cell->get_owner_lib() != nullptr) {
      result.driver_slew_limit_ns = cell->get_owner_lib()->get_default_max_transition();
    }
  }
  const auto dbu = queryDbUnit();
  const auto routing = queryConfiguredSignalRoutingAuthority();
  if (!dbu || *dbu <= 0 || !routing.horizontal || !routing.vertical) {
    return std::nullopt;
  }
  for (const auto& load : data->other_loads) {
    if (!load.master.empty()) {
      const auto cap = queryMasterPinCapacitance(load.master, load.port);
      if (!cap) {
        return std::nullopt;
      }
      result.other_load_cap_pf += *cap;
    }
    const auto dx = std::abs(static_cast<double>(load.location.get_x()) - result.driver_location.get_x());
    const auto dy = std::abs(static_cast<double>(load.location.get_y()) - result.driver_location.get_y());
    result.other_wire_cap_pf += (dx * routing.horizontal->capacitance_pf_per_um + dy * routing.vertical->capacitance_pf_per_um) / *dbu;
  }
  return std::move(result);
}

}  // namespace icts
