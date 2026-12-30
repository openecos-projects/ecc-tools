// SPDX-License-Identifier: MulanPSL-2.0

#pragma once

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <unordered_set>
#include <vector>

#include "CtsEccdbAdapter.hh"
#include "Wrapper.hh"
#include "design/Clock.hh"
#include "design/Design.hh"
#include "design/DesignStore.h"
#include "design/InstEditAuthority.hh"
#include "library/LibraryStore.h"

namespace eccdb::adapter::icts::detail {

inline auto facing(::icts::CellOrientation value) -> DesignOrientation
{
  using Facing = ::icts::CellOrientation;
  switch (value) {
    case Facing::kN:
      return DesignOrientation::kN;
    case Facing::kS:
      return DesignOrientation::kS;
    case Facing::kE:
      return DesignOrientation::kE;
    case Facing::kW:
      return DesignOrientation::kW;
    case Facing::kFN:
      return DesignOrientation::kFN;
    case Facing::kFS:
      return DesignOrientation::kFS;
    case Facing::kFE:
      return DesignOrientation::kFE;
    case Facing::kFW:
      return DesignOrientation::kFW;
  }
  throw std::invalid_argument("invalid_cts_orientation");
}

inline auto point(const ::icts::Point<int>& xy) -> Point
{
  return {xy.get_x(), xy.get_y()};
}

// The receipt authorizes a particular transition, never arbitrary edits to an
// existing netlist cell. Re-read physical state under the caller's write guard.
class WritebackEdits
{
 public:
  WritebackEdits(::icts::Design& design, ::icts::Wrapper* wrapper, const DesignNetlistStorage& nets, const LibraryStore& library,
                 const CtsEccdbAdapter& source)
      : _design(design), _wrapper(wrapper), _nets(nets), _library(library), _edits(design.preexisting_clock_edits())
  {
    // Read every fence once under the same lock as the placement edits.
    if (!_edits.inst_edits.empty())
      _fences = source.queryFenceRegions();
  }

  auto claimBypass(std::unordered_set<uint64_t>& claimed_instance_terms, std::unordered_set<uint64_t>& claimed_block_terms) const
      -> std::optional<std::string>
  {
    for (const auto& [name, pins] : _design.inputNetBypass()) {
      const auto id = _nets.findRegularNet(name);
      if (!id || !_design.isInputNet(name) || !_design.findNet(name) || !std::ranges::all_of(pins, [&](auto pin) {
            if (id.packed() != pin.net || static_cast<uint64_t>(static_cast<DesignEntity>(pin.term)) != pin.term)
              return false;
            const auto entity = static_cast<DesignEntity>(pin.term);
            if (pin.is_instance) {
              const DesignInstanceTermId term{entity};
              return _nets.contains(term) && _nets.instanceTerm(term).net == id && claimed_instance_terms.insert(term.packed()).second;
            }
            const DesignBlockTermId term{entity};
            return _nets.contains(term) && _nets.blockTerm(term).net == id && claimed_block_terms.insert(term.packed()).second;
          })) {
        return name;
      }
    }
    return std::nullopt;
  }

  void appendBypass(const std::string& name, std::vector<DesignInstanceTermId>& instance_terms,
                    std::vector<DesignBlockTermId>& block_terms) const
  {
    if (auto it = _design.inputNetBypass().find(name); it != _design.inputNetBypass().end()) {
      for (auto pin : it->second) {
        const auto entity = static_cast<DesignEntity>(pin.term);
        if (pin.is_instance)
          instance_terms.emplace_back(entity);
        else
          block_terms.emplace_back(entity);
      }
    }
  }

  auto canonical(const ::icts::Inst& inst) const -> bool
  {
    const auto& pins = inst.get_pins();
    const auto orientation = inst.get_orientation();
    if (!_wrapper || !orientation || pins.size() != 2 || !pins[0] || !pins[1])
      return false;
    const auto in = std::ranges::find(pins, ::icts::PinType::kIn, &::icts::Pin::get_type);
    const auto out = std::ranges::find(pins, ::icts::PinType::kOut, &::icts::Pin::get_type);
    if (in == pins.end() || out == pins.end())
      return false;
    const auto cell = _wrapper->queryClockBufferGeometry(inst.get_cell_master(), (*in)->get_name(), (*out)->get_name());
    if (!cell)
      return false;
    const auto geometry = ::icts::OrientClockCellGeometry(*cell, *orientation);
    return geometry && matches(inst, **in, geometry->input_offset_dbu) && matches(inst, **out, geometry->output_offset_dbu);
  }

