// SPDX-License-Identifier: MulanPSL-2.0

#include <algorithm>
#include <cstdint>
#include <exception>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "CtsEccdbAdapter.hh"
#include "CtsWritebackRollback.h"
#include "ReplayCapture.h"
#include "connectivity/ConnectivityService.h"
#include "context/DatabaseContext.h"
#include "design/Clock.hh"
#include "design/Design.hh"
#include "design/DesignStore.h"
#include "design/Inst.hh"
#include "design/Net.hh"
#include "design/Pin.hh"
#include "geometry/PhysicalDesignService.h"
#include "instance/InstanceService.h"
#include "library/LibraryStore.h"

namespace eccdb::adapter::icts {

namespace {

auto pgSignalUse(const LibraryMasterTermUse use) -> std::optional<DesignSignalUse>
{
  switch (use) {
    case LibraryMasterTermUse::kPower:
      return DesignSignalUse::kPower;
    case LibraryMasterTermUse::kGround:
      return DesignSignalUse::kGround;
    default:
      return std::nullopt;
  }
}

struct CtsPgTermBinding
{
  std::string master_term_name;
  DesignNetId net;
};

struct CtsPgBindingIndex
{
  using TermKey = std::pair<LibraryMasterTermUse, std::string>;

  std::map<TermKey, DesignNetId> nets_by_term;
  std::set<TermKey> ambiguous_terms;
  std::map<LibraryMasterTermUse, std::vector<DesignNetId>> nets_by_use;
};

struct CtsPgBindingResolution
{
  DesignNetId net;
  bool ambiguous = false;
};

auto buildCtsPgBindingIndex(const DatabaseContext& context) -> CtsPgBindingIndex
{
  CtsPgBindingIndex result;
  const auto& netlist = context.design().netlistStorage();
  const auto& master_terms = context.library()->masterTermStorage();

  netlist.forEachSpecialNet([&](const DesignNetId net, const DesignNet& value) {
    // DEF supply rails may use (* VDD) without any explicit instance connections.
    netlist.forEachConnectedInstanceTerm(net, [&](DesignInstanceTermId term_id) {
      const auto& term = netlist.instanceTerm(term_id);
      const auto& master_term = master_terms.masterTerm(term.master_term);
      if (!pgSignalUse(master_term.use).has_value()) {
        return;
      }
      const CtsPgBindingIndex::TermKey key{master_term.use, master_term.name};
      const auto found = result.nets_by_term.find(key);
      if (found == result.nets_by_term.end()) {
        result.nets_by_term.emplace(key, net);
      } else if (found->second != net) {
        result.ambiguous_terms.insert(key);
      }
    });

    for (const auto use : {LibraryMasterTermUse::kPower, LibraryMasterTermUse::kGround}) {
      const auto expected = pgSignalUse(use);
      if (expected.has_value() && value.use == *expected) {
        auto& candidates = result.nets_by_use[use];
        if (std::find(candidates.begin(), candidates.end(), net) == candidates.end()) {
          candidates.push_back(net);
        }
      }
    }
  });
  return result;
}

auto resolveCtsPgBinding(const CtsPgBindingIndex& index, const LibraryMasterTerm& term) -> CtsPgBindingResolution
{
  const auto expected = pgSignalUse(term.use);
  if (!expected.has_value()) {
    return {};
  }

  const CtsPgBindingIndex::TermKey key{term.use, term.name};
  if (index.ambiguous_terms.contains(key)) {
    return {.ambiguous = true};
  }
  if (const auto found = index.nets_by_term.find(key); found != index.nets_by_term.end()) {
    return {.net = found->second};
  }
  if (const auto found = index.nets_by_use.find(term.use); found != index.nets_by_use.end()) {
    if (found->second.size() == 1U) {
      return {.net = found->second.front()};
    }
    if (!found->second.empty()) {
      return {.ambiguous = true};
    }
  }
  return {};
}

auto clockNets(const ::icts::Design& design, const std::vector<::icts::Clock*>& clocks) -> std::vector<::icts::Net*>
{
  std::vector<::icts::Net*> nets;
  std::unordered_set<const ::icts::Net*> seen;
  const auto add = [&](::icts::Net* net) {
    if (net != nullptr && seen.insert(net).second) {
      nets.push_back(net);
    }
  };
  for (auto* clock : clocks) {
    if (clock == nullptr) {
      continue;
    }
    add(clock->get_clock_source_net());
    for (auto* net : clock->get_nets()) {
      add(net);
    }
  }
  // A direct native clock has only its source net in Clock membership.  The
  // full local Design is still the authoritative set after synthesis.
  for (auto* net : design.get_nets()) {
    add(net);
  }
  return nets;
}

}  // namespace

::icts::WrapperWriteSummary CtsEccdbAdapter::writeClocks(::icts::Design& design, const std::vector<::icts::Clock*>& clocks)
{
  ::icts::WrapperWriteSummary summary;
  if (!isDesignReady()) {
    summary.reason = "eccdb_context_not_ready";
    return summary;
  }

  const auto nets = clockNets(design, clocks);
  if (nets.empty()) {
    summary.success = true;
    return summary;
  }

  const auto write = _context->writeGuard();
  auto& netlist = _context->design().netlistStorage();
  auto& library = *_context->library();
  const auto& masters = library.cellMasterStorage();
  const auto& master_terms = library.masterTermStorage();
  const auto pg_binding_index = buildCtsPgBindingIndex(*_context);

  struct InstancePlan
  {
    ::icts::Inst* cts = nullptr;
    LibraryCellMasterId master;
    std::vector<CtsPgTermBinding> pg_bindings;
    bool write_instance;
    bool size_only;
  };
  std::vector<InstancePlan> instances;
  instances.reserve(design.get_insts().size());
  for (auto* cts_instance : design.get_insts()) {
    if (cts_instance == nullptr || cts_instance->get_name().empty() || cts_instance->get_cell_master().empty()) {
      summary.reason = "invalid_cts_instance";
      return summary;
    }
    const auto master = masters.findCellMaster(cts_instance->get_cell_master());
    if (!master) {
      summary.reason = "eccdb_master_not_found:" + cts_instance->get_cell_master();
      return summary;
    }
    const auto existing = netlist.findInstance(cts_instance->get_name());
    if (static_cast<bool>(existing) != design.isInputInst(cts_instance->get_name())) {
      summary.reason = "cts_instance_input_changed_or_name_collision:" + cts_instance->get_name();
      return summary;
    }
    const bool size_only = design.size_only_insts().contains(cts_instance->get_name());
    bool writes_instance = true;
    if (existing) {
      const auto& current = netlist.instance(existing);
      const bool fixed = current.placement_status == DesignPlacementStatus::kFixed || current.placement_status == DesignPlacementStatus::kCover;
      const bool immutable = fixed || design.dont_touch_insts().contains(current.name);
      const bool moved = current.origin != Point{cts_instance->get_location().get_x(), cts_instance->get_location().get_y()};
      if ((immutable && current.master != master) || ((immutable || size_only) && moved)) {
        summary.reason = "protected_cts_instance_edit:" + current.name;
        return summary;
      }
      if (current.source != DesignInstanceSource::kTiming && current.master != master) {
        summary.reason = "non_timing_instance_master_conflict:" + cts_instance->get_name();
        return summary;
      }
      writes_instance = current.source == DesignInstanceSource::kTiming && !immutable && (moved || current.master != master);
      // Placement and resizing change pin access even if the endpoint list
      // stays identical. Check all physical terms, including non-clock pins
      // that are absent from the local CTS graph.
      if (writes_instance) {
        for (const auto term_id : netlist.instanceTerms(existing)) {
          const auto& term = netlist.instanceTerm(term_id);
          if (term.net) {
            const auto& name = netlist.net(term.net).name;
            if (design.dont_touch_nets().contains(name) || isPreexistingRoutedNet(name)) {
              summary.reason = "protected_cts_instance_connection:" + current.name + "/" + name;
              return summary;
            }
          }
          if (term.special_net && !pgSignalUse(master_terms.masterTerm(term.master_term).use)) {
            summary.reason = "protected_cts_instance_connection:" + current.name + "/" + netlist.net(term.special_net).name;
            return summary;
          }
        }
      }
    }

    std::vector<CtsPgTermBinding> pg_bindings;
    if (writes_instance && !size_only) {
      for (const auto master_term_id : master_terms.masterTerms(master)) {
        const auto& master_term = master_terms.masterTerm(master_term_id);
        const auto resolved = resolveCtsPgBinding(pg_binding_index, master_term);
        if (resolved.ambiguous) {
          summary.reason = "ambiguous_cts_pg_binding:" + cts_instance->get_name() + "/" + master_term.name;
          return summary;
        }
        if (resolved.net) {
          pg_bindings.push_back(CtsPgTermBinding{.master_term_name = master_term.name, .net = resolved.net});
        }
      }
      if (existing) {
        for (const auto& binding : pg_bindings) {
          const auto term = netlist.findInstanceTerm(existing, binding.master_term_name);
          if (!term) {
            summary.reason = "cts_pg_term_missing:" + cts_instance->get_name() + "/" + binding.master_term_name;
            return summary;
          }
          const auto source = netlist.instanceTerm(term).special_net;
          if (source && source != binding.net) {
            summary.reason = "cts_pg_existing_binding_conflict:" + cts_instance->get_name() + "/" + binding.master_term_name;
            return summary;
          }
        }
      }
    }
    instances.push_back(InstancePlan{.cts = cts_instance, .master = master, .pg_bindings = std::move(pg_bindings),
                                     .write_instance = writes_instance, .size_only = size_only});
  }

  // Validate both ends of a rewire under the same lock used to commit it.
  // A route may have been added since input, and an edit may target a fresh
  // net while detaching its load from a protected or unrelated source.
  std::unordered_set<uint64_t> input_nets;
  std::unordered_set<uint64_t> protected_inputs;
  for (const auto* net : nets) {
    const auto id = netlist.findRegularNet(net->get_name());
    if (!id || !design.isInputNet(net->get_name())) {
      continue;
    }
    input_nets.insert(id.packed());
    const auto protected_endpoint = [&](DesignInstanceTermId term) {
      const auto& name = netlist.instance(netlist.instanceTerm(term).instance).name;
      return design.dont_touch_insts().contains(name) || design.size_only_insts().contains(name);
    };
    if (design.dont_touch_nets().contains(net->get_name()) || std::ranges::any_of(netlist.instanceTerms(id), protected_endpoint)) {
      protected_inputs.insert(id.packed());
    }
  }
  std::unordered_set<const ::icts::Net*> preserved_nets;
  std::unordered_set<const ::icts::Pin*> claimed_pins;
  std::unordered_set<uint64_t> claimed_instance_terms;
  std::unordered_set<uint64_t> claimed_block_terms;
  for (auto* cts_net : nets) {
    if (cts_net == nullptr || cts_net->get_name().empty() || cts_net->get_driver() == nullptr) {
      summary.reason = "invalid_cts_net";
      summary.failed_net = cts_net == nullptr ? std::string{} : cts_net->get_name();
      return summary;
    }
    const auto& name = cts_net->get_name();
    const auto existing = netlist.findRegularNet(name);
    if (static_cast<bool>(existing) != design.isInputNet(name) || (!existing && netlist.findSpecialNet(name))) {
      summary.reason = "cts_net_input_changed_or_name_collision:" + name;
      summary.failed_net = name;
      return summary;
    }
    if (existing && isPreexistingRoutedNet(name)) {
      summary.reason = "preexisting_routed_clock_net_unsupported:" + name;
      summary.failed_net = name;
      return summary;
    }
    const bool preserved = design.protectsConnections(*cts_net) || (existing && protected_inputs.contains(existing.packed()));
    const auto claim = [&](const ::icts::Pin* pin) {
      if (!pin || !claimed_pins.insert(pin).second) {
        summary.reason = "cts_pin_belongs_to_multiple_clock_nets";
        return false;
      }
      DesignNetId source;
      if (const auto* inst = pin->get_inst()) {
        const auto instance = netlist.findInstance(inst->get_name());
        if (instance) {
          const auto term = netlist.findInstanceTerm(instance, pin->get_name());
          if (!term) {
            summary.reason = "cts_instance_term_missing:" + inst->get_name() + "/" + pin->get_name();
            return false;
          }
          if (!claimed_instance_terms.insert(term.packed()).second) {
            summary.reason = "duplicate_cts_instance_term:" + inst->get_name() + "/" + pin->get_name();
            return false;
          }
          source = netlist.instanceTerm(term).net;
        }
      } else {
        const auto term = netlist.findBlockTerm(pin->get_name());
        if (!term) {
          summary.reason = "cts_block_term_missing:" + pin->get_name();
          return false;
        }
        if (!claimed_block_terms.insert(term.packed()).second) {
          summary.reason = "duplicate_cts_block_term:" + pin->get_name();
          return false;
        }
        source = netlist.blockTerm(term).net;
      }
      // Every existing endpoint came from a connected input clock net.
      // Only pins of a planned new instance can legitimately lack a source.
      if (!source && (!pin->get_inst() || design.isInputInst(pin->get_inst()->get_name()))) {
        summary.reason = "cts_input_pin_disconnected:" + ::icts::Design::getPinFullName(pin);
        return false;
      }
      if (preserved && (!existing || source != existing)) {
        summary.reason = "protected_cts_connection_edit:" + name;
        return false;
      }
      if (source && source != existing) {
        const auto& origin = netlist.net(source).name;
        if (!input_nets.contains(source.packed()) || protected_inputs.contains(source.packed()) || isPreexistingRoutedNet(origin)) {
          summary.reason = "cts_cannot_detach_from_input_net:" + origin;
          return false;
        }
      }
      return true;
    };
    if (!claim(cts_net->get_driver()) || !std::ranges::all_of(cts_net->get_loads(), claim)
        || !std::ranges::all_of(cts_net->get_ignore_loads(), claim)) {
      summary.failed_net = name;
      return summary;
    }
    if (preserved) {
      const auto count = 1U + cts_net->get_loads().size() + cts_net->get_ignore_loads().size();
      if (netlist.instanceTerms(existing).size() + netlist.blockTerms(existing).size() != count) {
        summary.reason = "protected_cts_connection_edit:" + name;
        summary.failed_net = name;
        return summary;
      }
      preserved_nets.insert(cts_net);
    }
  }

  // replaceNetConnections also disconnects omitted terminals. Every original
  // endpoint must therefore have a destination, even when a split moves it
  // from the input clock to a newly created branch.
  for (const auto* net : nets) {
    const auto existing = netlist.findRegularNet(net->get_name());
    if (!existing) {
      continue;
    }
    const auto missing_instance = [&](auto id) { return !claimed_instance_terms.contains(id.packed()); };
    const auto missing_port = [&](auto id) { return !claimed_block_terms.contains(id.packed()); };
    if (std::ranges::any_of(netlist.instanceTerms(existing), missing_instance)
        || std::ranges::any_of(netlist.blockTerms(existing), missing_port)) {
      summary.reason = "cts_unclaimed_input_connection:" + net->get_name();
      summary.failed_net = net->get_name();
      return summary;
    }
  }

  try {
    InstanceService instance_service{*_context};
    ConnectivityService connectivity_service{*_context};
    CtsWritebackRollback rollback(*_context, instances.size(), nets.size());

    for (const auto& plan : instances) {
      if (!plan.write_instance) {
        continue;
      }
      const auto existing = netlist.findInstance(plan.cts->get_name());
      if (existing) {
        const auto& current = netlist.instance(existing);
        rollback.rememberInstance(existing);
        if (current.master != plan.master) {
          instance_service.swapMasterCompatible(existing, plan.master);
        }
        if (!plan.size_only) {
          instance_service.place(existing, Point{plan.cts->get_location().get_x(), plan.cts->get_location().get_y()}, current.orientation,
                                 DesignPlacementStatus::kPlaced);
        }
      } else {
        rollback.created_instances.push_back(
            instance_service.create(DesignInstance{.name = plan.cts->get_name(),
                                                   .master = plan.master,
                                                   .origin = Point{plan.cts->get_location().get_x(), plan.cts->get_location().get_y()},
                                                   .orientation = DesignOrientation::kN,
                                                   .placement_status = DesignPlacementStatus::kPlaced,
                                                   .source = DesignInstanceSource::kTiming}));
        ++summary.inserted_inst_count;
      }
    }

    // Clock-tree construction only describes signal pins.  Reattach the
    // physical power/ground terms explicitly from the existing EccDB PG
    // bindings, rather than assuming fixed rail or term names.
    for (const auto& plan : instances) {
      if (plan.pg_bindings.empty()) {
        continue;
      }
      const auto instance = netlist.findInstance(plan.cts->get_name());
      if (!instance || netlist.instance(instance).source != DesignInstanceSource::kTiming) {
        continue;
      }
      for (const auto& binding : plan.pg_bindings) {
        const auto term = netlist.findInstanceTerm(instance, binding.master_term_name);
        if (!term) {
          throw std::logic_error("CTS PG term disappeared during instance writeback");
        }
        const auto source = netlist.instanceTerm(term).special_net;
        if (source && source != binding.net) {
          throw std::logic_error("CTS PG binding changed during instance writeback");
        }
        if (!source) {
          rollback.added_pg_bindings.emplace_back(term, binding.net);
          connectivity_service.connect(term, binding.net);
        }
      }
    }

    for (auto* cts_net : nets) {
      if (preserved_nets.contains(cts_net)) {
        continue;
      }
      auto net = netlist.findRegularNet(cts_net->get_name());
      if (!net) {
        net = connectivity_service.createNet(
            DesignNet{.name = cts_net->get_name(), .use = DesignSignalUse::kClock, .source = DesignNetSource::kTiming});
        rollback.created_nets.push_back(net);
        ++summary.inserted_net_count;
      } else {
        rollback.rememberNet(net);
        auto properties = netlist.net(net);
        properties.use = DesignSignalUse::kClock;
        connectivity_service.setNetProperties(net, std::move(properties));
      }

      std::vector<DesignInstanceTermId> instance_terms;
      std::vector<DesignBlockTermId> block_terms;
      std::vector<DesignNetId> allowed_source_nets;
      const auto append_pin = [&](const ::icts::Pin* pin) {
        if (pin == nullptr) {
          throw std::invalid_argument("clock net contains null CTS pin");
        }
        if (const auto* cts_instance = pin->get_inst(); cts_instance != nullptr) {
          const auto instance = netlist.findInstance(cts_instance->get_name());
          const auto term = netlist.findInstanceTerm(instance, pin->get_name());
          if (!instance || !term) {
            throw std::invalid_argument("CTS instance pin is not present in EccDB");
          }
          instance_terms.push_back(term);
          if (const auto source = netlist.instanceTerm(term).net; source && source != net) {
            rollback.rememberNet(source);
            allowed_source_nets.push_back(source);
          }
        } else {
          const auto term = netlist.findBlockTerm(pin->get_name());
          if (!term) {
            throw std::invalid_argument("CTS top-level pin is not present in EccDB");
          }
          block_terms.push_back(term);
          if (const auto source = netlist.blockTerm(term).net; source && source != net) {
            rollback.rememberNet(source);
            allowed_source_nets.push_back(source);
          }
        }
      };
      append_pin(cts_net->get_driver());
      for (const auto* load : cts_net->get_loads()) {
        append_pin(load);
      }
      for (const auto* load : cts_net->get_ignore_loads()) {
        append_pin(load);
      }
      std::sort(instance_terms.begin(), instance_terms.end(), [](const auto lhs, const auto rhs) { return lhs.packed() < rhs.packed(); });
      instance_terms.erase(std::unique(instance_terms.begin(), instance_terms.end()), instance_terms.end());
      std::sort(block_terms.begin(), block_terms.end(), [](const auto lhs, const auto rhs) { return lhs.packed() < rhs.packed(); });
      block_terms.erase(std::unique(block_terms.begin(), block_terms.end()), block_terms.end());
      std::sort(allowed_source_nets.begin(), allowed_source_nets.end(),
                [](const auto lhs, const auto rhs) { return lhs.packed() < rhs.packed(); });
      allowed_source_nets.erase(std::unique(allowed_source_nets.begin(), allowed_source_nets.end()), allowed_source_nets.end());
      connectivity_service.replaceNetConnections(net, instance_terms, block_terms, allowed_source_nets);
    }
    rollback.commit();
  } catch (const std::exception& error) {
    summary.inserted_inst_count = 0;
    summary.inserted_net_count = 0;
    summary.reason = error.what();
    return summary;
  }

  summary.success = true;
  if (ecc::replay::enabled()) {
    const PhysicalDesignService eccdb_service{*_context};
    ecc::replay::database(eccdb_service, "clock_instantiation_committed", "run CTS");
  }
  return summary;
}

}  // namespace eccdb::adapter::icts
