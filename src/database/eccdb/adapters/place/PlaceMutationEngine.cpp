// SPDX-License-Identifier: MulanPSL-2.0
#include <algorithm>
#include <cmath>
#include <json.hpp>
#include <limits>
#include <set>
#include <stdexcept>
#include <unordered_set>

#include "PlaceSession.h"
#include "Sha256.h"
#include "connectivity/ConnectivityService.h"
#include "geometry/PhysicalDesignService.h"
#include "instance/InstanceService.h"
#include "session/ChipSession.h"

namespace eccdb {
namespace {

int32_t coordinate(double value, bool global_placement)
{
  const double rounded = global_placement ? std::trunc(value) : std::round(value);
  if (!std::isfinite(rounded) || rounded < std::numeric_limits<int32_t>::min() || rounded > std::numeric_limits<int32_t>::max())
    throw std::invalid_argument("placement coordinate is outside int32 DBU range");
  return static_cast<int32_t>(rounded);
}

int32_t count(const PlaceTable& table, const char* column)
{
  return std::get<int32_t>(table.scalars.at(column));
}

}  // namespace

std::size_t PlaceSession::applyPlacement(std::span<const double> x, std::span<const double> y, const std::string& orient_mode,
                                         std::span<const uint8_t> target_mask)
{
  const bool global_placement = orient_mode == "global";
  if (!global_placement && orient_mode != "row" && orient_mode != "preserve" && orient_mode != "macro")
    throw std::invalid_argument("placement orientation mode must be global, row, preserve or macro");
  std::lock_guard lock(_mutex);
  auto& context = _db->context();
  const auto revision = context.revision();
  const auto table = physicalTableLocked();
  const auto write = context.writeGuard();
  if (revision != context.revision())
    throw std::runtime_error("database changed while preparing placement");
  const auto movable
      = static_cast<std::size_t>(count(*table, "num_nodes") - count(*table, "num_terminals") - count(*table, "num_terminal_NIs"));
  if (x.size() != y.size() || x.size() < movable || x.size() > _node_to_instance.size()
      || (!target_mask.empty() && target_mask.size() != x.size()))
    throw std::invalid_argument("placement arrays do not match session node count");
  auto& netlist = _db->design().netlistStorage();
  const auto& macros = std::get<std::vector<uint8_t>>(table->columns.at("macro_writeback_candidate").data);
  std::vector<InstancePlacement> placements;
  placements.reserve(movable);
  for (std::size_t i = 0; i < movable; ++i) {
    if ((!target_mask.empty() && !target_mask[i]) || (orient_mode == "macro" && !macros[i]))
      continue;
    const auto instance = _node_to_instance[i];
    const auto& inst = netlist.instance(instance);
    if (inst.placement_status == DesignPlacementStatus::kCover)
      continue;
    const bool row_cell = !_movable_blocks_and_pads.contains(instance.packed());
    if (global_placement && row_cell && _rows.empty())
      continue;
    const bool haloed = inst.flags & DesignInstanceFlag::kHasHalo;
    const Point position{coordinate(x[i] + (haloed ? inst.halo.left : 0), global_placement),
                         coordinate(y[i] + (haloed ? inst.halo.bottom : 0), global_placement)};
    auto orient = inst.orientation;
    if (row_cell && !_rows.empty() && (orient_mode == "row" || global_placement)) {
      // Early routing consumes snapshots before legalization. Use the first
      // row at or above the integer Y, without snapping the cell to that row.
      const auto y_key = std::min(position.y, _rows.back().first);
      const auto row = std::lower_bound(_rows.begin(), _rows.end(), y_key, [](const auto& entry, int32_t y) { return entry.first < y; });
      if (global_placement || row->first == position.y)
        orient = row->second;
    }
    placements.push_back({instance, position, orient, DesignPlacementStatus::kPlaced});
  }
  InstanceService(context).placeBatch(placements);
  return placements.size();
}

std::size_t PlaceSession::applySizing(std::span<const int32_t> nodes, std::span<const std::string> masters)
{
  if (nodes.size() != masters.size())
    throw std::invalid_argument("sizing nodes and masters have different lengths");
  std::lock_guard lock(_mutex);
  auto& context = _db->context();
  const auto revision = context.revision();
  const auto table = physicalTableLocked();
  const auto write = context.writeGuard();
  std::vector<DesignInstanceId> changed_instances;
  std::vector<DesignNetId> changed_nets;
  if (revision != context.revision())
    throw std::runtime_error("database changed while preparing sizing");
  const auto movable = count(*table, "num_nodes") - count(*table, "num_terminals") - count(*table, "num_terminal_NIs");
  const PhysicalDesignService physical(context);
  struct Change
  {
    DesignInstanceId instance;
    LibraryCellMasterId previous;
    LibraryCellMasterId target;
  };
  std::vector<Change> changes;
  std::unordered_set<int32_t> seen;
  for (std::size_t i = 0; i < nodes.size(); ++i) {
    const auto node = nodes[i];
    if (node < 0 || node >= movable || !seen.insert(node).second)
      throw std::invalid_argument("sizing node must be a unique movable instance");
    const auto id = _node_to_instance[node];
    const auto previous = _db->design().netlistStorage().instance(id).master;
    const auto target = physical.library().cellMasterStorage().findCellMaster(masters[i]);
    if (!target)
      throw std::invalid_argument("unknown sizing master " + masters[i]);
    if (target == previous)
      continue;
    const auto& replacement = physical.master(target);
    const auto& source = physical.master(previous);
    if (replacement.width == 0 || source.height != replacement.height || source.type != replacement.type
        || source.terms.size() != replacement.terms.size())
      throw std::invalid_argument("incompatible sizing master " + masters[i]);
    for (auto term : replacement.terms) {
      const auto& to = physical.masterTerm(term);
      const auto* from_ref = physical.design().netlistStorage().findInstanceTermData(id, to.name);
      if (!from_ref)
        throw std::invalid_argument("incompatible sizing terminal " + to.name);
      const auto& from = physical.masterTerm(from_ref->master_term);
      if (from.direction != to.direction || from.use != to.use)
        throw std::invalid_argument("incompatible sizing terminal " + to.name);
      if (from_ref->net)
        changed_nets.push_back(from_ref->net);
      if (from_ref->special_net)
        changed_nets.push_back(from_ref->special_net);
    }
    changed_instances.push_back(id);
    changes.push_back({id, previous, target});
  }
  if (changes.empty())
    return nodes.size();
  std::ranges::sort(changed_nets, {}, [](auto id) { return id.packed(); });
  changed_nets.erase(std::unique(changed_nets.begin(), changed_nets.end()), changed_nets.end());

  // Stage the view change before touching the database. Preserve the old
  // master order even if the replacement declares its terminals differently.
  decltype(_carrier_pin_order) next_order;
  if (_options.rebuild_timing_carrier) {
    const auto& netlist = _db->design().netlistStorage();
    for (const auto net : changed_nets) {
      if (netlist.isSpecialNet(net))
        continue;
      const auto previous = _carrier_pin_order.find(net.packed());
      auto& order = next_order[net.packed()];
      const auto pins = netlist.instanceTerms(net);
      order.rank.reserve(pins.size());
      if (previous != _carrier_pin_order.end())
        order.next = previous->second.next;
      for (const auto pin : pins) {
        if (previous != _carrier_pin_order.end()) {
          const auto& ranks = previous->second.rank;
          if (const auto it = ranks.find(pin.packed()); it != ranks.end()) {
            order.rank.emplace(pin.packed(), it->second);
            continue;
          }
        }
        order.rank.emplace(pin.packed(), order.next++);
      }
    }
    for (const auto instance : changed_instances) {
      for (const auto pin : netlist.instanceTerms(instance)) {
        const auto net = netlist.instanceTerm(pin).net;
        if (!net)
          continue;
        auto& order = next_order.at(net.packed());
        order.rank.at(pin.packed()) = order.next++;
      }
    }
  }

  if (_sizing_revision != revision) {
    _sizing_instances.clear();
    _sizing_base_revision = revision;
  }
  _sizing_instances.reserve(_sizing_instances.size() + changed_instances.size());

  {
    const auto deferred = context.deferNotifications();
    InstanceService instances(context);
    std::size_t applied = 0;
    try {
      for (const auto& change : changes) {
        instances.swapMasterCompatible(change.instance, change.target);
        ++applied;
      }
    } catch (...) {
      while (applied > 0) {
        const auto& change = changes[--applied];
        instances.swapMasterCompatible(change.instance, change.previous);
      }
      throw;
    }
  }
  // Transferring the staged map nodes needs no allocation after commit.
  for (const auto& [net, order] : next_order)
    _carrier_pin_order.erase(net);
  _carrier_pin_order.merge(next_order);
  using D = DatabaseChangeDomain;
  context.notifyAfter({.domains = D::kInstances | D::kGeometry | D::kPinAccess, .instances = changed_instances, .nets = changed_nets});
  _sizing_revision = context.revision();
  _sizing_instances.insert(_sizing_instances.end(), changed_instances.begin(), changed_instances.end());
  return nodes.size();
}

std::string PlaceSession::bufferActionDigest(std::span<const PlaceBufferAction> actions)
{
  auto json = nlohmann::json::array();
  for (const auto& a : actions) {
    json.push_back({a.action_id, a.parent_action_id, a.source_net, a.instance_name, a.net_name, a.master, a.input_pin, a.output_pin,
                    a.sink_pins, a.position.x, a.position.y});
  }
  Sha256 hash;
  hash.update(json.dump(-1, ' ', true));
  return hash.finish();
}

std::size_t PlaceSession::applyBufferActions(std::span<const PlaceBufferAction> actions, const std::string& digest)
{
  if (digest != bufferActionDigest(actions))
    throw std::invalid_argument("buffer action digest mismatch");
  std::lock_guard lock(_mutex);
  auto& context = _db->context();
  const auto write = context.writeGuard();
  const PhysicalDesignService physical(context);
  auto& netlist = _db->design().netlistStorage();
  using Sink = std::variant<DesignInstanceTermId, DesignBlockTermId>;
  const auto sink_key = [](const Sink& sink) { return std::pair{sink.index(), std::visit([](auto id) { return id.packed(); }, sink)}; };
  struct Plan
  {
    const PlaceBufferAction* action;
    DesignNetId source;
    LibraryCellMasterId master;
    std::vector<Sink> sinks;
    std::vector<Sink> sorted_sinks;
    int parent = -1;
  };
  std::vector<Plan> plans;
  std::set<std::string> instance_names, net_names;
  std::map<std::string, std::size_t> ids;
  for (const auto& action : actions) {
    const auto net = netlist.findRegularNet(action.source_net);
    const auto master = physical.library().cellMasterStorage().findCellMaster(action.master);
    if (action.action_id.empty() || !ids.emplace(action.action_id, plans.size()).second || !net
        || (netlist.net(net).flags & DesignNetFlag::kMustJoin) || !master || action.sink_pins.empty() || action.instance_name.empty()
        || !instance_names.insert(action.instance_name).second || netlist.findInstance(action.instance_name) || action.net_name.empty()
        || !net_names.insert(action.net_name).second || netlist.findRegularNet(action.net_name)
        || netlist.findSpecialNet(action.net_name))
      throw std::invalid_argument("invalid buffer action " + action.action_id);
    const auto input = physical.library().masterTermStorage().findMasterTerm(master, action.input_pin);
    const auto output = physical.library().masterTermStorage().findMasterTerm(master, action.output_pin);
    if (!input || !output || physical.masterTerm(input).direction != LibraryMasterTermDirection::kInput
        || physical.masterTerm(output).direction != LibraryMasterTermDirection::kOutput)
      throw std::invalid_argument("invalid buffer input or output terminal");
    Plan plan{&action, net, master, {}, {}};
    std::set<std::string> sinks;
    for (const auto& sink : action.sink_pins) {
      if (!sinks.insert(sink).second)
        throw std::invalid_argument("duplicate buffer sink " + sink);
      if (const auto id = netlist.findBlockTerm(sink);
          id && netlist.blockTerm(id).net == net && netlist.blockTerm(id).direction == DesignBlockTermDirection::kOutput) {
        plan.sinks.emplace_back(id);
        continue;
      }
      const auto separator = sink.find_last_of(":/");
      if (separator == std::string::npos)
        throw std::invalid_argument("unknown buffer sink " + sink);
      const auto inst = netlist.findInstance(sink.substr(0, separator));
      const auto terminal = inst ? netlist.findInstanceTerm(inst, sink.substr(separator + 1)) : DesignInstanceTermId{};
      if (!terminal || physical.instanceTerm(terminal).net != net
          || physical.masterTerm(physical.instanceTerm(terminal).master_term).direction != LibraryMasterTermDirection::kInput)
        throw std::invalid_argument("buffer sink is outside its source net " + sink);
      plan.sinks.emplace_back(terminal);
    }
    plans.push_back(std::move(plan));
  }
  std::vector<std::size_t> order;
  std::vector<uint8_t> state(plans.size());
  auto visit = [&](auto&& self, std::size_t i) -> void {
    if (state[i] == 1)
      throw std::invalid_argument("buffer action ancestry contains a cycle");
    if (state[i] == 2)
      return;
    state[i] = 1;
    auto& plan = plans[i];
    if (!plan.action->parent_action_id.empty()) {
      const auto parent = ids.find(plan.action->parent_action_id);
      if (parent == ids.end())
        throw std::invalid_argument("unknown parent buffer action");
      plan.parent = parent->second;
      auto& upstream = plans[parent->second];
      if (upstream.sorted_sinks.empty()) {
        upstream.sorted_sinks = upstream.sinks;
        std::ranges::sort(upstream.sorted_sinks, {}, sink_key);
      }
      if (upstream.source != plan.source || !std::ranges::all_of(plan.sinks, [&](const auto& sink) {
            return std::ranges::binary_search(upstream.sorted_sinks, sink_key(sink), {}, sink_key);
          }))
        throw std::invalid_argument("child buffer has sinks outside its parent branch");
      self(self, parent->second);
    }
    order.push_back(i);
    state[i] = 2;
  };
  for (std::size_t i = 0; i < plans.size(); ++i)
    visit(visit, i);
  for (auto& plan : plans)
    std::vector<Sink>{}.swap(plan.sorted_sinks);

  std::vector<DesignInstanceId> created_instances;
  std::vector<DesignNetId> created_nets, changed_nets;
  std::vector<DesignNetId> downstream(plans.size());
  std::vector<std::pair<Sink, DesignNetId>> moved;
  created_instances.reserve(plans.size());
  created_nets.reserve(plans.size());
  changed_nets.reserve(plans.size() * 2);
  std::size_t sink_count = 0;
  for (const auto& plan : plans)
    sink_count += plan.sinks.size();
  moved.reserve(sink_count);
  {
    const auto deferred = context.deferNotifications();
    InstanceService instances(context);
    ConnectivityService connectivity(context);
    auto reconnect = [&](const Sink& sink, DesignNetId net) { std::visit([&](auto id) { connectivity.reconnect(id, net); }, sink); };
    try {
      for (auto i : order) {
        const auto& plan = plans[i];
        const auto& action = *plan.action;
        const auto source = plan.parent < 0 ? plan.source : downstream[plan.parent];
        for (const auto& sink : plan.sinks) {
          const auto net = std::visit(
              [&](auto id) -> DesignNetId {
                using T = decltype(id);
                if constexpr (std::is_same_v<T, DesignInstanceTermId>)
                  return netlist.instanceTerm(id).net;
                else
                  return netlist.blockTerm(id).net;
              },
              sink);
          if (net != source)
            throw std::invalid_argument("buffer sink partitions overlap");
        }
        const auto instance = instances.create({.name = action.instance_name,
                                                .master = plan.master,
                                                .origin = action.position,
                                                .placement_status = DesignPlacementStatus::kPlaced,
                                                .source = DesignInstanceSource::kTiming});
        created_instances.push_back(instance);
        const auto net = connectivity.createNet({.name = action.net_name, .use = netlist.net(source).use});
        created_nets.push_back(net);
        downstream[i] = net;
        connectivity.connect(netlist.findInstanceTerm(instance, action.input_pin), source);
        connectivity.connect(netlist.findInstanceTerm(instance, action.output_pin), net);
        for (const auto& sink : plan.sinks) {
          reconnect(sink, net);
          moved.emplace_back(sink, source);
        }
        changed_nets.push_back(source);
        changed_nets.push_back(net);
      }
    } catch (...) {
      for (auto it = moved.rbegin(); it != moved.rend(); ++it)
        reconnect(it->first, it->second);
      for (auto it = created_instances.rbegin(); it != created_instances.rend(); ++it)
        static_cast<void>(instances.destroy(*it));
      for (auto it = created_nets.rbegin(); it != created_nets.rend(); ++it)
        static_cast<void>(connectivity.deleteNet(*it));
      throw;
    }
  }
  if (!actions.empty()) {
    using D = DatabaseChangeDomain;
    context.notifyAfter(
        {.domains = D::kInstances | D::kConnectivity | D::kGeometry | D::kPinAccess, .instances = created_instances, .nets = changed_nets});
  }
  return actions.size();
}

}  // namespace eccdb
