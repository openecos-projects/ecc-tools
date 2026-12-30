// SPDX-License-Identifier: MulanPSL-2.0
#include <algorithm>
#include <cmath>
#include <set>
#include <stdexcept>
#include <string_view>
#include <utility>

#include "network/Network.hpp"
#include "sdc/Sdc.hpp"

namespace ista {
namespace {
// Constraint installation precedes graph construction. Check structural reachability
// from retained master roots without borrowing stale propagated clock states.
bool masterReachesSource(const Network& network, const TimingClock& master, const std::string& source, const Sdc& constraints)
{
  const auto targets = network.isHierarchyPin(source) ? network.hierarchyDrivers(source) : std::vector<std::string>{source};
  auto pending = master.get_source_list();
  std::set<std::string> visited;
  for (size_t i = 0; i < pending.size(); ++i) {
    const auto name = pending[i];
    if (!visited.insert(name).second)
      continue;
    // Resolve the incoming edge before applying the generated clock's own
    // output boundary. Other roots at the source are handled by resolveMaster.
    if (std::find(targets.begin(), targets.end(), name) != targets.end())
      return true;
    if (!constraints.clockAllowsPin(master.get_clock_name(), master.get_source_list(), name))
      continue;
    const auto found = network.pins().find(name);
    if (found == network.pins().end())
      continue;
    const auto& pin = found->second;
    const auto direction = pin.get_direction();
    const bool drives = direction == PinDirection::kInout || direction == (pin.get_is_port() ? PinDirection::kInput : PinDirection::kOutput);
    if (drives) {
      const auto net = network.nets().find(pin.get_net_name(network.strings()));
      if (net != network.nets().end())
        for (const auto& load_name : net->second.get_pin_name_list()) {
          const auto load = network.pins().find(load_name);
          if (load == network.pins().end() || load->second.get_net_name(network.strings()) != pin.get_net_name(network.strings()))
            continue;
          if (!constraints.clockAllowsNetArc(network, master.get_clock_name(), name, load_name))
            continue;
          const auto& value = load->second;
          if (value.get_direction() == PinDirection::kInout || value.get_direction() == (value.get_is_port() ? PinDirection::kOutput : PinDirection::kInput))
            pending.push_back(load_name);
        }
    }
    if (!pin.get_is_port() && direction != PinDirection::kOutput) {
      const auto cell = network.instances().find(pin.get_instance_name(network.strings()));
      if (cell == network.instances().end() || (cell->second.get_is_sequential() && !cell->second.isClockPin(name)))
        continue;
      for (const auto& output_name : cell->second.get_pin_name_list()) {
        const auto output = network.pins().find(output_name);
        if (output != network.pins().end() && output->second.get_direction() != PinDirection::kInput)
          pending.push_back(output_name);
      }
    }
  }
  return false;
}

// Keep the requested binding in the definition and the resolved identity on
// TimingClock. An inferred binding must be reconsidered when roots change.
std::string resolveMaster(const Sdc& constraints, const Network& network, const std::string& name, const GeneratedClockDefinition& definition)
{
  const auto& clocks = constraints.get_clock_map();
  const auto& source = definition.master_source;
  const auto is_root = [&](const TimingClock& clock) {
    const auto& objects = clock.get_source_objects();
    return std::find(objects.begin(), objects.end(), source) != objects.end();
  };
  if (definition.master_clock) {
    const auto it = clocks.find(*definition.master_clock);
    if (it == clocks.end())
      throw std::invalid_argument("generated clock master does not exist");
    const auto& master = it->second;
    if (master.isVirtual())
      throw std::invalid_argument("virtual clock cannot drive generated clock: " + name);
    // Hierarchical crossings require the propagation graph. Unbound objects
    // may also be declared before the design is loaded.
    if (!is_root(master) && network.pins().contains(source) && !network.isHierarchyPin(source)) {
      const bool replaced = std::any_of(clocks.begin(), clocks.end(), [&](const auto& entry) { return entry.first != name && is_root(entry.second); });
      if (replaced || !masterReachesSource(network, master, source, constraints))
        throw std::invalid_argument("specified master does not reach source '" + source + "'");
    }
    return it->first;
  }

  std::string selected;
  const auto select = [&](const std::string& candidate) {
    if (!selected.empty())
      throw std::invalid_argument("ambiguous master; specify -master_clock");
    selected = candidate;
  };
  for (const auto& [candidate, clock] : clocks)
    if (candidate != name && is_root(clock))
      select(candidate);
  if (selected.empty()) {
    for (const auto& [candidate, clock] : clocks)
      if (candidate != name && masterReachesSource(network, clock, source, constraints))
        select(candidate);
  }
  if (selected.empty())
    throw std::invalid_argument("no master clock reaches source '" + source + "'");
  return selected;
}

TimingClock evaluateGeneratedClock(const std::map<std::string, TimingClock>& clocks, const std::string& name, const std::string& master_name,
                                   GeneratedClockDefinition definition, const std::string& comment)
{
  if (name.empty() || !clocks.contains(master_name)) {
    throw std::invalid_argument("generated clock master does not exist");
  }
  std::set<std::string> ancestors{name};
  for (std::string ancestor = master_name; !ancestor.empty();) {
    if (!ancestors.insert(ancestor).second) {
      throw std::invalid_argument("generated clock dependency cycle");
    }
    if (!clocks.contains(ancestor))
      throw std::invalid_argument("generated clock master does not exist: " + ancestor);
    ancestor = clocks.at(ancestor).get_master_clock_name();
  }
  const TimingClock& master = clocks.at(master_name);
  double master_period = master.get_period();
  std::vector<double> master_edges;
  for (size_t index = 0; index < master.edgeCount(); ++index)
    master_edges.push_back(master.edge(index).time);
  const auto invertWaveform = [](std::vector<double>& waveform, double period) {
    const double first = waveform.front();
    const double offset = first >= period ? period : 0.0;
    for (size_t i = 0; i + 1 < waveform.size(); ++i)
      waveform[i] = waveform[i + 1] - offset;
    waveform.back() = first - offset + period;
  };
  if (definition.preinvert)
    invertWaveform(master_edges, master_period);
  if (definition.invert && definition.preinvert) {
    throw std::invalid_argument("-invert and -preinvert are mutually exclusive");
  }
  const int transformations = definition.divide_by.has_value() + definition.multiply_by.has_value() + definition.edges.has_value();
  if (transformations > 1) {
    throw std::invalid_argument("generated clock transformations are mutually exclusive");
  }
  const bool combinational = definition.combinational;
  if (transformations == 0 && !combinational) {
    throw std::invalid_argument("create_generated_clock requires -divide_by, -multiply_by, -edges, or -combinational");
  }
  if (combinational && definition.divide_by.has_value() && *definition.divide_by != 1.0) {
    throw std::invalid_argument("create_generated_clock -combinational only accepts -divide_by 1");
  }
  if (definition.invert && definition.edges.has_value()) {
    throw std::invalid_argument("create_generated_clock -invert cannot be used with -edges");
  }
  double period = master_period;
  std::vector<double> waveform = master_edges;
  for (const auto& [option, factor_value] : {std::pair{"-divide_by", definition.divide_by}, std::pair{"-multiply_by", definition.multiply_by}}) {
    if (!factor_value)
      continue;
    const double factor = *factor_value;
    if (!std::isfinite(factor) || factor < 1 || factor != std::floor(factor))
      throw std::invalid_argument("generated clock factor must be a positive integer");
    if (std::string_view(option) == "-multiply_by") {
      period /= factor;
      for (double& value : waveform)
        value /= factor;
    } else {
      period *= factor;
      const bool power_of_two = std::floor(std::log2(factor)) == std::log2(factor);
      if (factor > 1 && power_of_two) {
        for (size_t i = 0; i < waveform.size(); i += 2) {
          const double next = i + 2 < waveform.size() ? master_edges[i + 2] : master_edges.front() + master_period;
          waveform[i] = master_edges.front() + (master_edges[i] - master_edges.front()) * factor;
          waveform[i + 1] = waveform[i] + (next - master_edges[i]) * factor / 2;
        }
      } else
        for (double& value : waveform)
          value *= factor;
    }
  }
  if (definition.edges.has_value()) {
    const std::vector<double> edges = *definition.edges;
    const std::vector<double> shifts = definition.edge_shifts.has_value() ? *definition.edge_shifts : std::vector<double>(edges.size(), 0.0);
    if (edges.size() < 3 || edges.size() % 2 == 0 || shifts.size() != edges.size()) {
      throw std::invalid_argument("-edges requires an odd number of at least three values and matching -edge_shift");
    }
    std::vector<double> times;
    for (std::size_t i = 0; i < edges.size(); ++i) {
      if (!std::isfinite(edges[i]) || edges[i] < 1 || edges[i] != std::floor(edges[i]) || (i && edges[i] < edges[i - 1])) {
        throw std::invalid_argument("-edges requires nondecreasing positive integers");
      }
      const double index = edges[i] - 1;
      times.push_back(std::floor(index / master_edges.size()) * master_period + master_edges[static_cast<size_t>(std::fmod(index, master_edges.size()))]
                      + shifts[i]);
    }
    period = times.back() - times.front();
    waveform.assign(times.begin(), times.end() - 1);
  } else if (definition.edge_shifts.has_value()) {
    throw std::invalid_argument("-edge_shift requires -edges");
  }
  if (definition.duty_cycle.has_value()) {
    const double duty = *definition.duty_cycle;
    if (!definition.multiply_by.has_value() || !std::isfinite(duty) || duty <= 0 || duty >= 100) {
      throw std::invalid_argument("-duty_cycle requires -multiply_by and a percentage between 0 and 100");
    }
    for (size_t i = 0; i < waveform.size(); i += 2) {
      const double next = i + 2 < waveform.size() ? waveform[i + 2] : waveform.front() + period;
      waveform[i + 1] = waveform[i] + (next - waveform[i]) * duty / 100;
    }
  }
  if (definition.invert)
    invertWaveform(waveform, period);
  if (!std::isfinite(period) || period <= 0 || waveform.back() >= waveform.front() + period)
    throw std::invalid_argument("invalid generated clock waveform");
  for (size_t i = 0; i < waveform.size(); ++i)
    if (!std::isfinite(waveform[i]) || (i && waveform[i] <= waveform[i - 1]))
      throw std::invalid_argument("invalid generated clock waveform");
  TimingClock generated;
  generated.set_clock_name(name);
  generated.set_master_clock_name(master_name);
  generated.set_master_source(definition.master_source);
  generated.set_source_objects(definition.targets);
  generated.set_source_kinds(definition.target_kinds);
  generated.set_generated_clock_definition(std::move(definition));
  generated.set_period(period);
  generated.set_waveform(std::move(waveform));
  generated.set_comment(comment);
  return generated;
}
}  // namespace

TimingClock Sdc::makeGeneratedClock(const Network& network, const std::string& name, GeneratedClockDefinition definition, const std::string& comment) const
{
  const auto master = resolveMaster(*this, network, name, definition);
  return evaluateGeneratedClock(_clock_map, name, master, std::move(definition), comment);
}

void Sdc::defineClock(const Network& network, TimingClock clock, const std::vector<std::string>& sources, bool add)
{
  const std::string name = clock.get_clock_name();
  setClockSources(network, clock, sources);
  // Connectivity and boundary checks must see the proposed clock map.
  // Keep the live constraints untouched until every dependency is valid.
  Sdc candidate;
  auto& updated = candidate._clock_map;
  updated = _clock_map;
  if (const auto previous = updated.find(name); previous != updated.end())
    clock.copyAnnotations(previous->second);
  if (!add && !sources.empty()) {
    for (auto iter = updated.begin(); iter != updated.end();) {
      auto& [other_name, other] = *iter;
      if (other_name == name || other.get_source_objects().empty()) {
        ++iter;
        continue;
      }
      auto remaining = other.get_source_objects();
      std::erase_if(remaining, [&](const auto& source) { return std::find(sources.begin(), sources.end(), source) != sources.end(); });
      if (remaining.empty())
        iter = updated.erase(iter);
      else {
        setClockSources(network, other, remaining);
        ++iter;
      }
    }
  }
  updated[name] = std::move(clock);
  std::map<std::string, std::vector<std::string>> children;
  std::vector<std::string> ready;
  for (auto& [id, value] : updated) {
    if (!value.get_is_generated()) {
      ready.push_back(id);
      continue;
    }
    if (!value.get_generated_clock_definition())
      throw std::invalid_argument("missing generated clock definition: " + id);
    value.set_master_clock_name(resolveMaster(candidate, network, id, *value.get_generated_clock_definition()));
    children[value.get_master_clock_name()].push_back(id);
  }
  for (size_t index = 0; index < ready.size(); ++index) {
    for (const auto& child : children[ready[index]]) {
      auto& previous = updated.at(child);
      auto refreshed
          = evaluateGeneratedClock(updated, child, previous.get_master_clock_name(), *previous.get_generated_clock_definition(), previous.get_comment());
      refreshed.copyAnnotations(previous);
      setClockSources(network, refreshed, previous.get_source_objects());
      previous = std::move(refreshed);
      ready.push_back(child);
    }
  }
  if (ready.size() != updated.size())
    throw std::invalid_argument("generated clock dependency cycle");
  std::vector<std::string> removed;
  for (const auto& [id, value] : _clock_map)
    if (!updated.contains(id))
      removed.push_back(id);
  if (removed.empty())
    _clock_map.swap(updated);
  else {
    // Clock deletion also changes consumers. Stage the whole affected SDC
    // transaction so selectors never refer to an already deleted clock.
    Sdc staged = *this;
    staged._clock_map = std::move(updated);
    for (const auto& id : removed)
      staged.removeClockReferences(id);
    *this = std::move(staged);
  }
}

void Sdc::removeClockReferences(const std::string& name)
{
  for (auto it = _clock_uncertainty_list.begin(); it != _clock_uncertainty_list.end();) {
    auto from = it->get_from_clocks(), to = it->get_to_clocks();
    const bool from_empty = from.erase(name) && from.empty();
    const bool to_empty = to.erase(name) && to.empty();
    if (from_empty || to_empty)
      it = _clock_uncertainty_list.erase(it);  // An empty explicit set is not a wildcard.
    else {
      it->set_from_clocks(std::move(from));
      it->set_to_clocks(std::move(to));
      ++it;
    }
  }
  const ExceptionObject clock{ExceptionObjectType::kClock, name};
  for (auto it = _path_exception_list.begin(); it != _path_exception_list.end();) {
    auto from = it->get_from_objects(), to = it->get_to_objects();
    bool invalid = (from.erase(clock) && from.empty()) || (to.erase(clock) && to.empty());
    // Older models can contain clock objects in a through stage. Dropping
    // the whole stage would silently widen the exception.
    auto through = it->get_through_list();
    for (auto& stage : through) {
      if (!stage.get_objects().contains(clock))
        continue;
      auto objects = stage.get_objects();
      objects.erase(clock);
      if (objects.empty()) {
        invalid = true;
        break;
      }
      stage.set_objects(objects);
    }
    if (invalid) {
      it = _path_exception_list.erase(it);
      continue;
    }
    it->set_from_objects(from);
    it->set_to_objects(to);
    it->set_through_list(through);
    ++it;
  }
  for (auto it = _clock_group_list.begin(); it != _clock_group_list.end();) {
    auto groups = it->get_groups();
    for (auto& group : groups)
      group.erase(name);
    std::erase_if(groups, [](const auto& group) { return group.empty(); });
    // One group means cut against all other clocks. Do not create that meaning
    // by deleting one side of a previously explicit two-group relationship.
    if (groups.empty() || (it->get_groups().size() > 1 && groups.size() < 2))
      it = _clock_group_list.erase(it);
    else {
      it->set_groups(groups);
      ++it;
    }
  }
  for (auto& [pin, constraint] : _port_constraint_map)
    constraint.removeClock(name);
  for (auto& [pin, selectors] : _clock_pin_constraints)
    selectors.erase(name);
  std::erase_if(_port_constraint_map, [](const auto& entry) { return entry.second.empty(); });
  std::erase_if(_clock_pin_constraints, [](const auto& entry) { return entry.second.empty(); });
  _electrical_limits.removeClock(name);
}
}  // namespace ista
