// SPDX-License-Identifier: MulanPSL-2.0
#include "ObjectCatalog.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <queue>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace ista::sdc {
namespace {

std::string directionName(PinDirection direction)
{
  switch (direction) {
    case PinDirection::kInput:
      return "in";
    case PinDirection::kOutput:
      return "out";
    case PinDirection::kInout:
      return "inout";
    default:
      return "internal";
  }
}

std::string leafName(const std::string& name)
{
  const std::size_t separator = name.find_last_of("/:");
  return separator == std::string::npos ? name : name.substr(separator + 1);
}

std::vector<std::string> splitPath(const std::string& name)
{
  std::vector<std::string> path;
  std::size_t begin = 0;
  do {
    const auto end = name.find('/', begin);
    path.push_back(name.substr(begin, end == std::string::npos ? end : end - begin));
    if (end == std::string::npos)
      break;
    begin = end + 1;
  } while (true);
  return path;
}

using CellPathMap = std::unordered_map<std::string, std::vector<std::string>>;

CellPathMap buildCellPaths(const Network& network)
{
  std::map<std::string, const HierarchyPin*> unique;
  for (const auto& [name, pin] : network.hierarchyPins())
    unique.try_emplace(pin.instance, &pin);
  std::vector<const HierarchyPin*> scopes;
  scopes.reserve(unique.size());
  for (const auto& [name, pin] : unique)
    scopes.push_back(pin);
  std::sort(scopes.begin(), scopes.end(),
            [](const auto* a, const auto* b) { return std::tie(a->leaf_begin, a->depth, a->instance) < std::tie(b->leaf_begin, b->depth, b->instance); });
  CellPathMap paths;
  paths.reserve(network.instances().size() + scopes.size() + 1);
  std::vector<const HierarchyPin*> ancestors;
  for (const auto* scope : scopes) {
    while (!ancestors.empty() && (ancestors.back()->depth >= scope->depth || ancestors.back()->leaf_end < scope->leaf_end))
      ancestors.pop_back();
    auto& path = paths[scope->instance];
    const std::string parent = ancestors.empty() ? "" : ancestors.back()->instance;
    if (!parent.empty())
      path = paths.at(parent);
    const auto local = parent.empty() ? scope->instance : scope->instance.substr(parent.size() + 1);
    const int parent_depth = ancestors.empty() ? 0 : ancestors.back()->depth;
    if (scope->depth > parent_depth + 1) {
      // Modules with no ports have no boundary record. Preserve their named
      // scopes between the known ancestors, as in networks without metadata.
      const auto missing = splitPath(local);
      path.insert(path.end(), missing.begin(), missing.end());
    } else
      path.push_back(local);
    ancestors.push_back(scope);
  }
  std::vector<std::pair<std::size_t, std::string>> leaves;
  leaves.reserve(network.hierarchyIndices().size());
  for (const auto& [name, index] : network.hierarchyIndices())
    leaves.emplace_back(index, name);
  std::sort(leaves.begin(), leaves.end());
  std::priority_queue<std::pair<int, std::size_t>> active;
  std::size_t next = 0;
  for (const auto& [index, name] : leaves) {
    while (next < scopes.size() && scopes[next]->leaf_begin <= index) {
      active.emplace(scopes[next]->depth, next);
      ++next;
    }
    while (!active.empty() && scopes[active.top().second]->leaf_end <= index)
      active.pop();
    auto& path = paths[name];
    const std::string parent = active.empty() ? "" : scopes[active.top().second]->instance;
    if (!parent.empty())
      path = paths.at(parent);
    path.push_back(parent.empty() ? name : name.substr(parent.size() + 1));
  }
  // Networks supplied without an elaboration plan have only textual names.
  for (const auto& [name, instance] : network.instances())
    if (!paths.contains(name))
      paths.emplace(name, splitPath(name));
  return paths;
}

struct NetworkSignature
{
  std::uint64_t revision = 0;
  std::size_t strings_size = 0;
  std::string name;
  std::size_t pin_count = 0;
  std::string first_pin;
  std::string last_pin;
  std::size_t instance_count = 0;
  std::string first_instance;
  std::string last_instance;
  std::size_t net_count = 0;
  std::string first_net;
  std::string last_net;
  std::size_t hier_pin_count = 0;
  std::string first_hier_pin;
  std::string last_hier_pin;
  std::size_t hier_index_count = 0;
  std::size_t net_segment_count = 0;
  std::string first_net_segment;
  std::string last_net_segment;