  auto validate() const -> bool
  {
    for (const auto& name : _edits.rewired_preexisting_net_names) {
      if (!_design.isInputNet(name) || !_design.findNet(name) || !_nets.findRegularNet(name) || !_wrapper
          || _wrapper->isPreexistingRoutedNet(name))
        return false;
    }
    if (_edits.inst_edits.empty() && _edits.gate_resizes.empty())
      return true;
    if (!_wrapper || !_design.edit_constraints_resolved())
      return false;

    std::set<std::string> certified;
    for (const auto& [name, edit] : _edits.inst_edits) {
      if (name != edit.inst_name || !matchesOriginal(edit))
        return false;
      if (edit.slot_width_dbu != 0) {
        if (edit.slot_width_dbu < 0 || _design.findInst(name) || !neighbor(name, certified)
            || std::abs(int64_t{edit.new_location.get_x()} - edit.original_location.get_x()) > edit.slot_width_dbu)
          return false;
      }
    }
    for (const auto& receipt : _edits.gate_resizes) {
      if (!gateChain(receipt))
        return false;
      for (const auto& move : receipt.buffer_moves)
        if (!bufferMove(move))
          return false;
      for (const auto& name : receipt.moved_neighbors)
        if (!neighbor(name, certified))
          return false;
      for (const auto& name : receipt.resized_instances)
        if (!resize(name, name == receipt.gate, certified))
          return false;
    }
    for (const auto& [name, edit] : _edits.inst_edits) {
      if (certified.contains(name))
        continue;
      const auto* inst = _design.findInst(name);
      if (!inst || !inst->is_mux() || edit.placement_only || !edit.resize_input.empty() || !edit.resize_output.empty()
          || !edit.resize_pin_bindings.empty() || !edit.new_orientation || !mux(*inst, edit))
        return false;
    }
    return true;
  }

  auto verifyBindings() const -> bool
  {
    for (const auto& [name, edit] : _edits.inst_edits) {
      if (edit.resize_pin_bindings.empty())
        continue;
      const auto id = _nets.findInstance(name);
      if (!id || _nets.instanceTerms(id).size() != edit.resize_pin_bindings.size()
          || _nets.instance(id).master != _library.cellMasterStorage().findCellMaster(edit.new_master))
        return false;
      for (const auto& [port, old] : edit.resize_pin_bindings) {
        const auto term = _nets.findInstanceTerm(id, port);
        if (!term)
          return false;
        const auto& now = _nets.instanceTerm(term);
        const auto* pin = _design.findPin(name + "/" + port);
        const auto& expected = (pin && pin->get_net()) ? pin->get_net()->get_name() : old.net;
        if (!binding(term, now.net, expected) || !binding(term, _nets.specialNetForInstanceTerm(term), old.special_net))
          return false;
      }
    }
    return true;
  }

 private:
  static auto matches(const ::icts::Inst& inst, const ::icts::Pin& pin, const ::icts::Point<int>& offset) -> bool
  {
    return int64_t{inst.get_location().get_x()} + offset.get_x() == pin.get_location().get_x()
           && int64_t{inst.get_location().get_y()} + offset.get_y() == pin.get_location().get_y();
  }

  auto binding(DesignInstanceTermId pin, DesignNetId net, const std::string& expected) const -> bool
  {
    if (!net)
      return expected.empty();
    // A resolved DEF wildcard supply intentionally has no explicit member.
    if (_nets.isSpecialNet(net) && !_nets.instanceTerm(pin).special_net)
      return _nets.net(net).name == expected;
    const auto members = _nets.instanceTerms(net);
    return _nets.net(net).name == expected && std::ranges::find(members, pin) != members.end();
  }

  auto matchesOriginal(const ::icts::PreexistingInstEdit& edit) const -> bool
  {
    const auto& name = edit.inst_name;
    const auto id = _nets.findInstance(name);
    if (!id || _design.dont_touch_insts().contains(name) || _design.size_only_insts().contains(name))
      return false;
    const auto& current = _nets.instance(id);
    if (current.placement_status != DesignPlacementStatus::kPlaced || current.origin != point(edit.original_location)
        || current.master != _library.cellMasterStorage().findCellMaster(edit.original_master)
        || (edit.original_orientation && current.orientation != facing(*edit.original_orientation)))
      return false;
    if (!edit.placement_only) {
      auto* inst = _design.findInst(name);
      if (!_design.isInputInst(name) || !inst || inst->get_cell_master() != edit.new_master || inst->get_location() != edit.new_location
          || inst->get_orientation() != edit.new_orientation || inst->is_size_only() || inst->is_dont_touch() || !placement(*inst))
        return false;
    }
    return true;
  }

