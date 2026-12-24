// SPDX-License-Identifier: MulanPSL-2.0
#include <algorithm>
#include <cmath>
#include <exception>
#include <functional>
#include <json.hpp>
#include <limits>
#include <optional>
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
  // A complete global writeback is the boundary at which the next step can
  // consume the design. Frozen-GR sizing reads the DEF endpoint sequence,
  // while a reopened EDB and the live carrier read the reverse index.
  InstanceService instances(context);
  if (!_options.publish_pin_order || !global_placement || !target_mask.empty() || _carrier_pin_order.empty()) {
    instances.placeBatch(placements);
    return placements.size();
  }

  // Only reorder the current inventory. Build the high-fanout reverse maps
  // before any placement is applied so publication cannot fail halfway.
  std::vector<InstanceService::PinPermutation> permutations;
  for (const auto& [key, order] : _carrier_pin_order) {
    const DesignNetId net{key};
    if (!netlist.contains(net) || netlist.isSpecialNet(net))
      continue;
    const auto pins = netlist.instanceTerms(net);
    if (std::ranges::is_sorted(pins, {}, std::cref(order)))
      continue;
    auto& permutation = permutations.emplace_back();
    permutation.net = net;
    permutation.pins.values.assign(pins.begin(), pins.end());
    std::ranges::stable_sort(permutation.pins.values, {}, std::cref(order));
    permutation.pins.rebuildPositions();
  }
  instances.placeOrderedBatch(placements, permutations);
  // Published order supersedes the pre-split snapshot, even for already sorted nets.
  for (const auto& [key, order] : _carrier_pin_order)
    _split_orders.erase(key);
  _carrier_pin_order.clear();
  return placements.size();
}

PlaceSession::NetPinOrder::NetPinOrder(std::span<const DesignInstanceTermId> pins, const NetPinOrder* previous)
{
  rank.reserve(pins.size());
  if (previous)
    next = previous->next;
  for (const auto pin : pins) {
    if (previous) {
      if (const auto it = previous->rank.find(pin.packed()); it != previous->rank.end()) {
        rank.emplace(pin.packed(), it->second);
        continue;
      }
    }
    rank.emplace(pin.packed(), next++);
  }
}

PlaceSession::NetPinOrder& PlaceSession::stagePinOrder(PinOrders& staged, DesignNetId net) const
{
  const auto pins = _db->design().netlistStorage().instanceTerms(net);
  const auto previous = _carrier_pin_order.find(net.entity());
  const auto* carrier = previous == _carrier_pin_order.end() ? nullptr : &previous->second;
  return staged.try_emplace(net.entity(), pins, carrier).first->second;
}