  bool operator==(const NetworkSignature&) const = default;
};

struct LibertySignature
{
  std::size_t lib_name_count = 0;
  std::string first_lib;
  std::string last_lib;
  std::size_t cell_count = 0;
  std::string first_cell;
  std::string last_cell;
  std::size_t total_ports = 0;

  bool operator==(const LibertySignature&) const = default;
};

template <typename Map>
void recordMapBounds(const Map& values, std::size_t& count, std::string& first, std::string& last)
{
  count = values.size();
  if (!values.empty()) {
    first = values.begin()->first;
    last = values.rbegin()->first;
  }
}

NetworkSignature makeNetworkSignature(const Network& network)
{
  NetworkSignature sig;
  sig.revision = network.revision();
  sig.strings_size = network.strings().size();
  sig.name = network.name();
  recordMapBounds(network.pins(), sig.pin_count, sig.first_pin, sig.last_pin);
  recordMapBounds(network.instances(), sig.instance_count, sig.first_instance, sig.last_instance);
  recordMapBounds(network.nets(), sig.net_count, sig.first_net, sig.last_net);
  recordMapBounds(network.hierarchyPins(), sig.hier_pin_count, sig.first_hier_pin, sig.last_hier_pin);
  sig.hier_index_count = network.hierarchyIndices().size();
  recordMapBounds(network.netSegments(), sig.net_segment_count, sig.first_net_segment, sig.last_net_segment);
  return sig;
}

LibertySignature makeLibertySignature(const LibertyLibrary& library)
{
  LibertySignature sig;
  const auto& names = library.get_library_name_list();
  sig.lib_name_count = names.size();
  if (!names.empty()) {
    sig.first_lib = names.front();
    sig.last_lib = names.back();
  }
  const auto& cells = library.get_cell_map();
  recordMapBounds(cells, sig.cell_count, sig.first_cell, sig.last_cell);
  for (const auto& [cell_name, cell] : cells)
    sig.total_ports += cell.get_port_map().size();
  return sig;
}

struct CatalogCache
{
  std::optional<NetworkSignature> network_sig;
  std::optional<LibertySignature> liberty_sig;

  bool has_cell_paths = false;
  CellPathMap cell_paths;
  bool has_hierarchy_cells = false;
  std::set<std::string> hierarchy_cells_ordered;
  std::unordered_set<std::string> hierarchy_cells_lookup;

  std::optional<std::vector<CatalogEntry>> design;
  std::optional<std::vector<CatalogEntry>> ports;
  std::optional<std::vector<CatalogEntry>> pins;
  std::optional<std::vector<CatalogEntry>> cells;
  std::optional<std::vector<CatalogEntry>> nets;

  std::optional<std::vector<CatalogEntry>> libraries;
  std::optional<std::vector<CatalogEntry>> lib_cells;
  std::optional<std::vector<CatalogEntry>> lib_pins;

  std::uint64_t build_count = 0;

  void syncNetwork(const Network& network)
  {
    auto sig = makeNetworkSignature(network);
    if (network_sig && *network_sig == sig)
      return;
    network_sig = std::move(sig);
    has_cell_paths = false;
    cell_paths.clear();
    has_hierarchy_cells = false;
    hierarchy_cells_ordered.clear();
    hierarchy_cells_lookup.clear();
    design.reset();
    ports.reset();
    pins.reset();
    cells.reset();
    nets.reset();
  }

  void syncLiberty(const LibertyLibrary& library)
  {
    auto sig = makeLibertySignature(library);
    if (liberty_sig && *liberty_sig == sig)
      return;
    liberty_sig = std::move(sig);
    libraries.reset();
    lib_cells.reset();
    lib_pins.reset();
  }

  const CellPathMap& ensureCellPaths(const Network& network)
  {
    if (!has_cell_paths) {
      cell_paths = buildCellPaths(network);
      has_cell_paths = true;
    }
    return cell_paths;
  }