  auto placement(const ::icts::Inst& inst) const -> bool
  {
    const auto master = _wrapper->queryCellMasterGeometry(inst.get_cell_master());
    if (!master || !inst.get_orientation())
      return false;
    const auto oriented = master->oriented(*inst.get_orientation());
    if (!oriented || !std::ranges::all_of(inst.get_pins(), [&](const auto* pin) {
          if (!pin)
            return false;
          const auto it = oriented->signal_pin_offsets.find(pin->get_name());
          return it != oriented->signal_pin_offsets.end() && matches(inst, *pin, it->second);
        }))
      return false;
    return insideFence(inst.get_name(), point(inst.get_location()), oriented->footprint.width_dbu, oriented->footprint.height_dbu);
  }

  auto insideFence(const std::string& name, Point origin, int64_t width, int64_t height) const -> bool
  {
    if (!_fences)
      return false;
    if (_fences->empty())
      return true;
    const auto x = origin.x + width, y = origin.y + height;
    if (width <= 0 || height <= 0 || x > std::numeric_limits<int>::max() || y > std::numeric_limits<int>::max())
      return false;
    const ::icts::Rect<int> bounds{origin.x, origin.y, static_cast<int>(x), static_cast<int>(y)};
    bool member = false;
    for (const auto& fence : *_fences) {
      if (std::ranges::binary_search(fence.inst_names, name)) {
        if (member || !::icts::RectContainedInRectUnion(bounds, fence.rects))
          return false;
        member = true;
      } else if (std::ranges::any_of(fence.rects, [&](const auto& region) {
                   // Edge abutment is legal; only a positive-area overlap occupies the fence.
                   return origin.x < region.get_max_x() && region.get_min_x() < x && origin.y < region.get_max_y()
                          && region.get_min_y() < y;
                 }))
        return false;
    }
    return true;
  }

  auto mux(const ::icts::Inst& inst, const ::icts::PreexistingInstEdit& edit) const -> bool
  {
    const bool moved = edit.new_location != edit.original_location || edit.new_orientation != edit.original_orientation;
    const bool resized = edit.new_master != edit.original_master;
    if ((!moved && !resized) || (moved && !::icts::JudgeInstEdit(inst, ::icts::InstEditAction::kMove, {}).allowed)
        || (resized && !::icts::JudgeInstEdit(inst, ::icts::InstEditAction::kResize, {}).allowed))
      return false;
    return std::ranges::any_of(_design.get_clocks(), [&](const auto* clock) {
      const auto* arc = clock ? clock->findPropagationArc(&inst) : nullptr;
      return arc && arc->origin == ::icts::ClockPropagationOrigin::kTracedInput && arc->kind == ::icts::ClockPropagationKind::kClockMux;
    });
  }

  auto matchesPins(const ::icts::PreexistingInstEdit& edit) const -> bool
  {
    auto live = edit;
    if (!_wrapper->captureClockResizePinBindings(live) || live.resize_pin_bindings.empty()
        || live.resize_pin_bindings != edit.resize_pin_bindings)
      return false;
    for (const auto& [port, pins] : live.resize_pin_bindings) {
      if (_design.dont_touch_nets().contains(pins.net) || _design.dont_touch_nets().contains(pins.special_net))
        return false;
    }
    return true;
  }

  auto neighbor(const std::string& name, std::set<std::string>& certified) const -> bool
  {
    const auto found = _edits.inst_edits.find(name);
    if (found == _edits.inst_edits.end() || !certified.insert(name).second)
      return false;
    const auto& edit = found->second;
    const auto id = _nets.findInstance(name);
    if (!id || _design.findInst(name))
      return false;
    const auto& instance = _nets.instance(id);
    const auto& master = _library.cellMasterStorage().cellMaster(instance.master);
    const auto type = master.type;
    const bool turned = isQuarterTurnOrientation(instance.orientation);
    if (!insideFence(name, point(edit.new_location), turned ? master.height : master.width, turned ? master.width : master.height))
      return false;
    return type >= LibraryCellMasterType::kCore && type <= LibraryCellMasterType::kEndcapBottomRight && edit.placement_only
           && edit.resize_input.empty() && edit.resize_output.empty() && edit.original_master == edit.new_master
           && edit.original_orientation && edit.original_orientation == edit.new_orientation && edit.original_location != edit.new_location
           && edit.original_location.get_y() == edit.new_location.get_y() && matchesPins(edit);
  }