void PlaceSession::publishPinOrders(PinOrders& staged, std::span<const DesignEntity> retired) noexcept
{
  // Deleted nets have no staged order. Restored sources can now take
  // ownership of the saved carrier without copying its rank map.
  for (const auto key : retired) {
    _carrier_pin_order.erase(key);
    auto split = _split_orders.extract(key);
    if (auto it = staged.find(key); it != staged.end() && !split.empty()) {
      auto& carrier = split.mapped().carrier;
      if (carrier.rank.empty())
        staged.erase(it);
      else
        it->second = std::move(carrier);
    }
  }
  // Transfer the staged map nodes without allocating after commit.
  for (const auto& [net, order] : staged)
    _carrier_pin_order.erase(net);
  _carrier_pin_order.merge(staged);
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
  PinOrders next_order, split_carriers;
  if (_options.rebuild_timing_carrier || _options.publish_pin_order) {
    const auto& netlist = _db->design().netlistStorage();
    for (const auto net : changed_nets) {
      if (netlist.isSpecialNet(net))
        continue;
      stagePinOrder(next_order, net);
      // Index the original inventory once per net. Only surviving pins can
      // change the order restored when the split is undone.
      if (const auto saved = _split_orders.find(net.entity()); saved != _split_orders.end()) {
        const auto& split = saved->second;
        split_carriers.try_emplace(net.entity(), split.pins, &split.carrier);
      }
    }
    for (const auto instance : changed_instances) {
      for (const auto pin : netlist.instanceTerms(instance)) {
        const auto net = netlist.instanceTerm(pin).net;
        if (!net)
          continue;
        auto& order = next_order.at(net.entity());
        order.rank.at(pin.packed()) = order.next++;

        if (const auto saved = split_carriers.find(net.entity()); saved != split_carriers.end()) {
          auto& restored = saved->second;
          if (auto rank = restored.rank.find(pin.packed()); rank != restored.rank.end())
            rank->second = restored.next++;
        }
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
  for (auto& [key, carrier] : split_carriers) {
    auto& split = _split_orders.find(key)->second;
    if (!split.carrier.rank.empty() || carrier.next > split.pins.size())
      split.carrier = std::move(carrier);
  }
  publishPinOrders(next_order);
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
    std::optional<std::size_t> parent;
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
    for (const auto& sink : action.sink_pins) {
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
      if (plans[parent->second].source != plan.source)
        throw std::invalid_argument("child buffer has a different source net");
      self(self, parent->second);
    }
    order.push_back(i);
    state[i] = 2;
  };
  for (std::size_t i = 0; i < plans.size(); ++i)
    visit(visit, i);
  // Simulate the partitions before mutating the netlist. Reconnecting on
  // rejection would change the reverse index order on high-fanout nets.
  {
    std::map<std::pair<std::size_t, uint64_t>, std::optional<std::size_t>> owner;
    for (const auto i : order) {
      const auto& plan = plans[i];
      for (const auto& sink : plan.sinks) {
        // A terminal starts on its original net. Only its current owner can
        // split it again, even when different spellings resolve to the same ID.
        auto& branch = owner[sink_key(sink)];
        if (branch != plan.parent)
          throw std::invalid_argument(branch ? "buffer sink partitions overlap" : "child buffer has sinks outside its parent branch");
        branch = i;
      }
    }
  }

  // Snapshot once per original source, even for sibling branches. A later
  // removal may restore order only if all original endpoints are back.
  std::map<DesignEntity, SplitOrder> splits;
  for (const auto& plan : plans) {
    const auto source = plan.source;
    if (plan.parent || _split_orders.contains(source.entity()))
      continue;
    auto [it, inserted] = splits.try_emplace(source.entity());
    if (!inserted)
      continue;
    const auto pins = netlist.instanceTerms(source);
    const auto ports = netlist.blockTerms(source);
    it->second.pins.assign(pins.begin(), pins.end());
    it->second.ports.assign(ports.begin(), ports.end());
    if (const auto previous = _carrier_pin_order.find(source.entity()); previous != _carrier_pin_order.end())
      it->second.carrier = previous->second;
  }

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
  PinOrders next_order;
  {
    const auto deferred = context.deferNotifications();
    InstanceService instances(context);
    ConnectivityService connectivity(context);
    auto reconnect = [&](const Sink& sink, DesignNetId net) { std::visit([&](auto id) { connectivity.reconnect(id, net); }, sink); };
    try {
      for (auto i : order) {
        const auto& plan = plans[i];
        const auto& action = *plan.action;
        const auto source = plan.parent ? downstream[*plan.parent] : plan.source;
        const auto instance = instances.create({.name = action.instance_name,
                                                .master = plan.master,
                                                .origin = action.position,
                                                .placement_status = DesignPlacementStatus::kPlaced,
                                                .source = DesignInstanceSource::kTiming});
        created_instances.push_back(instance);
        const auto net = connectivity.createNet({.name = action.net_name, .use = netlist.net(source).use});
        created_nets.push_back(net);
        downstream[i] = net;
        const auto input = netlist.findInstanceTerm(instance, action.input_pin);
        if (_options.rebuild_timing_carrier || _options.publish_pin_order) {
          // Capture each upstream net before the first detach, including a
          // branch created earlier in this batch. Append sibling inputs in order.
          auto& pins = stagePinOrder(next_order, source);
          pins.rank.emplace(input.packed(), pins.next++);
          for (const auto& sink : plan.sinks)
            if (const auto* pin = std::get_if<DesignInstanceTermId>(&sink))
              pins.rank.erase(pin->packed());
        }
        connectivity.connect(input, source);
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
    _split_orders.merge(splits);
    publishPinOrders(next_order);
    using D = DatabaseChangeDomain;
    context.notifyAfter(
        {.domains = D::kInstances | D::kConnectivity | D::kGeometry | D::kPinAccess, .instances = created_instances, .nets = changed_nets});
  }
  return actions.size();
}

namespace {

using Registry = DesignRegistry::registry_type;

// Sessions and observers retain generation-bearing IDs across a silent rollback.
// Reserve the exact retired IDs, then release them in reverse creation order
// with their original versions. The write guard excludes intervening allocations.
// Check the IDs returned by the services in case their allocation order changes.
void prepareRecreation(Registry& registry, DesignEntity owner, std::span<const DesignInstanceTermId> pins = {})
{
  if (registry.create(owner) != owner)
    throw std::logic_error("cannot recover retired buffer entity");
  for (const auto pin : pins)
    if (registry.create(pin.entity()) != pin.entity())
      throw std::logic_error("cannot recover retired buffer terminal");
  for (auto it = pins.rbegin(); it != pins.rend(); ++it)
    registry.destroy(it->entity(), entt::to_version(it->entity()));
  registry.destroy(owner, entt::to_version(owner));
}

// Net and blockage storage use swap-and-pop. DEF emits their dense order.
template <class Component>
void restoreSlot(Registry& registry, DesignEntity entity, std::size_t slot)
{
  auto& pool = registry.storage<Component>();
  if (pool.index(entity) != slot)
    pool.swap_elements(entity, pool.data()[slot]);
}

struct SavedConnections
{
  DesignNetId net;
  std::vector<DesignInstanceTermId> pins;
  std::vector<DesignBlockTermId> ports;

  SavedConnections(const DesignNetlistStorage& netlist, DesignNetId id) : net(id)
  {
    const auto terms = netlist.instanceTerms(id);
    const auto blocks = netlist.blockTerms(id);
    pins.assign(terms.begin(), terms.end());
    ports.assign(blocks.begin(), blocks.end());
  }

  void restore(DesignStore& design, ConnectivityService& connectivity)
  {
    auto& netlist = design.netlistStorage();
    if (std::ranges::equal(pins, netlist.instanceTerms(net)) && std::ranges::equal(ports, netlist.blockTerms(net)))
      return;
    if (!netlist.specialNetWildcard(net)) {
      connectivity.replaceNetConnections(net, pins, ports);
      return;
    }
    // Bulk replacement clears wildcard selectors. Only explicit pins can
    // have been detached from a special net, and their bindings are back.
    DesignNetInstanceTerms order;
    order.values = std::move(pins);
    order.rebuildPositions();
    design.designRegistry().registry().get<DesignNetInstanceTerms>(net.entity()) = std::move(order);
  }
};

// A group can span many removal steps. Save it once, together with the
// reverse order for every member affected by updateGroup's swap-and-pop.
struct SavedGroups
{
  std::map<DesignEntity, DesignGroup> groups;
  std::map<DesignEntity, std::vector<DesignEntity>> references;

  void preflight(const DesignConstraintStorage& constraints, DesignInstanceId id, const std::string& name)
  {
    const auto remember = [&](DesignInstanceId member) {
      const auto refs = constraints.instanceConstraints(member);
      if (!refs.empty())
        references.try_emplace(member.entity(), refs.begin(), refs.end());
    };
    remember(id);
    std::unordered_set<DesignEntity> seen;
    for (const auto entity : constraints.instanceConstraints(id)) {
      // Each forward relation removes exactly one reverse reference.
      if (!seen.insert(entity).second)
        throw std::logic_error("duplicate buffer constraint reference on " + name);
      const DesignGroupId group{entity};
      if (constraints.contains(group)) {
        const auto& value = constraints.group(group);
        if (std::ranges::count(value.instances, id) != 1)
          throw std::logic_error("invalid buffer group reference on " + name);
        if (groups.try_emplace(entity, value).second)
          for (const auto member : value.instances)
            remember(member);
      } else {
        const DesignBlockageId blockage{entity};
        if (!constraints.contains(blockage) || constraints.blockage(blockage).component != id)
          throw std::logic_error("invalid buffer blockage reference on " + name);
      }
    }
  }

  void restore(DesignStore& design)
  {
    auto& constraints = design.constraintStorage();
    for (auto& [entity, group] : groups) {
      const DesignGroupId id{entity};
      if (constraints.group(id).instances != group.instances)
        constraints.updateGroup(id, std::move(group));
    }
    auto& registry = design.designRegistry().registry();
    for (auto& [entity, refs] : references)
      registry.get<DesignInstanceConstraintReferences>(entity).values = std::move(refs);
  }
};

struct BufferRemovalUndo
{
  struct Blockage
  {
    DesignBlockageId id;
    DesignBlockage value;
    std::size_t slot;
  };

  DesignInstanceId instance;
  DesignInstance value;
  std::vector<DesignInstanceTermId> pins;
  struct Terminal
  {
    DesignInstanceTerm value;
    std::size_t slot;
  };
  std::size_t terms_slot;
  std::vector<Terminal> terms;
  DesignInstancePinAccessUpdate access;
  std::vector<Blockage> blockages;
  DesignNetId downstream;
  DesignNet net;
  std::size_t net_slot;
  std::optional<DesignNetOptions> options;
  std::optional<DesignNetAliases> aliases;
  std::vector<DesignRouteGuide> guides;
  std::vector<DesignTrackAssignmentShape> tracks;

  BufferRemovalUndo(const DesignStore& design, DesignInstanceId id, DesignNetId output)
      : instance(id), value(design.netlistStorage().instance(id)), downstream(output), net(design.netlistStorage().net(output))
  {
    const auto& registry = design.designRegistry().registry();
    const auto& netlist = design.netlistStorage();
    const auto& constraints = design.constraintStorage();
    const auto& pa = design.pinAccessStorage();
    access.instance = id;
    access.group_index = pa.instancePinAccessGroup(id);
    const auto terminals = netlist.instanceTerms(id);
    terms_slot = registry.storage<DesignInstanceTerms>()->index(id.entity());
    pins.assign(terminals.begin(), terminals.end());
    terms.reserve(pins.size());
    for (const auto pin : pins) {
      terms.push_back({netlist.instanceTerm(pin), registry.storage<DesignInstanceTerm>()->index(pin.entity())});
      const auto preferred = pa.preferredInstancePinAccess(pin);
      if (!preferred.empty())
        access.preferences.entries.push_back({pin, {preferred.begin(), preferred.end()}});
    }
    for (const auto entity : constraints.instanceConstraints(id)) {
      const DesignBlockageId blockage{entity};
      if (constraints.contains(blockage))
        blockages.push_back({blockage, constraints.blockage(blockage), registry.storage<DesignBlockage>()->index(entity)});
    }
    net_slot = registry.storage<DesignNet>()->index(output.entity());
    if (const auto* saved = netlist.netOptions(output))
      options = *saved;
    if (const auto* saved = netlist.netAliases(output))
      aliases = *saved;
    const auto routes = design.guideStorage().guides(output);
    const auto assignments = design.guideStorage().trackAssignments(output);
    guides.assign(routes.begin(), routes.end());
    tracks.assign(assignments.begin(), assignments.end());
  }

  void restore(DesignStore& design, InstanceService& instances, ConnectivityService& connectivity)
  {
    auto& registry = design.designRegistry().registry();
    const auto& netlist = design.netlistStorage();
    if (!netlist.contains(downstream)) {
      prepareRecreation(registry, downstream.entity());
      if (connectivity.createNet(std::move(net)) != downstream)
        throw std::logic_error("buffer rollback changed net identity");
      restoreSlot<DesignNet>(registry, downstream.entity(), net_slot);
      if (options)
        connectivity.setNetOptions(downstream, std::move(*options));
      if (aliases)
        connectivity.setNetAliases(downstream, std::move(*aliases));
      if (!guides.empty() || !tracks.empty())
        design.guideStorage().replaceGuideStage(downstream, std::move(guides), std::move(tracks));
    }
    if (!netlist.contains(instance)) {
      prepareRecreation(registry, instance.entity(), pins);
      if (instances.create(std::move(value)) != instance || !std::ranges::equal(netlist.instanceTerms(instance), pins))
        throw std::logic_error("buffer rollback changed instance or terminal identity");
      restoreSlot<DesignInstanceTerms>(registry, instance.entity(), terms_slot);
      // Stable terminal storage reuses the holes in reverse destruction order.
      for (std::size_t i = 0; i < pins.size(); ++i)
        restoreSlot<DesignInstanceTerm>(registry, pins[i].entity(), terms[i].slot);
    }
    for (std::size_t i = 0; i < pins.size(); ++i) {
      const auto pin = pins[i];
      const auto& term = terms[i].value;
      if (netlist.findInstanceTerm(instance, term.master_term) != pin)
        throw std::logic_error("buffer rollback changed master terminal binding");
      registry.get<DesignInstanceTerm>(pin.entity()).flags = term.flags;
      for (const auto binding : {term.net, term.special_net})
        if (binding)
          connectivity.reconnect(pin, binding);
    }
    if (access.group_index || !access.preferences.entries.empty()) {
      DesignPinAccessUpdate update;
      update.instances.push_back(std::move(access));
      design.pinAccessStorage().replacePinAccess(std::move(update));
    }
    auto& constraints = design.constraintStorage();
    for (auto it = blockages.rbegin(); it != blockages.rend(); ++it) {
      if (constraints.contains(it->id))
        continue;
      prepareRecreation(registry, it->id.entity());
      if (constraints.createBlockage(std::move(it->value)) != it->id)
        throw std::logic_error("buffer rollback changed blockage identity");
    }
    for (const auto& blockage : blockages)
      restoreSlot<DesignBlockage>(registry, blockage.id.entity(), blockage.slot);
  }
};

}  // namespace

std::size_t PlaceSession::removeBufferActions(std::span<const std::string> instance_names)
{
  if (instance_names.empty())
    return 0;
  std::lock_guard lock(_mutex);
  auto& context = _db->context();
  const auto write = context.writeGuard();
  const PhysicalDesignService physical(context);
  auto& design = _db->design();
  const auto& netlist = design.netlistStorage();
  const auto& routing = design.routingStorage();
  SavedGroups saved_groups;
  using Direction = LibraryMasterTermDirection;
  using Use = LibraryMasterTermUse;
  struct Plan
  {
    DesignInstanceId instance;
    DesignInstanceTermId input, output;
    DesignNetId upstream, downstream;
    std::optional<std::size_t> parent;
    std::size_t children = 0;
  };
  std::vector<Plan> plans;
  std::vector<DesignInstanceId> touched_instances;
  std::vector<DesignNetId> touched_nets;
  std::unordered_set<uint64_t> seen;
  std::unordered_map<uint64_t, std::size_t> drivers;
  plans.reserve(instance_names.size());
  for (const auto& name : instance_names) {
    const auto id = netlist.findInstance(name);
    if (name.empty() || !id || !seen.insert(id.packed()).second)
      throw std::invalid_argument("missing or duplicate buffer instance " + name);
    const auto& inst = netlist.instance(id);
    const auto type = physical.master(inst.master).type;
    if (inst.placement_status == DesignPlacementStatus::kFixed || inst.placement_status == DesignPlacementStatus::kCover || macro(type)
        || pad(type))
      throw std::invalid_argument("cannot remove fixed, cover, macro or pad instance " + name);

    Plan plan{.instance = id};
    for (const auto pin : netlist.instanceTerms(id)) {
      if (!netlist.contains(pin) || netlist.instanceTerm(pin).instance != id)
        throw std::logic_error("invalid buffer terminal on " + name);
      const auto& term = netlist.instanceTerm(pin);
      const auto& master = physical.masterTerm(term.master_term);
      // destroy() detaches every terminal, including supplies.
      for (const auto net : {term.net, netlist.specialNetForInstanceTerm(pin)}) {
        if (!net)
          continue;
        if (netlist.net(net).flags & DesignNetFlag::kMustJoin)
          throw std::invalid_argument("cannot remove MUSTJOIN endpoint on " + name);
        touched_nets.push_back(net);
      }
      if (master.use == Use::kPower || master.use == Use::kGround)
        continue;
      if (!term.net || netlist.isSpecialNet(term.net) || netlist.net(term.net).use == DesignSignalUse::kPower
          || netlist.net(term.net).use == DesignSignalUse::kGround)
        throw std::invalid_argument("buffer signal terminal requires a regular signal net on " + name);
      if (master.direction == Direction::kInput && !plan.input) {
        plan.input = pin;
        plan.upstream = term.net;
      } else if (master.direction == Direction::kOutput && !plan.output) {
        plan.output = pin;
        plan.downstream = term.net;
      } else {
        throw std::invalid_argument("expected one signal input and one signal output on " + name);
      }
    }
    if (!plan.input || !plan.output || plan.upstream == plan.downstream)
      throw std::invalid_argument("buffer requires distinct input and output nets on " + name);
    saved_groups.preflight(design.constraintStorage(), id, name);
    if (netlist.specialNetWildcard(plan.downstream))
      throw std::logic_error("unexpected wildcard on buffer output net on " + name);
    if (netlist.net(plan.downstream).flags & DesignNetFlag::kUnmodeledRouting)
      throw std::invalid_argument("cannot delete buffer net with unmodeled DEF routing on " + name);
    if (!routing.wireIds(plan.downstream).empty() || routing.netGeometry(plan.downstream))
      throw std::invalid_argument("cannot delete routed buffer net on " + name);
    for (const auto pin : netlist.instanceTerms(plan.downstream)) {
      if (pin == plan.output)
        continue;
      const auto& term = netlist.instanceTerm(pin);
      touched_instances.push_back(term.instance);
      const auto dir = physical.masterTerm(term.master_term).direction;
      if (dir == Direction::kOutput || dir == Direction::kOutputTriState || dir == Direction::kInOut)
        throw std::invalid_argument("another instance drives buffer output net on " + name);
    }
    for (const auto port : netlist.blockTerms(plan.downstream)) {
      const auto dir = netlist.blockTerm(port).direction;
      if (dir != DesignBlockTermDirection::kOutput)
        throw std::invalid_argument("buffer output net requires output ports on " + name);
    }
    drivers.emplace(plan.downstream.packed(), plans.size());
    plans.push_back(plan);
    touched_instances.push_back(id);
  }

  // Peel leaves first. Each buffer has at most one parent, and any cycle
  // leaves at least one child count nonzero before we touch connectivity.
  for (auto& plan : plans) {
    if (const auto parent = drivers.find(plan.upstream.packed()); parent != drivers.end()) {
      plan.parent = parent->second;
      ++plans[*plan.parent].children;
    }
  }
  std::vector<std::size_t> order;
  for (std::size_t i = 0; i < plans.size(); ++i)
    if (!plans[i].children)
      order.push_back(i);
  for (std::size_t i = 0; i < order.size(); ++i) {
    const auto parent = plans[order[i]].parent;
    if (parent && --plans[*parent].children == 0)
      order.push_back(*parent);
  }
  if (order.size() != plans.size())
    throw std::invalid_argument("buffer removal contains a cycle");
  std::ranges::sort(touched_instances, {}, [](auto id) { return id.packed(); });
  touched_instances.erase(std::unique(touched_instances.begin(), touched_instances.end()), touched_instances.end());
  std::ranges::sort(touched_nets, {}, [](auto id) { return id.packed(); });
  touched_nets.erase(std::unique(touched_nets.begin(), touched_nets.end()), touched_nets.end());

  using D = DatabaseChangeDomain;
  const DatabaseChange change{.domains = D::kInstances | D::kConnectivity | D::kGeometry | D::kPinAccess | D::kRouting | D::kConstraints,
                              .instances = touched_instances,
                              .nets = touched_nets};
  PinOrders next_order;
  std::vector<DesignEntity> retired;
  retired.reserve(touched_nets.size());
  // Save each original inventory once, including shared supplies and nets
  // between parent and child buffers. Intermediate inventories are transient.
  std::vector<SavedConnections> connections;
  connections.reserve(touched_nets.size());
  for (const auto net : touched_nets)
    connections.emplace_back(netlist, net);
  std::vector<BufferRemovalUndo> undo;
  undo.reserve(order.size());
  std::exception_ptr failure;
  {
    const auto deferred = context.deferNotifications();
    InstanceService instances(context);
    ConnectivityService connectivity(context);
    try {
      for (const auto i : order) {
        const auto& plan = plans[i];
        const auto upstream = plan.upstream;
        const auto downstream = plan.downstream;
        // Child removals have already moved their sinks here. Copy both
        // reverse lists before reconnect invalidates the borrowed spans.
        const auto pins = netlist.instanceTerms(downstream);
        const auto ports = netlist.blockTerms(downstream);
        std::vector<DesignInstanceTermId> sinks(pins.begin(), pins.end());
        std::erase(sinks, plan.output);
        const std::vector<DesignBlockTermId> outputs(ports.begin(), ports.end());
        if (_options.rebuild_timing_carrier || _options.publish_pin_order) {
          auto& ranks = stagePinOrder(next_order, upstream);
          ranks.rank.erase(plan.input.packed());
          for (const auto pin : sinks)
            ranks.rank.emplace(pin.packed(), ranks.next++);
          next_order.erase(downstream.entity());
        }
        // Include the current step even when destroy() only partly completes.
        undo.emplace_back(design, plan.instance, downstream);
        for (const auto pin : sinks)
          connectivity.reconnect(pin, upstream);
        for (const auto port : outputs)
          connectivity.reconnect(port, upstream);
        if (!instances.destroy(plan.instance) || !connectivity.deleteNet(downstream))
          throw std::logic_error("prepared buffer or net disappeared");
        retired.push_back(downstream.entity());
      }

      // Only restore a permutation, never reconnect a stale or moved endpoint.
      for (const auto net : touched_nets) {
        const auto previous = _split_orders.find(net.entity());
        if (previous == _split_orders.end() || !netlist.contains(net))
          continue;
        const auto& split = previous->second;
        if (split.pins.size() != netlist.instanceTerms(net).size() || split.ports.size() != netlist.blockTerms(net).size()
            || !std::ranges::all_of(split.pins, [&](auto pin) { return netlist.contains(pin) && netlist.instanceTerm(pin).net == net; })
            || !std::ranges::all_of(split.ports, [&](auto port) { return netlist.contains(port) && netlist.blockTerm(port).net == net; }))
          continue;
        connectivity.replaceNetConnections(net, split.pins, split.ports);
        retired.push_back(net.entity());
      }
    } catch (...) {
      const auto original = std::current_exception();
      try {
        for (auto it = undo.rbegin(); it != undo.rend(); ++it)
          it->restore(design, instances, connectivity);
        // All IDs are live again. Bulk replacement moves sinks and output
        // ports back and restores the exact pre-batch order in one pass.
        if (!undo.empty()) {
          for (auto& saved : connections)
            saved.restore(design, connectivity);
          saved_groups.restore(design);
        }
      } catch (...) {
        failure = original;
      }
      if (!failure)
        throw;
    }
  }
  if (failure) {
    // Only a failed undo can expose a partial batch to readers.
    context.notifyAfter(change);
    std::rethrow_exception(failure);
  }

  publishPinOrders(next_order, retired);
  context.notifyAfter(change);
  return instance_names.size();
}

}  // namespace eccdb