  void ensureHierarchyCells(const Network& network)
  {
    if (has_hierarchy_cells)
      return;
    hierarchy_cells_ordered = network.hierarchyCells();
    hierarchy_cells_lookup.clear();
    hierarchy_cells_lookup.reserve(hierarchy_cells_ordered.size());
    for (const auto& cell : hierarchy_cells_ordered)
      hierarchy_cells_lookup.insert(cell);
    has_hierarchy_cells = true;
  }
};

CatalogCache& getCache(const Database& database)
{
  auto& slot = database.queryCache().storage();
  if (!slot)
    slot = std::make_shared<CatalogCache>();
  return *std::static_pointer_cast<CatalogCache>(slot);
}

CatalogEntry makeEntry(std::string object_name, std::string display, QueryObjectType kind, bool is_hierarchy = false)
{
  CatalogEntry entry;
  entry.object_name = std::move(object_name);
  entry.leaf_name = leafName(display);
  entry.display_name = std::move(display);
  entry.kind = kind;
  entry.is_hierarchy = is_hierarchy;
  return entry;
}

const std::vector<CatalogEntry>& cachedDesign(CatalogCache& cache, const Network& network)
{
  cache.syncNetwork(network);
  if (!cache.design) {
    ++cache.build_count;
    std::vector<CatalogEntry> entries;
    if (!network.name().empty())
      entries.push_back(makeEntry(network.name(), network.name(), QueryObjectType::kDesign));
    cache.design = std::move(entries);
  }
  return *cache.design;
}

const std::vector<CatalogEntry>& cachedLibraries(CatalogCache& cache, const LibertyLibrary& library)
{
  cache.syncLiberty(library);
  if (!cache.libraries) {
    ++cache.build_count;
    std::set<std::string> names(library.get_library_name_list().begin(), library.get_library_name_list().end());
    for (const auto& [cell_name, cell] : library.get_cell_map())
      names.insert(cell.get_library_name());
    std::vector<CatalogEntry> entries;
    entries.reserve(names.size());
    for (const std::string& name : names)
      entries.push_back(makeEntry(name, name, QueryObjectType::kLibrary));
    cache.libraries = std::move(entries);
  }
  return *cache.libraries;
}

const std::vector<CatalogEntry>& cachedLibCells(CatalogCache& cache, const LibertyLibrary& library)
{
  cache.syncLiberty(library);
  if (!cache.lib_cells) {
    ++cache.build_count;
    std::vector<CatalogEntry> entries;
    entries.reserve(library.get_cell_map().size());
    for (const auto& [cell_name, cell] : library.get_cell_map()) {
      const std::string& lib_name = cell.get_library_name();
      std::string full_name = lib_name + "/" + cell_name;
      auto entry = makeEntry(full_name, full_name, QueryObjectType::kLibCell);
      entry.aux_pos = static_cast<std::uint32_t>(lib_name.size() + 1);
      entries.push_back(std::move(entry));
    }
    cache.lib_cells = std::move(entries);
  }
  return *cache.lib_cells;
}

const std::vector<CatalogEntry>& cachedLibPins(CatalogCache& cache, const LibertyLibrary& library)
{
  cache.syncLiberty(library);
  if (!cache.lib_pins) {
    ++cache.build_count;
    std::size_t total = 0;
    for (const auto& [cell_name, cell] : library.get_cell_map())
      total += cell.get_port_map().size();
    std::vector<CatalogEntry> entries;
    entries.reserve(total);
    for (const auto& [cell_name, cell] : library.get_cell_map()) {
      const std::string& lib_name = cell.get_library_name();
      for (const auto& [pin_name, pin] : cell.get_port_map()) {
        std::string full_name = lib_name + "/" + cell_name + "/" + pin_name;
        auto entry = makeEntry(full_name, full_name, QueryObjectType::kLibPin);
        entry.extra_names.push_back(cell_name + "/" + pin_name);
        entry.aux_pos = static_cast<std::uint32_t>(cell_name.size() + 1);
        entries.push_back(std::move(entry));
      }
    }
    cache.lib_pins = std::move(entries);
  }
  return *cache.lib_pins;
}

const std::vector<CatalogEntry>& cachedPorts(CatalogCache& cache, const Network& network)
{
  cache.syncNetwork(network);
  if (!cache.ports) {
    ++cache.build_count;
    std::vector<CatalogEntry> entries;
    for (const auto& [name, pin] : network.pins()) {
      if (!pin.get_is_port())
        continue;
      entries.push_back(makeEntry(name, name, QueryObjectType::kPort));
    }
    cache.ports = std::move(entries);
  }
  return *cache.ports;
}

const std::vector<CatalogEntry>& cachedPins(CatalogCache& cache, const Network& network)
{
  cache.syncNetwork(network);
  if (!cache.pins) {
    ++cache.build_count;
    const auto& paths = cache.ensureCellPaths(network);
    const auto& strings = network.strings();
    std::vector<CatalogEntry> entries;
    entries.reserve(network.pins().size() + network.hierarchyPins().size());
    for (const auto& [name, pin] : network.pins()) {
      if (pin.get_is_port())
        continue;
      const std::string& instance_name = pin.get_instance_name(strings);
      const std::string& pin_name = pin.get_pin_name(strings);
      std::string display = instance_name + "/" + pin_name;
      auto entry = makeEntry(name, std::move(display), QueryObjectType::kPin, false);
      if (const auto found = paths.find(instance_name); found != paths.end() && !found->second.empty()) {
        entry.match_path = found->second;
        entry.match_path.back() += "/" + pin_name;
        entry.pin_merged = true;
      } else {
        entry.match_path.push_back(pin_name);
      }
      entry.leaf_name = pin_name;
      entries.push_back(std::move(entry));
    }
    for (const auto& [name, pin] : network.hierarchyPins()) {
      auto entry = makeEntry(name, pin.instance + "/" + pin.port, QueryObjectType::kPin, true);
      if (const auto found = paths.find(pin.instance); found != paths.end() && !found->second.empty()) {
        entry.match_path = found->second;
        entry.match_path.back() += "/" + pin.port;
        entry.pin_merged = true;
      } else {
        entry.match_path.push_back(pin.port);
      }
      entry.leaf_name = pin.port;
      entries.push_back(std::move(entry));
    }
    cache.pins = std::move(entries);
  }
  return *cache.pins;
}

const std::vector<CatalogEntry>& cachedCells(CatalogCache& cache, const Network& network)
{
  cache.syncNetwork(network);
  if (!cache.cells) {
    ++cache.build_count;
    cache.ensureHierarchyCells(network);
    const auto& paths = cache.ensureCellPaths(network);
    std::vector<CatalogEntry> entries;
    entries.reserve(cache.hierarchy_cells_ordered.size() + network.instances().size());
    for (const auto& name : cache.hierarchy_cells_ordered) {
      auto entry = makeEntry(name, name, QueryObjectType::kCell, true);
      if (const auto found = paths.find(name); found != paths.end() && !found->second.empty()) {
        entry.match_path = found->second;
        entry.leaf_name = entry.match_path.back();
      }
      entries.push_back(std::move(entry));
    }
    for (const auto& [name, instance] : network.instances()) {
      auto entry = makeEntry(name, name, QueryObjectType::kCell, false);
      if (const auto found = paths.find(name); found != paths.end() && !found->second.empty()) {
        entry.match_path = found->second;
        entry.leaf_name = entry.match_path.back();
      }
      entries.push_back(std::move(entry));
    }
    cache.cells = std::move(entries);
  }
  return *cache.cells;
}

const std::vector<CatalogEntry>& cachedNets(CatalogCache& cache, const Network& network)
{
  cache.syncNetwork(network);
  if (!cache.nets) {
    ++cache.build_count;
    std::vector<CatalogEntry> entries;
    if (!network.netSegments().empty()) {
      const auto& paths = cache.ensureCellPaths(network);
      entries.reserve(network.netSegments().size());
      for (const auto& [name, segment] : network.netSegments()) {
        auto entry = makeEntry(name, name, QueryObjectType::kNet);
        if (!segment.scope.empty()) {
          const auto owner = segment.scope.substr(0, segment.scope.size() - 1);
          if (const auto found = paths.find(owner); found != paths.end())
            entry.match_path = found->second;
          else
            entry.match_path = splitPath(owner);
        }
        // The declared local identifier may itself contain '/'. Its spelling
        // must not introduce another hierarchy level.
        entry.match_path.push_back(segment.name.substr(segment.scope.size()));
        entry.leaf_name = entry.match_path.back();
        entries.push_back(std::move(entry));
      }
    } else {
      const auto& strings = network.strings();
      std::unordered_set<std::string_view> port_nets;
      for (const auto& [pin_name, pin] : network.pins()) {
        if (pin.get_is_port()) {
          const auto& net_name = pin.get_net_name(strings);
          if (!net_name.empty() && pin_name != net_name)
            port_nets.insert(net_name);
        }
      }
      entries.reserve(network.nets().size());
      for (const auto& [name, net] : network.nets()) {
        auto entry = makeEntry(name, name, QueryObjectType::kNet);
        // Flattening can choose an inner segment as the physical net name.
        // Top-level port declarations still name the same connected net in SDC.
        if (port_nets.contains(name)) {
          for (const auto& pin_name : net.get_pin_name_list()) {
            const auto pin = network.pins().find(pin_name);
            if (pin != network.pins().end() && pin->second.get_is_port() && pin->second.get_net_name(strings) == name && pin_name != name)
              entry.extra_names.push_back(pin_name);
          }
        }
        entries.push_back(std::move(entry));
      }
    }
    cache.nets = std::move(entries);
  }
  return *cache.nets;
}

bool visitEntries(const std::vector<CatalogEntry>& entries, const std::function<bool(const CatalogEntry&)>& visitor)
{
  for (const auto& entry : entries)
    if (!visitor(entry))
      return false;
  return true;
}

bool visitLiveClocks(const Database& database, const std::function<bool(const CatalogEntry&)>& visitor)
{
  for (const auto& [name, clock] : database.sdc().get_clock_map()) {
    const auto entry = makeEntry(name, name, QueryObjectType::kClock);
    if (!visitor(entry))
      return false;
  }
  return true;
}

}  // namespace

