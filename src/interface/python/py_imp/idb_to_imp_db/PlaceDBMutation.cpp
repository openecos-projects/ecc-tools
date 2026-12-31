// SPDX-License-Identifier: MulanPSL-2.0
// Native bodies of PyPlaceDB::applySizing, applyBufferActions and applyBufferRemovals.
#include "PlaceDBMutation.h"

#include <algorithm>
#include <functional>
#include <numeric>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "BufferMaster.h"
#include "IdbCellMaster.h"
#include "IdbDesign.h"
#include "IdbInstance.h"
#include "IdbRegularWire.h"
#include "IdbTerm.h"
#include "PlaceDB.h"
#include "idm.h"
#include "liberty/Lib.hh"

namespace python_interface {

namespace {

bool has_compatible_terms(idb::IdbCellMaster& source, idb::IdbCellMaster& target)
{
  const auto source_terms = source.get_term_list();
  const auto target_terms = target.get_term_list();
  if (source_terms.size() != target_terms.size()) {
    return false;
  }

  for (const auto* source_term : source_terms) {
    if (source_term == nullptr) {
      return false;
    }
    const auto* target_term = target.findTerm(source_term->get_name());
    if (target_term == nullptr || target_term->get_direction() != source_term->get_direction()
        || target_term->get_type() != source_term->get_type()) {
      return false;
    }
  }
  return true;
}

bool is_sizable_master(idb::IdbCellMaster* master)
{
  return master != nullptr && master->is_core() && !master->is_core_filler() && !master->is_endcap();
}

bool buffer_signal_pin_names(idb::IdbCellMaster* master, bool require_single, std::string* input_pin_name,
                             std::string* output_pin_name)
{
  if (master == nullptr || input_pin_name == nullptr || output_pin_name == nullptr) {
    return false;
  }
  input_pin_name->clear();
  output_pin_name->clear();
  int input_count = 0;
  int output_count = 0;
  for (auto* term : master->get_term_list()) {
    if (term == nullptr || term->get_type() == idb::IdbConnectType::kPower
        || term->get_type() == idb::IdbConnectType::kGround) {
      continue;
    }
    if (term->get_direction() == idb::IdbConnectDirection::kInput) {
      ++input_count;
      if (input_pin_name->empty()) {
        *input_pin_name = term->get_name();
      }
    } else if (term->get_direction() == idb::IdbConnectDirection::kOutput
               || term->get_direction() == idb::IdbConnectDirection::kOutputTriState) {
      ++output_count;
      if (output_pin_name->empty()) {
        *output_pin_name = term->get_name();
      }
    }
  }
  if (require_single) {
    return input_count == 1 && output_count == 1;
  }
  return input_count >= 1 && output_count >= 1;
}

void refresh_instance_geometry(idb::IdbInstance* instance)
{
  if (instance == nullptr || instance->get_cell_master() == nullptr) {
    return;
  }
  instance->set_bounding_box();
  instance->set_pin_list_coodinate();
  instance->set_halo_coodinate();
  instance->set_obs_box_list();
}

void add_rejection(SizingSummary& summary, int index, const std::string& reason)
{
  summary.rejected_actions.push_back({index, reason});
}

void add_rejection(BufferSummary& summary, int index, const std::string& reason)
{
  summary.rejected_actions.push_back({index, reason});
}

void add_rejection(BufferRemovalSummary& summary, int index, const std::string& reason)
{
  summary.rejected_actions.push_back({index, reason});
}

bool pin_name_matches(idb::IdbPin* pin, const std::string& requested)
{
  if (pin == nullptr) {
    return false;
  }
  const std::string pin_name = pin->get_pin_name();
  if (pin->get_instance() == nullptr) {
    return pin_name == requested;
  }
  const std::string instance_name = pin->get_instance()->get_name();
  return requested == instance_name + "/" + pin_name || requested == instance_name + ":" + pin_name
         || requested == instance_name + " " + pin_name;
}

idb::IdbPin* find_net_pin(idb::IdbNet* net, const std::string& requested)
{
  if (net == nullptr) {
    return nullptr;
  }
  for (auto* pin : net->get_instance_pin_list()->get_pin_list()) {
    if (pin_name_matches(pin, requested)) {
      return pin;
    }
  }
  for (auto* pin : net->get_io_pins()->get_pin_list()) {
    if (pin_name_matches(pin, requested)) {
      return pin;
    }
  }
  return nullptr;
}

std::string pin_display_name(idb::IdbPin* pin)
{
  if (pin == nullptr || pin->get_instance() == nullptr) {
    return pin == nullptr ? std::string{} : pin->get_pin_name();
  }
  return pin->get_instance()->get_name() + "/" + pin->get_pin_name();
}

struct PinRef
{
  bool is_io = false;
  std::string instance_name;
  std::string pin_name;
};

PinRef make_pin_ref(idb::IdbPin* pin)
{
  if (pin == nullptr) {
    return {};
  }
  auto* instance = pin->get_instance();
  return {instance == nullptr, instance == nullptr ? std::string{} : instance->get_name(), pin->get_pin_name()};
}

idb::IdbPin* resolve_pin(idb::IdbDesign* design, const PinRef& ref)
{
  if (design == nullptr) {
    return nullptr;
  }
  if (ref.is_io) {
    return design->get_io_pin_list() == nullptr ? nullptr : design->get_io_pin_list()->find_pin(ref.pin_name);
  }
  if (design->get_instance_list() == nullptr) {
    return nullptr;
  }
  auto* instance = design->get_instance_list()->find_instance(ref.instance_name);
  if (instance == nullptr) {
    return nullptr;
  }
  auto* pin = instance->get_pin(ref.pin_name);
  return pin == nullptr ? instance->get_pin_by_term(ref.pin_name) : pin;
}

std::string pin_display_name(const PinRef& ref)
{
  return ref.is_io || ref.instance_name.empty() ? ref.pin_name : ref.instance_name + "/" + ref.pin_name;
}

bool validate_mutated_net(idb::IdbNet* net)
{
  if (net == nullptr) {
    return false;
  }
  const std::string& net_name = net->get_net_name();
  std::unordered_set<idb::IdbPin*> pin_refs;
  std::unordered_set<idb::IdbInstance*> insts_from_pins;
  if (net->get_io_pins() != nullptr) {
    for (auto* pin : net->get_io_pins()->get_pin_list()) {
      if (pin == nullptr || !pin_refs.insert(pin).second || pin->get_net() != net
          || (!pin->get_net_name().empty() && pin->get_net_name() != net_name)) {
        return false;
      }
    }
  }
  if (net->get_instance_pin_list() != nullptr) {
    for (auto* pin : net->get_instance_pin_list()->get_pin_list()) {
      if (pin == nullptr || !pin_refs.insert(pin).second || pin->get_net() != net
          || (!pin->get_net_name().empty() && pin->get_net_name() != net_name)) {
        return false;
      }
      if (!pin->is_io_pin()) {
        auto* inst = pin->get_instance();
        if (inst == nullptr) {
          return false;
        }
        insts_from_pins.insert(inst);
      }
    }
  }
  std::unordered_set<idb::IdbInstance*> insts_from_index;
  if (net->get_instance_list() != nullptr) {
    for (auto* inst : net->get_instance_list()->get_instance_list()) {
      if (inst == nullptr || !insts_from_pins.contains(inst)) {
        return false;
      }
      insts_from_index.insert(inst);
    }
  }
  return insts_from_index.size() == insts_from_pins.size();
}

}  // namespace

SizingSummary applySizing(idm::DataManager* db, const std::vector<std::string>& node_names, const std::vector<int>& cell_ids,
                          const std::vector<std::string>& target_master_names, PlaceDB* geometry)
{
  SizingSummary summary;
  if (db == nullptr || db->get_idb_design() == nullptr) {
    summary.message = "native IDB is not initialized";
    summary.failed_count = 1;
    return summary;
  }
  if (cell_ids.size() != target_master_names.size()) {
    summary.message = "cell_ids and target_master_names must have equal lengths";
    summary.failed_count = 1;
    return summary;
  }

  idb::IdbDesign* design = db->get_idb_design();
  if (cell_ids.empty()) {
    summary.ok = true;
    summary.message = "no sizing actions";
    return summary;
  }

  struct Candidate
  {
    int node_id;
    std::string instance_name;
    std::string old_master_name;
    std::string target_master_name;
  };
  std::vector<Candidate> candidates;
  candidates.reserve(cell_ids.size());
  std::unordered_set<int> seen_ids;

  for (std::size_t i = 0; i < cell_ids.size(); ++i) {
    const int node_id = cell_ids[i];
    if (node_id < 0 || static_cast<std::size_t>(node_id) >= node_names.size()) {
      add_rejection(summary, static_cast<int>(i), "cell id is outside the PyPlaceDB node range");
      continue;
    }
    if (!seen_ids.insert(node_id).second) {
      add_rejection(summary, static_cast<int>(i), "duplicate cell id in one sizing transaction");
      continue;
    }

    const std::string& instance_name = node_names[static_cast<std::size_t>(node_id)];
    auto* instance = design->get_instance_list()->find_instance(instance_name);
    if (instance == nullptr || instance->get_cell_master() == nullptr) {
      add_rejection(summary, static_cast<int>(i), "cell id does not resolve to an IDB instance");
      continue;
    }
    if (instance->is_fixed() || instance->is_cover()) {
      add_rejection(summary, static_cast<int>(i), "fixed or cover instances cannot be resized");
      continue;
    }
    if (!is_sizable_master(instance->get_cell_master())) {
      add_rejection(summary, static_cast<int>(i), "instance is not a movable standard cell");
      continue;
    }

    const std::string& target_name = target_master_names[i];
    if (design->get_layout() == nullptr || design->get_layout()->get_cell_master_list() == nullptr) {
      add_rejection(summary, static_cast<int>(i), "native cell-master database is not initialized");
      continue;
    }
    auto* target_master = design->get_layout()->get_cell_master_list()->find_cell_master(target_name);
    if (!is_sizable_master(target_master)) {
      add_rejection(summary, static_cast<int>(i), "target master is not a movable standard cell");
      continue;
    }
    if (!has_compatible_terms(*instance->get_cell_master(), *target_master)) {
      add_rejection(summary, static_cast<int>(i), "target master pin names, directions or net types are incompatible");
      continue;
    }

    candidates.push_back({node_id, instance_name, instance->get_cell_master()->get_name(), target_name});
  }

  // Preflight is all-or-nothing. No native object is touched when any action
  // is rejected, which gives callers a deterministic rollback boundary.
  if (!summary.rejected_actions.empty()) {
    summary.message = "sizing preflight rejected one or more actions; database unchanged";
    return summary;
  }

  std::vector<Candidate> applied;
  applied.reserve(candidates.size());
  auto rollback = [&]() {
    bool rollback_ok = true;
    for (auto it = applied.rbegin(); it != applied.rend(); ++it) {
      const bool replaced = design->replaceInstanceMaster(it->instance_name, it->old_master_name, true);
      auto* restored = design->get_instance_list()->find_instance(it->instance_name);
      refresh_instance_geometry(restored);
      rollback_ok = replaced && rollback_ok;
    }
    return rollback_ok;
  };

  for (const auto& candidate : candidates) {
    if (!design->replaceInstanceMaster(candidate.instance_name, candidate.target_master_name, true)) {
      const bool rollback_ok = rollback();
      summary.failed_count = 1;
      summary.message = rollback_ok ? "native sizing failed; journal rollback applied"
                                    : "native sizing failed and journal rollback failed";
      return summary;
    }
    refresh_instance_geometry(design->get_instance_list()->find_instance(candidate.instance_name));
    applied.push_back(candidate);
  }

  if (geometry != nullptr && !applied.empty()) {
    std::vector<int> applied_node_ids;
    applied_node_ids.reserve(applied.size());
    for (const auto& candidate : applied) {
      applied_node_ids.push_back(candidate.node_id);
    }
    geometry->syncInstancesGeometryFromIdb(db, applied_node_ids);
  }

  summary.committed_instance_names.reserve(applied.size());
  for (const auto& candidate : applied) {
    summary.committed_instance_names.push_back(candidate.instance_name);
  }
  summary.ok = true;
  summary.accepted_count = applied.size();
  summary.requires_refresh = true;
  summary.message = "sizing committed to native IDB; rebuild PyPlaceDB before reuse";
  return summary;
}

BufferSummary applyBufferActions(idm::DataManager* db, const std::vector<BufferAction>& actions)
{
  BufferSummary summary;
  if (db == nullptr || db->get_idb_design() == nullptr) {
    summary.failed_count = actions.size();
    summary.message = "native IDB is not initialized";
    return summary;
  }
  if (actions.empty()) {
    summary.status = "skipped";
    summary.ok = true;
    summary.message = "no buffer actions";
    return summary;
  }

  idb::IdbDesign* design = db->get_idb_design();
  if (design->get_instance_list() == nullptr || design->get_net_list() == nullptr || design->get_layout() == nullptr
      || design->get_layout()->get_cell_master_list() == nullptr) {
    summary.failed_count = actions.size();
    summary.message = "native IDB connectivity or cell-master database is not initialized";
    return summary;
  }

  struct NetPinCacheEntry
  {
    idb::IdbPin* driving_pin = nullptr;
    std::unordered_map<std::string, idb::IdbPin*> pins;
  };
  std::unordered_map<idb::IdbNet*, NetPinCacheEntry> net_pin_cache;
  auto get_net_entry = [&](idb::IdbNet* net) -> const NetPinCacheEntry& {
    auto it = net_pin_cache.find(net);
    if (it != net_pin_cache.end()) {
      return it->second;
    }
    NetPinCacheEntry entry;
    entry.driving_pin = net->get_driving_pin();
    const auto& inst_pins = net->get_instance_pin_list()->get_pin_list();
    const auto& io_pins = net->get_io_pins()->get_pin_list();
    entry.pins.reserve(inst_pins.size() + io_pins.size());
    for (auto* pin : inst_pins) {
      if (pin != nullptr && pin->get_instance() != nullptr) {
        entry.pins.emplace(pin->get_instance()->get_name() + "/" + pin->get_pin_name(), pin);
      }
    }
    for (auto* pin : io_pins) {
      if (pin != nullptr && pin->get_instance() == nullptr) {
        entry.pins.emplace(pin->get_pin_name(), pin);
      }
    }
    return net_pin_cache.emplace(net, std::move(entry)).first->second;
  };
  auto find_cached_net_pin = [&](idb::IdbNet* net, const NetPinCacheEntry& entry, const std::string& requested) -> idb::IdbPin* {
    auto pin_it = entry.pins.find(requested);
    if (pin_it != entry.pins.end()) {
      return pin_it->second;
    }
    return find_net_pin(net, requested);
  };

  struct Candidate
  {
    idb::IdbNet* source_net;
    idb::IdbPin* driver_pin;
    std::vector<idb::IdbPin*> loads;
    std::string master_name;
    std::string input_pin_name;
    std::string output_pin_name;
    int32_t x;
    int32_t y;
    int32_t tree_depth;
    int32_t parent_id;
    int32_t child_id;
    double split_ratio;
  };
  std::vector<Candidate> candidates;
  candidates.reserve(actions.size());
  BufferMasterResolver buffer_resolver(db->get_liberty_generation());

  for (std::size_t index = 0; index < actions.size(); ++index) {
    const auto& action = actions[index];
    const int i = static_cast<int>(index);
    if (!action.invalid_reason.empty()) {
      add_rejection(summary, i, action.invalid_reason);
      continue;
    }
    if (action.action_kind != "buffer_insert") {
      add_rejection(summary, i, "action_kind must be buffer_insert");
      continue;
    }

    auto* source_net = design->get_net_list()->find_net(action.net_name);
    if (source_net == nullptr) {
      add_rejection(summary, i, "source net does not exist");
      continue;
    }
    if (source_net->is_clock() || source_net->is_pdn()) {
      add_rejection(summary, i, "clock, power and ground nets cannot be buffered");
      continue;
    }

    const auto& net_entry = get_net_entry(source_net);
    auto* driver_pin = find_cached_net_pin(source_net, net_entry, action.driver_pin_name);
    if (driver_pin == nullptr || net_entry.driving_pin != driver_pin) {
      add_rejection(summary, i, "driver pin is not the source net driver");
      continue;
    }

    if (!action.load_pin_names_invalid_reason.empty()) {
      add_rejection(summary, i, action.load_pin_names_invalid_reason);
      continue;
    }
    if (action.load_pin_names.empty()) {
      add_rejection(summary, i, "downstream load partition is empty");
      continue;
    }
    std::vector<idb::IdbPin*> loads;
    loads.reserve(action.load_pin_names.size());
    std::unordered_set<idb::IdbPin*> seen_loads;
    seen_loads.reserve(action.load_pin_names.size());
    bool load_error = false;
    for (const auto& load_name : action.load_pin_names) {
      auto* load = find_cached_net_pin(source_net, net_entry, load_name);
      if (load == nullptr || load == driver_pin || !seen_loads.insert(load).second || load->get_special_net() != nullptr) {
        load_error = true;
        break;
      }
      loads.push_back(load);
    }
    if (load_error) {
      add_rejection(summary, i, "downstream load is missing, duplicated or not a regular-net pin");
      continue;
    }

    auto* master = design->get_layout()->get_cell_master_list()->find_cell_master(action.buffer_master_name);
    if (!is_sizable_master(master)) {
      add_rejection(summary, i, "buffer master does not exist as a standard cell");
      continue;
    }
    std::string input_pin_name;
    std::string output_pin_name;
    if (!buffer_signal_pin_names(master, true, &input_pin_name, &output_pin_name)) {
      add_rejection(summary, i, "buffer master must have exactly one signal input and output");
      continue;
    }
    const BufferMasterResult resolved_master = buffer_resolver.resolve(master);
    if (const auto* err = std::get_if<BufferValidationError>(&resolved_master); err != nullptr) {
      add_rejection(summary, i, err->reason);
      continue;
    }
    const auto& resolved_pins = std::get<ResolvedBufferMaster>(resolved_master).pins;
    input_pin_name = resolved_pins.input;
    output_pin_name = resolved_pins.output;

    if (!action.x || !action.y) {
      add_rejection(summary, i, "buffer candidate coordinates must be finite integer DBU values");
      continue;
    }
    candidates.push_back({source_net, driver_pin, std::move(loads), action.buffer_master_name, input_pin_name, output_pin_name,
                          *action.x, *action.y, action.segment_tree_depth, action.segment_parent_node_id,
                          action.segment_child_node_id, action.segment_split_ratio});
  }

  if (!summary.rejected_actions.empty()) {
    summary.message = "buffer preflight rejected one or more actions; database unchanged";
    return summary;
  }

  // Insert ancestor segments first. Descendants then resolve the upstream net
  // from their current loads, including repeaters on the same original edge.
  std::stable_sort(candidates.begin(), candidates.end(), [](const auto& lhs, const auto& rhs) {
    return std::make_tuple(lhs.source_net->get_net_name(), lhs.tree_depth, lhs.parent_id, lhs.child_id, lhs.split_ratio)
           < std::make_tuple(rhs.source_net->get_net_name(), rhs.tree_depth, rhs.parent_id, rhs.child_id, rhs.split_ratio);
  });

  struct Applied
  {
    std::string instance_name;
    idb::IdbNet* downstream_net;
    idb::IdbNet* source_net;
    idb::IdbPin* input_pin;
    idb::IdbPin* output_pin;
    std::vector<idb::IdbPin*> loads;
  };
  std::vector<Applied> applied;
  applied.reserve(candidates.size());
  std::unordered_set<idb::IdbPin*> committed_loads;
  std::vector<idb::IdbNet*> dirty_nets;
  std::unordered_set<idb::IdbNet*> dirty_net_set;
  dirty_nets.reserve(candidates.size() * 2U);
  dirty_net_set.reserve(candidates.size() * 2U);
  auto mark_dirty_net = [&](idb::IdbNet* net) {
    if (net != nullptr && dirty_net_set.insert(net).second) {
      dirty_nets.push_back(net);
    }
  };
  auto compact_dirty_nets = [&]() {
    for (auto* net : dirty_nets) {
      if (net == nullptr) {
        continue;
      }
      if (auto* io_pins = net->get_io_pins(); io_pins != nullptr) {
        auto& vec = io_pins->get_pin_list();
        std::vector<idb::IdbPin*> kept;
        std::unordered_set<idb::IdbPin*> seen;
        kept.reserve(vec.size());
        seen.reserve(vec.size());
        for (auto* pin : vec) {
          if (pin != nullptr && pin->get_net() == net && seen.insert(pin).second) {
            kept.push_back(pin);
          }
        }
        io_pins->clear_pin_refs();
        io_pins->get_pin_list() = std::move(kept);
      }
      std::vector<idb::IdbInstance*> kept_insts;
      if (auto* inst_pins = net->get_instance_pin_list(); inst_pins != nullptr) {
        auto& vec = inst_pins->get_pin_list();
        std::vector<idb::IdbPin*> kept;
        std::unordered_set<idb::IdbPin*> seen;
        kept.reserve(vec.size());
        seen.reserve(vec.size());
        kept_insts.reserve(vec.size());
        for (auto* pin : vec) {
          if (pin != nullptr && pin->get_net() == net && seen.insert(pin).second) {
            kept.push_back(pin);
            if (auto* inst = pin->get_instance(); inst != nullptr) {
              kept_insts.push_back(inst);
            }
          }
        }
        inst_pins->clear_pin_refs();
        inst_pins->get_pin_list() = std::move(kept);
      }
      if (auto* inst_list = net->get_instance_list(); inst_list != nullptr) {
        inst_list->reset(false);
        inst_list->add_instance_refs(kept_insts);
      }
    }
  };

  std::unordered_set<std::string> io_pin_names;
  if (design->get_io_pin_list() != nullptr) {
    const auto& io_pins = design->get_io_pin_list()->get_pin_list();
    io_pin_names.reserve(io_pins.size());
    for (auto* pin : io_pins) {
      if (pin != nullptr) {
        io_pin_names.insert(pin->get_pin_name());
      }
    }
  }
  uint64_t next_inst_index = 0;
  bool tried_bare_inst_prefix = false;
  auto make_unique_buffer_inst_name = [&]() {
    const std::string base_name = "buffer_coord";
    auto* inst_list = design->get_instance_list();
    if (!tried_bare_inst_prefix) {
      tried_bare_inst_prefix = true;
      if (inst_list == nullptr || inst_list->find_instance(base_name) == nullptr) {
        return base_name;
      }
    }
    for (;; ++next_inst_index) {
      std::string candidate_name = base_name + std::to_string(next_inst_index);
      if (inst_list == nullptr || inst_list->find_instance(candidate_name) == nullptr) {
        ++next_inst_index;
        return candidate_name;
      }
    }
  };
  std::unordered_map<idb::IdbNet*, std::pair<bool, uint64_t>> next_net_index;
  next_net_index.reserve(net_pin_cache.size());
  auto make_unique_buffer_net_name = [&](idb::IdbNet* source_net) {
    const std::string base_name = source_net->get_net_name() + "__buffer";
    auto& state = next_net_index[source_net];
    auto available = [&](const std::string& name) {
      return (design->get_net_list() == nullptr || design->get_net_list()->find_net(name) == nullptr)
             && !io_pin_names.contains(name)
             && (design->get_instance_list() == nullptr || design->get_instance_list()->find_instance(name) == nullptr);
    };
    if (!state.first) {
      state.first = true;
      if (available(base_name)) {
        return base_name;
      }
    }
    for (;; ++state.second) {
      std::string candidate_name = base_name + std::to_string(state.second);
      if (available(candidate_name)) {
        ++state.second;
        return candidate_name;
      }
    }
  };

  auto attach_pin_fast = [](idb::IdbPin* pin, idb::IdbNet* net) {
    if (pin->is_io_pin()) {
      auto* io_pins = net->get_io_pins();
      io_pins->get_pin_list().push_back(pin);
      io_pins->invalidate_pin_ref_index();
    } else {
      auto* inst_pins = net->get_instance_pin_list();
      inst_pins->get_pin_list().push_back(pin);
      inst_pins->invalidate_pin_ref_index();
    }
    pin->set_net(net);
    pin->set_net_name(net->get_net_name());
  };

  auto rollback = [&]() {
    bool rollback_ok = true;
    for (auto it = applied.rbegin(); it != applied.rend(); ++it) {
      if (it->downstream_net != nullptr) {
        design->disconnectAllPinsFromNet(it->downstream_net);
      }
      if (it->input_pin != nullptr) {
        it->input_pin->remove_net();
      }
      if (it->output_pin != nullptr) {
        it->output_pin->remove_net();
      }
      if (it->source_net != nullptr) {
        mark_dirty_net(it->source_net);
        for (auto* load : it->loads) {
          if (load != nullptr) {
            attach_pin_fast(load, it->source_net);
          }
        }
      }
    }
    compact_dirty_nets();
    for (auto it = applied.rbegin(); it != applied.rend(); ++it) {
      if (it->downstream_net != nullptr) {
        const std::string downstream_name = it->downstream_net->get_net_name();
        rollback_ok = design->removeNetSafe(downstream_name) && rollback_ok;
      }
      rollback_ok = design->removeInstanceSafe(it->instance_name) && rollback_ok;
    }
    return rollback_ok;
  };
  auto fail = [&](const char* applied_message, const char* failed_message) {
    const bool rollback_ok = rollback();
    summary.failed_count = 1;
    summary.message = rollback_ok ? applied_message : failed_message;
    return summary;
  };

  for (const auto& candidate : candidates) {
    if (candidate.tree_depth < 0 && std::any_of(candidate.loads.begin(), candidate.loads.end(), [&](auto* load) {
          return committed_loads.find(load) != committed_loads.end();
        })) {
      return fail("buffer load partition overlaps a prior action; journal rollback applied",
                  "buffer load partition overlaps a prior action and journal rollback failed");
    }
    auto* upstream = candidate.loads.front()->get_net();
    if (upstream == nullptr || std::any_of(candidate.loads.begin(), candidate.loads.end(), [&](auto* load) {
          return load->get_net() != upstream;
        })) {
      return fail("buffer partition spans current branches; journal rollback applied",
                  "buffer partition spans current branches and journal rollback failed");
    }
    const std::string instance_name = make_unique_buffer_inst_name();
    auto* buffer = design->createInstance(instance_name, candidate.master_name, idb::IdbInstanceType::kTiming,
                                          idb::IdbPlacementStatus::kPlaced, idb::IdbOrient::kN_R0, candidate.x, candidate.y,
                                          idb::IdbCreatePolicy::kErrorIfExists);
    if (buffer == nullptr) {
      return fail("buffer instance creation failed; journal rollback applied",
                  "buffer instance creation failed and journal rollback failed");
    }
    auto* input_pin = buffer->get_pin_by_term(candidate.input_pin_name);
    auto* output_pin = buffer->get_pin_by_term(candidate.output_pin_name);
    const std::string downstream_name = make_unique_buffer_net_name(candidate.source_net);
    auto* downstream = design->createOrFindNet(downstream_name, idb::IdbConnectType::kSignal, idb::IdbCreatePolicy::kErrorIfExists);
    if (input_pin == nullptr || output_pin == nullptr || downstream == nullptr) {
      design->removeInstanceSafe(instance_name);
      if (downstream != nullptr) {
        design->removeNetSafe(downstream_name);
      }
      return fail("buffer topology setup failed; journal rollback applied",
                  "buffer topology setup failed and journal rollback failed");
    }
    mark_dirty_net(upstream);
    mark_dirty_net(downstream);
    attach_pin_fast(input_pin, upstream);
    attach_pin_fast(output_pin, downstream);
    applied.push_back({instance_name, downstream, upstream, input_pin, output_pin, candidate.loads});
    for (auto* load : candidate.loads) {
      if (load == nullptr) {
        return fail("buffer load reconnect failed; journal rollback applied",
                    "buffer load reconnect failed and journal rollback failed");
      }
      attach_pin_fast(load, downstream);
    }
    committed_loads.insert(candidate.loads.begin(), candidate.loads.end());
  }

  compact_dirty_nets();

  bool buffer_connectivity_ok = true;
  for (auto* net : dirty_nets) {
    if (!validate_mutated_net(net)) {
      buffer_connectivity_ok = false;
      break;
    }
  }
  if (!buffer_connectivity_ok) {
    return fail("buffer topology broke IDB connectivity; journal rollback applied",
                "buffer topology broke IDB connectivity and journal rollback failed");
  }

  // Moving an output port can leave its former net in the port namespace.
  // Resolve names before rebuilding timing so all exported views agree.
  design->canonicalizeNetNames();

  summary.committed_buffer_instance_names.reserve(applied.size());
  summary.committed_downstream_net_names.reserve(applied.size());
  for (const auto& item : applied) {
    summary.committed_buffer_instance_names.push_back(item.instance_name);
    summary.committed_downstream_net_names.push_back(item.downstream_net->get_net_name());
    for (auto* load : item.loads) {
      summary.moved_load_pin_names.push_back(pin_display_name(load));
    }
  }
  summary.status = "accepted";
  summary.ok = true;
  summary.accepted_count = applied.size();
  summary.topology_mutated = true;
  summary.requires_refresh = true;
  summary.message = "buffer topology committed to native IDB; rebuild PyPlaceDB before reuse";
  return summary;
}

BufferRemovalSummary applyBufferRemovals(idm::DataManager* db, const std::vector<BufferRemovalAction>& actions)
{
  BufferRemovalSummary summary;
  if (db == nullptr || db->get_idb_design() == nullptr) {
    summary.failed_count = actions.size();
    summary.message = "native IDB is not initialized";
    return summary;
  }
  if (actions.empty()) {
    summary.status = "skipped";
    summary.ok = true;
    summary.message = "no buffer removals";
    return summary;
  }

  idb::IdbDesign* design = db->get_idb_design();
  if (design->get_instance_list() == nullptr || design->get_net_list() == nullptr || design->get_layout() == nullptr
      || design->get_layout()->get_cell_master_list() == nullptr) {
    summary.failed_count = actions.size();
    summary.message = "native IDB connectivity or cell-master database is not initialized";
    return summary;
  }

  struct Candidate
  {
    std::string instance_name;
    std::string master_name;
    std::string input_pin_name;
    std::string output_pin_name;
    std::string input_net_name;
    std::string output_net_name;
    idb::IdbInstanceType type;
    idb::IdbPlacementStatus status;
    idb::IdbOrient orient;
    int32_t x;
    int32_t y;
  };
  std::vector<Candidate> candidates;
  candidates.reserve(actions.size());
  std::unordered_set<std::string> seen_instances;
  const auto liberty_generation = db->get_liberty_generation();
  BufferMasterResolver buffer_resolver(liberty_generation);

  for (std::size_t index = 0; index < actions.size(); ++index) {
    const auto& action = actions[index];
    const int i = static_cast<int>(index);
    if (!action.invalid_reason.empty()) {
      add_rejection(summary, i, action.invalid_reason);
      continue;
    }
    if (action.action_kind != "buffer_remove") {
      add_rejection(summary, i, "action_kind must be buffer_remove");
      continue;
    }
    if (action.instance_name.empty()) {
      add_rejection(summary, i, "buffer_remove requires instance_name");
      continue;
    }
    if (!seen_instances.insert(action.instance_name).second) {
      add_rejection(summary, i, "duplicate buffer instance in removal batch");
      continue;
    }
    auto* instance = design->get_instance_list()->find_instance(action.instance_name);
    if (instance == nullptr) {
      add_rejection(summary, i, "buffer instance does not exist");
      continue;
    }
    if (instance->is_fixed()) {
      add_rejection(summary, i, "fixed instances cannot be removed");
      continue;
    }
    if (instance->is_physical()) {
      add_rejection(summary, i, "physical instances cannot be removed");
      continue;
    }
    if (instance->get_region() != nullptr) {
      add_rejection(summary, i, "region-assigned instances cannot be removed");
      continue;
    }
    auto* master = instance->get_cell_master();
    if (master == nullptr) {
      add_rejection(summary, i, "buffer instance has no cell master");
      continue;
    }
    if (!action.buffer_master_name.empty() && action.buffer_master_name != master->get_name()) {
      add_rejection(summary, i, "buffer master does not match instance");
      continue;
    }
    std::string input_pin_name;
    std::string output_pin_name;
    if (!buffer_signal_pin_names(master, true, &input_pin_name, &output_pin_name)) {
      add_rejection(summary, i, "buffer master must have exactly one signal input and output");
      continue;
    }
    const BufferMasterResult resolved_master = buffer_resolver.resolve(master);
    if (const auto* err = std::get_if<BufferValidationError>(&resolved_master); err != nullptr) {
      add_rejection(summary, i, err->reason);
      continue;
    }
    const auto& resolved_pins = std::get<ResolvedBufferMaster>(resolved_master).pins;
    input_pin_name = resolved_pins.input;
    output_pin_name = resolved_pins.output;
    auto* input_pin = instance->get_pin_by_term(input_pin_name);
    auto* output_pin = instance->get_pin_by_term(output_pin_name);
    if (input_pin == nullptr || output_pin == nullptr) {
      add_rejection(summary, i, "buffer instance pins do not match its master");
      continue;
    }
    auto* input_net = input_pin->get_net();
    auto* output_net = output_pin->get_net();
    if (input_net == nullptr || output_net == nullptr || input_net == output_net) {
      add_rejection(summary, i, "buffer input and output must be on distinct connected nets");
      continue;
    }
    if (input_net->is_clock() || input_net->is_pdn() || output_net->is_clock() || output_net->is_pdn()) {
      add_rejection(summary, i, "clock, power and ground nets cannot be un-buffered");
      continue;
    }
    if (!action.net_name.empty() && action.net_name != input_net->get_net_name()) {
      add_rejection(summary, i, "buffer input net does not match action net_name");
      continue;
    }
    if (!action.downstream_net_name.empty() && action.downstream_net_name != output_net->get_net_name()) {
      add_rejection(summary, i, "buffer output net does not match action downstream_net_name");
      continue;
    }
    if (output_net->get_driving_pin() != output_pin) {
      add_rejection(summary, i, "buffer output pin is not the downstream net driver");
      continue;
    }
    int driver_pin_count = 0;
    for (auto* pin : output_net->get_instance_pin_list()->get_pin_list()) {
      if (pin == nullptr || pin->get_term() == nullptr) {
        continue;
      }
      const auto direction = pin->get_term()->get_direction();
      if (direction == idb::IdbConnectDirection::kOutput
          || direction == idb::IdbConnectDirection::kOutputTriState
          || direction == idb::IdbConnectDirection::kInOut) {
        ++driver_pin_count;
      }
    }
    if (output_net->get_io_pins() != nullptr) {
      for (auto* io_pin : output_net->get_io_pins()->get_pin_list()) {
        if (io_pin == nullptr || io_pin->get_term() == nullptr) {
          continue;
        }
        const auto direction = io_pin->get_term()->get_direction();
        if (direction == idb::IdbConnectDirection::kInput
            || direction == idb::IdbConnectDirection::kInOut) {
          ++driver_pin_count;
        }
      }
    }
    if (driver_pin_count != 1) {
      add_rejection(summary, i, "buffer output net must have exactly one driver pin");
      continue;
    }
    auto* coordinate = instance->get_coordinate();
    if (coordinate == nullptr) {
      add_rejection(summary, i, "buffer instance has no coordinate");
      continue;
    }
    candidates.push_back({action.instance_name,
                          master->get_name(),
                          input_pin_name,
                          output_pin_name,
                          input_net->get_net_name(),
                          output_net->get_net_name(),
                          instance->get_type(),
                          instance->get_status(),
                          instance->get_orient(),
                          coordinate->get_x(),
                          coordinate->get_y()});
  }

  if (!summary.rejected_actions.empty()) {
    summary.message = "buffer removal preflight rejected one or more actions; database unchanged";
    return summary;
  }

  // Remove downstream buffers first so each upstream buffer keeps its
  // downstream net alive until its own turn.
  std::unordered_map<std::string, std::size_t> output_to_index;
  for (std::size_t index = 0; index < candidates.size(); ++index) {
    output_to_index[candidates[index].output_net_name] = index;
  }
  std::vector<int> depth(candidates.size(), -1);
  std::function<int(std::size_t)> depth_of = [&](std::size_t index) -> int {
    if (depth[index] >= 0) {
      return depth[index];
    }
    if (depth[index] == -2) {
      return -1;
    }
    depth[index] = -2;
    int upstream_depth = -1;
    auto upstream = output_to_index.find(candidates[index].input_net_name);
    if (upstream != output_to_index.end()) {
      upstream_depth = depth_of(upstream->second);
      if (upstream_depth < 0) {
        return -1;
      }
    }
    depth[index] = upstream_depth + 1;
    return depth[index];
  };
  for (std::size_t index = 0; index < candidates.size(); ++index) {
    if (depth_of(index) < 0) {
      summary.failed_count = actions.size();
      summary.message = "buffer removal dependency cycle detected; database unchanged";
      return summary;
    }
  }
  std::vector<std::size_t> order(candidates.size());
  std::iota(order.begin(), order.end(), 0);
  std::stable_sort(order.begin(), order.end(), [&](std::size_t lhs, std::size_t rhs) {
    if (depth[lhs] != depth[rhs]) {
      return depth[lhs] > depth[rhs];
    }
    return candidates[lhs].instance_name < candidates[rhs].instance_name;
  });

  struct RoutingSnapshot
  {
    std::vector<idb::IdbRegularWire*> regular;
    std::string rule_name;
    std::vector<std::pair<idb::IdbRegularWireSegment*, bool>> inherited;
    std::vector<idb::IdbSpecialWire*> special;
    std::vector<std::string> patterns;
    bool regular_section;
    bool special_section;

    void capture(idb::IdbNet* net)
    {
      regular = net->get_wire_list()->get_wire_list();
      rule_name = net->get_non_default_rule_name();
      for (auto* wire : regular) {
        for (auto* segment : wire->get_segment_list()) {
          if (segment->get_taper_rule_name().empty()) {
            inherited.emplace_back(segment, segment->is_taper());
          }
        }
      }
      special = net->get_special_wire_list()->get_wire_list();
      patterns = net->get_special_pin_patterns();
      regular_section = net->has_regular_def_section();
      special_section = net->has_special_def_section();
    }

    void restore(idb::IdbNet* net) const
    {
      net->set_non_default_rule_name(rule_name);
      net->get_wire_list()->get_wire_list().clear();
      for (auto* wire : regular) {
        net->get_wire_list()->add_wire(wire);
      }
      for (auto [segment, taper] : inherited) {
        segment->set_taper_rule_name("");
        segment->set_taper(taper);
      }
      net->get_special_wire_list()->get_wire_list() = special;
      net->clear_special_pin_patterns();
      for (const auto& pattern : patterns) {
        net->add_special_pin_pattern(pattern);
      }
      net->set_has_regular_def_section(regular_section);
      net->set_has_special_def_section(special_section);
    }
  };

  struct Removed
  {
    std::string instance_name;
    std::string master_name;
    std::string input_pin_name;
    std::string output_pin_name;
    std::string input_net_name;
    std::string output_net_name;
    idb::IdbInstanceType type;
    idb::IdbPlacementStatus status;
    idb::IdbOrient orient;
    int32_t x;
    int32_t y;
    idb::IdbConnectType input_connect_type;
    idb::IdbConnectType output_connect_type;
    std::string survivor_net_name;
    std::string removed_net_name;
    std::vector<PinRef> input_pins;
    std::vector<PinRef> output_pins;
    RoutingSnapshot input_wires;
    RoutingSnapshot output_wires;
    bool instance_removed = false;
  };
  std::vector<Removed> removed;
  auto rollback = [&]() {
    bool rollback_ok = true;
    for (auto it = removed.rbegin(); it != removed.rend(); ++it) {
      auto* input_net = design->get_net_list()->find_net(it->input_net_name);
      auto* output_net = design->get_net_list()->find_net(it->output_net_name);
      if (input_net == nullptr) {
        input_net = design->createOrFindNet(it->input_net_name, it->input_connect_type,
                                            idb::IdbCreatePolicy::kErrorIfExists);
      }
      if (output_net == nullptr) {
        output_net = design->createOrFindNet(it->output_net_name, it->output_connect_type,
                                             idb::IdbCreatePolicy::kErrorIfExists);
      }
      idb::IdbInstance* instance = design->get_instance_list()->find_instance(it->instance_name);
      if (instance == nullptr) {
        instance = design->createInstance(it->instance_name, it->master_name, it->type, it->status, it->orient,
                                          it->x, it->y, idb::IdbCreatePolicy::kErrorIfExists);
      }
      if (input_net == nullptr || output_net == nullptr || instance == nullptr || input_net == output_net) {
        rollback_ok = false;
        continue;
      }
      auto* input_pin = instance->get_pin_by_term(it->input_pin_name);
      auto* output_pin = instance->get_pin_by_term(it->output_pin_name);
      if (input_pin == nullptr || output_pin == nullptr) {
        rollback_ok = false;
        continue;
      }
      for (const auto& ref : it->input_pins) {
        auto* pin = resolve_pin(design, ref);
        if (pin == nullptr) {
          rollback_ok = false;
          continue;
        }
        rollback_ok = design->connectPinToNet(pin, input_net) && rollback_ok;
      }
      for (const auto& ref : it->output_pins) {
        auto* pin = resolve_pin(design, ref);
        if (pin == nullptr) {
          rollback_ok = false;
          continue;
        }
        rollback_ok = design->connectPinToNet(pin, output_net) && rollback_ok;
      }
      rollback_ok = design->connectPinToNet(input_pin, input_net) && rollback_ok;
      rollback_ok = design->connectPinToNet(output_pin, output_net) && rollback_ok;
      it->input_wires.restore(input_net);
      it->output_wires.restore(output_net);
    }
    return rollback_ok;
  };
  auto fail = [&](const char* applied_message, const char* failed_message) {
    const bool rollback_ok = rollback();
    summary.failed_count = 1;
    summary.message = rollback_ok ? applied_message : failed_message;
    return summary;
  };

  for (std::size_t order_index : order) {
    const auto& candidate = candidates[order_index];
    auto* instance = design->get_instance_list()->find_instance(candidate.instance_name);
    if (instance == nullptr) {
      return fail("buffer removal instance disappeared; journal rollback applied",
                  "buffer removal instance disappeared and journal rollback failed");
    }
    auto* input_pin = instance->get_pin_by_term(candidate.input_pin_name);
    auto* output_pin = instance->get_pin_by_term(candidate.output_pin_name);
    auto* input_net = input_pin == nullptr ? nullptr : input_pin->get_net();
    auto* output_net = output_pin == nullptr ? nullptr : output_pin->get_net();
    if (input_net == nullptr || output_net == nullptr || input_net == output_net) {
      return fail("buffer removal topology changed; journal rollback applied",
                  "buffer removal topology changed and journal rollback failed");
    }
    Removed record;
    record.instance_name = candidate.instance_name;
    record.master_name = candidate.master_name;
    record.input_pin_name = candidate.input_pin_name;
    record.output_pin_name = candidate.output_pin_name;
    record.input_net_name = input_net->get_net_name();
    record.output_net_name = output_net->get_net_name();
    record.type = candidate.type;
    record.status = candidate.status;
    record.orient = candidate.orient;
    record.x = candidate.x;
    record.y = candidate.y;
    record.input_connect_type = input_net->get_declared_connect_type();
    record.output_connect_type = output_net->get_declared_connect_type();
    for (auto* pin : input_net->get_instance_pin_list()->get_pin_list()) {
      if (pin != input_pin) {
        record.input_pins.push_back(make_pin_ref(pin));
      }
    }
    for (auto* pin : input_net->get_io_pins()->get_pin_list()) {
      record.input_pins.push_back(make_pin_ref(pin));
    }
    for (auto* pin : output_net->get_instance_pin_list()->get_pin_list()) {
      if (pin != output_pin) {
        record.output_pins.push_back(make_pin_ref(pin));
      }
    }
    for (auto* pin : output_net->get_io_pins()->get_pin_list()) {
      record.output_pins.push_back(make_pin_ref(pin));
    }
    record.input_wires.capture(input_net);
    record.output_wires.capture(output_net);
    // OpenROAD preserves an output-port net when it removes a buffer from an
    // ordinary input net. If both sides carry ports, keep the input side as
    // the conservative survivor, matching its feedthrough handling.
    const bool output_survives = output_net->has_io_pins() && !input_net->has_io_pins();
    auto* survivor_net = output_survives ? output_net : input_net;
    auto* removed_net = output_survives ? input_net : output_net;
    record.survivor_net_name = survivor_net->get_net_name();
    record.removed_net_name = removed_net->get_net_name();
    removed.push_back(std::move(record));
    if (!design->mergeNetInto(survivor_net->get_net_name(), removed_net->get_net_name(), true)) {
      return fail("buffer downstream net merge failed; journal rollback applied",
                  "buffer downstream net merge failed and journal rollback failed");
    }
    if (!design->removeInstanceSafe(candidate.instance_name)) {
      return fail("buffer instance removal failed; journal rollback applied",
                  "buffer instance removal failed and journal rollback failed");
    }
    removed.back().instance_removed = true;
  }

  bool removal_connectivity_ok = true;
  if (design->get_net_list() != nullptr) {
    for (const auto& item : removed) {
      auto* survivor = design->get_net_list()->find_net(item.survivor_net_name);
      if (survivor != nullptr && !validate_mutated_net(survivor)) {
        removal_connectivity_ok = false;
        break;
      }
    }
  }
  if (!removal_connectivity_ok) {
    return fail("buffer removal broke IDB connectivity; journal rollback applied",
                "buffer removal broke IDB connectivity and journal rollback failed");
  }

  design->canonicalizeNetNames();

  summary.removed_buffer_instance_names.reserve(removed.size());
  summary.removed_net_names.reserve(removed.size());
  summary.survivor_net_names.reserve(removed.size());
  summary.removed_downstream_net_names.reserve(removed.size());
  for (const auto& item : removed) {
    summary.removed_buffer_instance_names.push_back(item.instance_name);
    summary.removed_net_names.push_back(item.removed_net_name);
    summary.survivor_net_names.push_back(item.survivor_net_name);
    // Historical callers use this field as the buffer's pre-removal output net.
    summary.removed_downstream_net_names.push_back(item.output_net_name);
    for (const auto& ref : item.output_pins) {
      summary.merged_load_pin_names.push_back(pin_display_name(ref));
    }
  }
  summary.status = "accepted";
  summary.ok = true;
  summary.accepted_count = removed.size();
  summary.removed_count = removed.size();
  summary.topology_mutated = true;
  summary.requires_refresh = true;
  summary.message = "buffer removal committed to native IDB; rebuild PyPlaceDB before reuse";
  return summary;
}

}  // namespace python_interface
