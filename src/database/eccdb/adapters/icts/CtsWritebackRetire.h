// SPDX-License-Identifier: MulanPSL-2.0

#pragma once

#include <algorithm>
#include <unordered_set>
#include <vector>

#include "CtsEccdbAdapter.hh"
#include "CtsWritebackEdits.h"
#include "context/DatabaseContext.h"

namespace eccdb::adapter::icts::detail {

// The input clock graph no longer contains contracted stages. Check the
// recorded physical identities, including the versions of the old nets,
// before accepting those stages as the only intentionally dropped pins.
struct WritebackRetire
{
  std::vector<DesignInstanceId> instances;
  std::vector<DesignNetId> nets;

  auto collect(const ::icts::Design& design, const CtsEccdbAdapter& source, const DatabaseContext& context,
               std::unordered_set<uint64_t>& inputs, std::unordered_set<uint64_t>& claimed) -> bool
  {
    const auto& edits = design.preexisting_clock_edits();
    const auto& retired = edits.absorbed_preexisting_net_names;
    if (edits.absorbed_insts.empty() && retired.empty())
      return true;
    if (!design.edit_constraints_resolved() || retired.size() != edits.absorbed_insts.size() || edits.rewired_preexisting_net_names.empty())
      return false;

    const auto& physical = context.design();
    // DEF PINPROPERTIES lives on the design root and would otherwise
    // leave a dangling name reference when its component disappears.
    if (const auto* def = physical.floorplanStorage().defExtensions();
        def
        && std::ranges::any_of(def->pin_properties, [&](const auto& property) { return edits.absorbed_insts.contains(property.instance); }))
      return false;
    const auto& store = physical.netlistStorage();
    const auto& masters = context.library()->cellMasterStorage();
    const auto& ports = context.library()->masterTermStorage();
    for (const auto& name : retired) {
      const auto id = store.findRegularNet(name);
      if (!id || !design.isInputNet(name) || design.findNet(name) || design.dont_touch_nets().contains(name)
          || design.constrained_nets().contains(name) || design.inputNetBypass().contains(name) || store.findSpecialNet(name)
          || source.hasPreexistingNetRouting(name) || physical.guideStorage().hasGuides(id)
          || physical.guideStorage().hasTrackAssignments(id))
        return false;
      const auto& net = store.net(id);
      if (net.flags || net.non_default_rule || net.design_non_default_rule
          || (net.use != DesignSignalUse::kClock && net.use != DesignSignalUse::kSignal && net.use != DesignSignalUse::kNone)
          || (net.source != DesignNetSource::kNetlist && net.source != DesignNetSource::kTiming && net.source != DesignNetSource::kNone))
        return false;
      for (auto pin : store.instanceTerms(id)) {
        const auto& owner = store.instance(store.instanceTerm(pin).instance).name;
        if (design.dont_touch_insts().contains(owner) || design.size_only_insts().contains(owner))
          return false;
      }
      if (!inputs.insert(id.packed()).second)
        return false;
      nets.push_back(id);
    }
    std::unordered_set<uint64_t> touched;
    for (const auto& [name, receipt] : edits.absorbed_insts) {
      const auto id = store.findInstance(name);
      if (!id || receipt.inst_name != name || receipt.pin_names.size() != 2 || !design.isInputInst(name) || design.findInst(name)
          || edits.inst_edits.contains(name) || design.dont_touch_insts().contains(name) || design.size_only_insts().contains(name)
          || !physical.constraintStorage().instanceConstraints(id).empty())
        return false;
      const auto& inst = store.instance(id);
      if (inst.placement_status != DesignPlacementStatus::kPlaced || inst.origin != point(receipt.original_location)
          || (inst.flags & ~DesignInstanceFlag::kDefNameEscapes) || inst.region || !inst.region_bounds.empty()
          || inst.source == DesignInstanceSource::kUser || inst.source == DesignInstanceSource::kDist
          || masters.cellMaster(inst.master).name != receipt.original_master)
        return false;
      DesignNetId input, output;
      for (auto term : store.instanceTerms(id)) {
        const auto& pin = store.instanceTerm(term);
        const auto& port = ports.masterTerm(pin.master_term);
        const auto special = store.specialNetForInstanceTerm(term);
        if (port.use == LibraryMasterTermUse::kPower || port.use == LibraryMasterTermUse::kGround) {
          const auto expected = port.use == LibraryMasterTermUse::kPower ? DesignSignalUse::kPower : DesignSignalUse::kGround;
          if (pin.net
              || (special
                  && (store.net(special).use != expected || (store.net(special).flags & DesignNetFlag::kUnmodeledRouting)
                      || design.dont_touch_nets().contains(store.net(special).name))))
            return false;
          continue;
        }
        const auto full = name + "/" + port.name;
        const auto& proof = design.inputStagePins();
        const auto original = proof.find(full);
        if (!pin.net || special || !receipt.pin_names.contains(full) || original == proof.end() || !original->second.is_instance
            || original->second.term != term.packed() || original->second.net != pin.net.packed() || !inputs.contains(pin.net.packed())
            || !claimed.insert(term.packed()).second)
          return false;
        const auto& net = store.net(pin.net);
        if ((!retired.contains(net.name) && !edits.rewired_preexisting_net_names.contains(net.name))
            || source.hasPreexistingNetRouting(net.name) || design.dont_touch_nets().contains(net.name)
            || (net.flags & DesignNetFlag::kMustJoin))
          return false;
        if (port.direction == LibraryMasterTermDirection::kInput && !input)
          input = pin.net;
        else if (port.direction == LibraryMasterTermDirection::kOutput && !output)
          output = pin.net;
        else
          return false;
        touched.insert(pin.net.packed());
      }
      if (!input || !output || input == output)
        return false;
      instances.push_back(id);
    }
    return std::ranges::all_of(nets, [&](auto net) { return touched.contains(net.packed()); });
  }

  auto allEndpointsAssigned(const DesignNetlistStorage& store, const std::unordered_set<uint64_t>& claimed,
                            const std::unordered_set<uint64_t>& ports) const -> bool
  {
    return std::ranges::all_of(nets, [&](auto net) {
      return std::ranges::all_of(store.instanceTerms(net), [&](auto pin) { return claimed.contains(pin.packed()); })
             && std::ranges::all_of(store.blockTerms(net), [&](auto pin) { return ports.contains(pin.packed()); });
    });
  }
};
}  // namespace eccdb::adapter::icts::detail