std::string_view objectClassName(QueryObjectType type)
{
  switch (type) {
    case QueryObjectType::kDesign:
      return "design";
    case QueryObjectType::kPort:
      return "port";
    case QueryObjectType::kPin:
      return "pin";
    case QueryObjectType::kCell:
      return "cell";
    case QueryObjectType::kNet:
      return "net";
    case QueryObjectType::kClock:
      return "clock";
    case QueryObjectType::kLibrary:
      return "library";
    case QueryObjectType::kLibCell:
      return "lib_cell";
    case QueryObjectType::kLibPin:
      return "lib_pin";
    case QueryObjectType::kAny:
      return "";
  }
  return "";
}

std::optional<std::string> objectAttribute(const Database& database, const CatalogEntry& entry, std::string_view attribute)
{
  if (attribute == "name")
    return entry.leaf_name;
  if (attribute == "full_name")
    return entry.display_name;
  if (attribute == "object_class")
    return std::string(objectClassName(entry.kind));

  const auto& network = database.network();
  const auto& library = database.liberty();
  const auto& strings = database.strings();
  switch (entry.kind) {
    case QueryObjectType::kDesign:
    case QueryObjectType::kLibrary:
    case QueryObjectType::kAny:
      return std::nullopt;
    case QueryObjectType::kLibCell: {
      const std::string cell_name = entry.object_name.substr(entry.aux_pos);
      const auto found = library.get_cell_map().find(cell_name);
      if (found == library.get_cell_map().end())
        return std::nullopt;
      if (attribute == "area")
        return std::to_string(found->second.get_area());
      if (attribute == "is_sequential")
        return found->second.get_is_sequential() ? "true" : "false";
      return std::nullopt;
    }
    case QueryObjectType::kLibPin: {
      if (entry.extra_names.empty() || entry.aux_pos == 0)
        return std::nullopt;
      const std::string& cell_pin = entry.extra_names.front();
      const std::string cell_name = cell_pin.substr(0, entry.aux_pos - 1);
      const std::string pin_name = cell_pin.substr(entry.aux_pos);
      const auto cell = library.get_cell_map().find(cell_name);
      if (cell == library.get_cell_map().end())
        return std::nullopt;
      const auto port = cell->second.get_port_map().find(pin_name);
      if (port == cell->second.get_port_map().end())
        return std::nullopt;
      if (attribute == "direction") {
        const auto& p = port->second;
        return p.get_is_input() && p.get_is_output() ? "inout" : p.get_is_input() ? "in" : p.get_is_output() ? "out" : "internal";
      }
      if (attribute == "is_clock_pin")
        return port->second.get_is_clock() ? "true" : "false";
      return std::nullopt;
    }
    case QueryObjectType::kClock: {
      const auto found = database.sdc().get_clock_map().find(entry.object_name);
      if (found == database.sdc().get_clock_map().end())
        return std::nullopt;
      if (attribute == "period")
        return std::to_string(found->second.get_period());
      if (attribute == "is_generated")
        return found->second.get_is_generated() ? "true" : "false";
      if (attribute == "is_propagated")
        return found->second.get_is_propagated() ? "true" : "false";
      return std::nullopt;
    }
    case QueryObjectType::kPort: {
      if (attribute == "is_port")
        return "true";
      if (attribute == "direction") {
        const auto found = network.pins().find(entry.object_name);
        if (found != network.pins().end())
          return directionName(found->second.get_direction());
      }
      return std::nullopt;
    }
    case QueryObjectType::kPin: {
      if (attribute == "is_port")
        return "false";
      if (entry.is_hierarchy) {
        if (attribute == "is_hierarchical")
          return "true";
        const auto found = network.hierarchyPins().find(entry.object_name);
        if (found == network.hierarchyPins().end())
          return std::nullopt;
        if (attribute == "direction")
          return directionName(found->second.direction);
        if (attribute == "pin_name")
          return found->second.port;
        return std::nullopt;
      }
      const auto found = network.pins().find(entry.object_name);
      if (found == network.pins().end())
        return std::nullopt;
      if (attribute == "direction")
        return directionName(found->second.get_direction());
      if (attribute == "pin_name")
        return found->second.get_pin_name(strings);
      if (attribute == "ref_name") {
        const auto inst = network.instances().find(found->second.get_instance_name(strings));
        if (inst != network.instances().end())
          return inst->second.get_cell_name();
      }
      return std::nullopt;
    }
    case QueryObjectType::kCell: {
      if (entry.is_hierarchy) {
        if (attribute == "is_hierarchical")
          return "true";
        if (attribute == "is_sequential")
          return "false";
        return std::nullopt;
      }
      if (attribute == "is_hierarchical")
        return "false";
      const auto found = network.instances().find(entry.object_name);
      if (found == network.instances().end())
        return std::nullopt;
      if (attribute == "ref_name")
        return found->second.get_cell_name();
      if (attribute == "is_sequential")
        return found->second.get_is_sequential() ? "true" : "false";
      if (attribute == "is_clock_gating_cell")
        return found->second.get_is_clock_gating() ? "true" : "false";
      return std::nullopt;
    }
    case QueryObjectType::kNet: {
      if (attribute != "fanout")
        return std::nullopt;
      if (!network.netSegments().empty()) {
        const auto seg = network.netSegments().find(entry.object_name);
        if (seg == network.netSegments().end())
          return "0";
        const auto physical = network.nets().find(seg->second.physical_net);
        return std::to_string(physical == network.nets().end() ? 0 : physical->second.get_load_pin_list().size());
      }
      const auto net = network.nets().find(entry.object_name);
      return std::to_string(net == network.nets().end() ? 0 : net->second.get_load_pin_list().size());
    }
  }
  return std::nullopt;
}

