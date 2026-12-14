// SPDX-License-Identifier: MulanPSL-2.0

#include <algorithm>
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
    bool writes_instance = true;
    if (existing) {
      const auto& current = netlist.instance(existing);
      if (current.source != DesignInstanceSource::kTiming && current.master != master) {
        summary.reason = "non_timing_instance_master_conflict:" + cts_instance->get_name();
        return summary;
      }
      writes_instance = current.source == DesignInstanceSource::kTiming;
    }

    std::vector<CtsPgTermBinding> pg_bindings;
    if (writes_instance) {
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
    instances.push_back(InstancePlan{.cts = cts_instance, .master = master, .pg_bindings = std::move(pg_bindings)});
  }

  std::unordered_map<const ::icts::Pin*, const ::icts::Net*> owner_by_pin;
  for (auto* cts_net : nets) {
    if (cts_net == nullptr || cts_net->get_name().empty() || cts_net->get_driver() == nullptr) {
      summary.reason = "invalid_cts_net";
      summary.failed_net = cts_net == nullptr ? std::string{} : cts_net->get_name();
      return summary;
    }
    const auto claim = [&](const ::icts::Pin* pin) { return pin != nullptr && owner_by_pin.emplace(pin, cts_net).second; };
    if (!claim(cts_net->get_driver())) {
      summary.reason = "cts_pin_drives_multiple_clock_nets";
      summary.failed_net = cts_net->get_name();
      return summary;
    }
    for (const auto* pin : cts_net->get_loads()) {
      if (!claim(pin)) {
        summary.reason = "cts_pin_belongs_to_multiple_clock_nets";
        summary.failed_net = cts_net->get_name();
        return summary;
      }
    }
  }

  try {
    InstanceService instance_service{*_context};
    ConnectivityService connectivity_service{*_context};
    CtsWritebackRollback rollback(*_context, instances.size(), nets.size());

    for (const auto& plan : instances) {
      const auto existing = netlist.findInstance(plan.cts->get_name());
      if (existing) {
        const auto& current = netlist.instance(existing);
        const auto is_timing_instance = current.source == DesignInstanceSource::kTiming;
        if (!is_timing_instance) {
          continue;
        }
        rollback.rememberInstance(existing);
        if (current.master != plan.master) {
          instance_service.swapMasterCompatible(existing, plan.master);
        }
        instance_service.place(existing, Point{plan.cts->get_location().get_x(), plan.cts->get_location().get_y()}, DesignOrientation::kN,
                               DesignPlacementStatus::kPlaced);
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