  auto resize(const std::string& name, bool gate, std::set<std::string>& certified) const -> bool
  {
    const auto found = _edits.inst_edits.find(name);
    const auto* inst = _design.findInst(name);
    if (!inst || found == _edits.inst_edits.end() || !certified.insert(name).second)
      return false;
    const auto& edit = found->second;
    const auto action = gate ? ::icts::InstEditAction::kResizeClockGate : ::icts::InstEditAction::kResize;
    if (edit.placement_only || edit.resize_input.empty() || edit.resize_output.empty() || edit.original_master == edit.new_master
        || edit.original_orientation != edit.new_orientation || !::icts::JudgeInstEdit(*inst, action, {}).allowed || !matchesPins(edit))
      return false;
    const auto compatible = _wrapper->queryClockResizeMasters(edit.original_master, edit.resize_input, edit.resize_output);
    return std::ranges::find(compatible, edit.new_master) != compatible.end();
  }

  auto gateChain(const ::icts::ClockGateResizeReceipt& receipt) const -> bool
  {
    using Kind = ::icts::ClockPropagationKind;
    using Origin = ::icts::ClockPropagationOrigin;
    const auto* inst = _design.findInst(receipt.gate);
    const auto id = _nets.findInstance(receipt.gate);
    if (!inst || !id || receipt.resized_instances.empty())
      return false;
    const auto& master = _library.cellMasterStorage().cellMaster(_nets.instance(id).master);
    for (const auto* clock : _design.get_clocks()) {
      auto* arc = clock ? clock->findPropagationArc(inst) : nullptr;
      if (!arc || !arc->input_pin || !arc->output_pin || arc->origin != Origin::kTracedInput)
        continue;
      if (arc->kind != Kind::kClockGate
          && !(arc->kind == Kind::kClockMux && !arc->mode_selected_mux
               && _wrapper->queryCombinationalClockGate(master.name, arc->input_pin->get_name(), arc->output_pin->get_name())))
        continue;
      std::map<std::string, const ::icts::ClockPropagationArc*> chain{{receipt.gate, arc}};
      while (const auto* net = arc->input_pin->get_net()) {
        const auto* driver = net->get_driver();
        arc = clock->findPropagationArc(driver);
        if (!arc || driver != arc->output_pin || !arc->inst || !arc->input_pin || arc->origin != Origin::kTracedInput
            || (arc->kind != Kind::kBuffer && arc->kind != Kind::kInverter) || !chain.emplace(arc->inst->get_name(), arc).second)
          break;
      }
      if (std::ranges::all_of(receipt.resized_instances, [&](const auto& name) {
            auto found = chain.find(name);
            auto edit = _edits.inst_edits.find(name);
            return found != chain.end() && edit != _edits.inst_edits.end()
                   && found->second->input_pin->get_name() == edit->second.resize_input
                   && found->second->output_pin->get_name() == edit->second.resize_output;
          }))
        return true;
    }
    return false;
  }

  auto bufferMove(const ::icts::ClockGateBufferMove& move) const -> bool
  {
    const auto* inst = _design.findInst(move.inst_name);
    if (!inst || _nets.findInstance(move.inst_name) || inst->get_cell_master() != move.master || inst->get_location() != move.new_origin
        || inst->get_orientation() != move.orientation || move.original_origin == move.new_origin || inst->is_size_only()
        || !::icts::JudgeInstEdit(*inst, ::icts::InstEditAction::kMove, {}).allowed || move.pin_nets.size() != inst->get_pins().size())
      return false;
    for (const auto& [port, net] : move.pin_nets) {
      const auto* pin = _design.findPin(move.inst_name + "/" + port);
      if (!pin || !pin->get_net() || pin->get_net()->get_name() != net || _design.dont_touch_nets().contains(net)
          || (_nets.findRegularNet(net) && _wrapper->isPreexistingRoutedNet(net)))
        return false;
    }
    return std::ranges::any_of(_design.get_clocks(), [&](const auto* clock) {
      const auto* arc = clock ? clock->findPropagationArc(inst) : nullptr;
      return arc && arc->kind == ::icts::ClockPropagationKind::kBuffer && arc->origin == ::icts::ClockPropagationOrigin::kSynthesized;
    });
  }
  ::icts::Design& _design;
  ::icts::Wrapper* _wrapper;
  const DesignNetlistStorage& _nets;
  const LibraryStore& _library;
  const ::icts::PreexistingClockEdits& _edits;
  std::optional<std::vector<::icts::PlacementFenceRegion>> _fences;
};
}  // namespace eccdb::adapter::icts::detail