std::map<std::string, std::string> objectAttributes(const Database& database, const CatalogEntry& entry)
{
  std::map<std::string, std::string> attributes;
  attributes["name"] = entry.leaf_name;
  attributes["full_name"] = entry.display_name;
  attributes["object_class"] = std::string(objectClassName(entry.kind));
  const auto add_if = [&](std::string_view key) {
    if (auto value = objectAttribute(database, entry, key))
      attributes.emplace(std::string(key), std::move(*value));
  };
  switch (entry.kind) {
    case QueryObjectType::kLibCell:
      add_if("area");
      add_if("is_sequential");
      break;
    case QueryObjectType::kLibPin:
      add_if("direction");
      add_if("is_clock_pin");
      break;
    case QueryObjectType::kClock:
      add_if("period");
      add_if("is_generated");
      add_if("is_propagated");
      break;
    case QueryObjectType::kPort:
      add_if("direction");
      add_if("is_port");
      break;
    case QueryObjectType::kPin:
      add_if("direction");
      add_if("is_port");
      if (entry.is_hierarchy)
        add_if("is_hierarchical");
      add_if("pin_name");
      if (!entry.is_hierarchy)
        add_if("ref_name");
      break;
    case QueryObjectType::kCell:
      if (!entry.is_hierarchy)
        add_if("ref_name");
      add_if("is_hierarchical");
      add_if("is_sequential");
      if (!entry.is_hierarchy)
        add_if("is_clock_gating_cell");
      break;
    case QueryObjectType::kNet:
      add_if("fanout");
      break;
    case QueryObjectType::kDesign:
    case QueryObjectType::kLibrary:
    case QueryObjectType::kAny:
      break;
  }
  return attributes;
}

void forEachCatalogEntry(Database& database, QueryObjectType type, const std::function<bool(const CatalogEntry&)>& visitor)
{
  auto& cache = getCache(database);
  const auto& network = database.network();
  const auto& library = database.liberty();
  switch (type) {
    case QueryObjectType::kDesign:
      visitEntries(cachedDesign(cache, network), visitor);
      return;
    case QueryObjectType::kLibrary:
      visitEntries(cachedLibraries(cache, library), visitor);
      return;
    case QueryObjectType::kLibCell:
      visitEntries(cachedLibCells(cache, library), visitor);
      return;
    case QueryObjectType::kLibPin:
      visitEntries(cachedLibPins(cache, library), visitor);
      return;
    case QueryObjectType::kClock:
      visitLiveClocks(database, visitor);
      return;
    case QueryObjectType::kPort:
      visitEntries(cachedPorts(cache, network), visitor);
      return;
    case QueryObjectType::kPin:
      visitEntries(cachedPins(cache, network), visitor);
      return;
    case QueryObjectType::kCell:
      visitEntries(cachedCells(cache, network), visitor);
      return;
    case QueryObjectType::kNet:
      visitEntries(cachedNets(cache, network), visitor);
      return;
    case QueryObjectType::kAny:
      if (!visitEntries(cachedLibraries(cache, library), visitor))
        return;
      if (!visitEntries(cachedLibCells(cache, library), visitor))
        return;
      if (!visitEntries(cachedLibPins(cache, library), visitor))
        return;
      if (!visitLiveClocks(database, visitor))
        return;
      if (!visitEntries(cachedPorts(cache, network), visitor))
        return;
      if (!visitEntries(cachedPins(cache, network), visitor))
        return;
      if (!visitEntries(cachedCells(cache, network), visitor))
        return;
      visitEntries(cachedNets(cache, network), visitor);
      return;
  }
}

bool hasHierarchyCell(Database& database, const std::string& name)
{
  const auto& network = database.network();
  if (!network.hasHierarchyPins())
    return false;
  auto& cache = getCache(database);
  cache.syncNetwork(network);
  cache.ensureHierarchyCells(network);
  return cache.hierarchy_cells_lookup.contains(name);
}

std::uint64_t catalogBuildCount(const Database& database)
{
  const auto& slot = database.queryCache().storage();
  if (!slot)
    return 0;
  return std::static_pointer_cast<CatalogCache>(slot)->build_count;
}

std::vector<ObjectMatch> collectObjectMatches(Database& database, QueryObjectType type)
{
  std::vector<ObjectMatch> matches;
  forEachCatalogEntry(database, type, [&](const CatalogEntry& entry) {
    ObjectMatch match;
    match.object_name = entry.object_name;
    match.names = {entry.object_name, entry.display_name, entry.leaf_name};
    match.names.insert(match.names.end(), entry.extra_names.begin(), entry.extra_names.end());
    match.path = entry.match_path;
    if (entry.pin_merged && !match.path.empty()) {
      const auto& last = match.path.back();
      const std::size_t suffix = entry.leaf_name.size() + 1;
      if (last.size() >= suffix) {
        match.path.back().resize(last.size() - suffix);
        match.path.push_back(entry.leaf_name);
      }
    }
    match.attributes = objectAttributes(database, entry);
    matches.push_back(std::move(match));
    return true;
  });
  return matches;
}

QueryObjectType getObjectType(Database& database, const std::string& name)
{
  if (database.network().hierarchyPins().contains(name))
    return QueryObjectType::kPin;
  const auto pin = database.network().pins().find(name);
  if (pin != database.network().pins().end())
    return pin->second.get_is_port() ? QueryObjectType::kPort : QueryObjectType::kPin;
  if (database.sdc().get_clock_map().contains(name))
    return QueryObjectType::kClock;
  if (database.network().instances().contains(name) || hasHierarchyCell(database, name))
    return QueryObjectType::kCell;
  if (database.network().hasNet(name))
    return QueryObjectType::kNet;
  for (auto& [cell_name, cell] : database.liberty().get_cell_map()) {
    const std::string lib_cell = cell.get_library_name() + "/" + cell_name;
    if (name == lib_cell)
      return QueryObjectType::kLibCell;
    if (name.rfind(lib_cell + "/", 0) == 0)
      return QueryObjectType::kLibPin;
  }
  if (std::find(database.liberty().get_library_name_list().begin(), database.liberty().get_library_name_list().end(), name)
      != database.liberty().get_library_name_list().end())
    return QueryObjectType::kLibrary;
  return QueryObjectType::kAny;
}
std::set<std::string> collectRelatedObjects(Database& database, const std::vector<std::string>& object_names, QueryObjectType target,
                                            QueryObjectType source_type, bool leaf)
{
  std::set<std::string> result;
  const auto& network = database.network();
  auto addPinNets = [&](const std::string& name) {
    if (network.netSegments().empty()) {
      if (network.isHierarchyPin(name))
        result.insert(network.checkedHierarchyPin(name).net);
      else if (!network.pins().at(name).get_net_name(database.strings()).empty())
        result.insert(network.pins().at(name).get_net_name(database.strings()));
      return;
    }
    for (const auto& net : network.pinNets(name)) {
      const auto& segment = network.netSegment(net);
      // A boundary pin belongs to its enclosing design when queried from top.
      if (network.isHierarchyPin(name) && segment.scope == network.checkedHierarchyPin(name).instance + "/")
        continue;
      result.insert(net);
    }
  };
  for (const std::string& object_name : object_names) {
    const QueryObjectType source = source_type == QueryObjectType::kAny ? getObjectType(database, object_name) : source_type;
    if (source == target)
      result.insert(object_name);
    if (source == QueryObjectType::kPin && database.network().hierarchyPins().contains(object_name)) {
      const auto& pin = database.network().checkedHierarchyPin(object_name);
      if (target == QueryObjectType::kNet)
        addPinNets(object_name);
      if (target == QueryObjectType::kClock) {
        for (const auto& [name, clock] : database.sdc().get_clock_map()) {
          const auto& sources = clock.get_source_objects();
          if (std::find(sources.begin(), sources.end(), object_name) != sources.end())
            result.insert(name);
        }
      }
      if (target == QueryObjectType::kCell)
        result.insert(pin.instance);
      continue;  // Hierarchical modules have no physical cell/library object.
    }
    if (source == QueryObjectType::kCell && !database.network().instances().contains(object_name)) {
      for (const auto& [name, pin] : database.network().hierarchyPins())
        if (pin.instance == object_name) {
          if (target == QueryObjectType::kPin)
            result.insert(name);
          if (target == QueryObjectType::kNet && !pin.net.empty())
            addPinNets(name);
        }
      continue;
    }
    if (source == QueryObjectType::kCell && target == QueryObjectType::kLibCell) {
      Instance& instance = database.network().instances().at(object_name);
      auto cell = database.liberty().get_cell_map().find(instance.get_cell_name());
      if (cell != database.liberty().get_cell_map().end())
        result.insert(cell->second.get_library_name() + "/" + cell->first);
    }
    if (source == QueryObjectType::kPin && target == QueryObjectType::kLibPin) {
      Pin& pin = database.network().pins().at(object_name);
      auto instance = database.network().instances().find(pin.get_instance_name(database.strings()));
      if (instance != database.network().instances().end()) {
        auto cell = database.liberty().get_cell_map().find(instance->second.get_cell_name());
        if (cell != database.liberty().get_cell_map().end())
          result.insert(cell->second.get_library_name() + "/" + cell->first + "/" + pin.get_pin_name(database.strings()));
      }
    }
    if (source == QueryObjectType::kLibPin && target == QueryObjectType::kLibCell)
      result.insert(object_name.substr(0, object_name.rfind('/')));
    if (source == QueryObjectType::kLibCell && target == QueryObjectType::kLibrary)
      result.insert(object_name.substr(0, object_name.find('/')));
    if (source == QueryObjectType::kLibCell && target == QueryObjectType::kLibPin) {
      const std::size_t slash = object_name.find('/');
      const std::string cell_name = object_name.substr(slash + 1);
      auto cell = database.liberty().get_cell_map().find(cell_name);
      if (cell != database.liberty().get_cell_map().end())
        for (auto& [pin_name, pin] : cell->second.get_port_map())
          result.insert(object_name + "/" + pin_name);
    }
    if (source == QueryObjectType::kPin || source == QueryObjectType::kPort) {
      Pin& pin = database.network().pins().at(object_name);
      if (target == QueryObjectType::kCell && !pin.get_instance_name(database.strings()).empty())
        result.insert(pin.get_instance_name(database.strings()));
      if (target == QueryObjectType::kNet && !pin.get_net_name(database.strings()).empty())
        addPinNets(object_name);
    }
    if (source == QueryObjectType::kCell) {
      for (const std::string& pin_name : database.network().instances().at(object_name).get_pin_name_list()) {
        if (target == QueryObjectType::kPin)
          result.insert(pin_name);
        if (target == QueryObjectType::kNet && database.network().pins().contains(pin_name) && !database.network().pins().at(pin_name).get_net_name(database.strings()).empty()) {
          addPinNets(pin_name);
        }
      }
    }
    if (source == QueryObjectType::kNet) {
      for (const std::string& pin_name : network.netSegmentPins(object_name, leaf)) {
        if (network.isHierarchyPin(pin_name)) {
          if (target == QueryObjectType::kPin)
            result.insert(pin_name);
          if (target == QueryObjectType::kCell)
            result.insert(network.checkedHierarchyPin(pin_name).instance);
          continue;
        }
        if (target == QueryObjectType::kPin && database.network().pins().contains(pin_name) && !database.network().pins().at(pin_name).get_is_port()) {
          result.insert(pin_name);
        }
        if (target == QueryObjectType::kPort && database.network().pins().contains(pin_name) && database.network().pins().at(pin_name).get_is_port()) {
          result.insert(pin_name);
        }
        if (target == QueryObjectType::kCell && database.network().pins().contains(pin_name)
            && !database.network().pins().at(pin_name).get_instance_name(database.strings()).empty()) {
          result.insert(database.network().pins().at(pin_name).get_instance_name(database.strings()));
        }
      }
    }
    if (target == QueryObjectType::kClock && (source == QueryObjectType::kPin || source == QueryObjectType::kPort)) {
      for (auto& [clock_name, clock] : database.sdc().get_clock_map()) {
        if (std::find(clock.get_source_list().begin(), clock.get_source_list().end(), object_name) != clock.get_source_list().end())
          result.insert(clock_name);
      }
    }
  }
  return result;
}
}  // namespace ista::sdc
