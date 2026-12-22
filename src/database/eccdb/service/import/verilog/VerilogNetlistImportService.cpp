// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include "VerilogNetlistImportService.h"

#include <algorithm>
#include <charconv>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "design/DesignStore.h"
#include "design/global/model/DesignGlobalComponents.h"
#include "design/netlist/model/NetlistComponents.h"
#include "library/LibraryStore.h"
#include "library/cell_master/model/CellMasterComponents.h"
#include "library/master_term/model/MasterTermComponents.h"

// GNU ld gives the global eccdb::* wildcard precedence over local wildcards.
// Hide parser inlines and RTTI emitted by this object as well as the archive.
#if defined(__ELF__) && defined(__GNUC__)
#pragma GCC visibility push(hidden)
#endif
#include "verilog/VerilogFrontend.hh"
#include "verilog/VerilogImportPlan.hh"
#include "verilog/VerilogTypes.hh"
#if defined(__ELF__) && defined(__GNUC__)
#pragma GCC visibility pop
#endif

namespace eccdb {
namespace {
struct IndexedName { std::string base; int32_t index; };
std::optional<IndexedName> indexed(std::string_view name)
{
  const auto open = name.rfind('[');
  if (open == std::string_view::npos || name.empty() || name.back() != ']' || open == 0 || open + 2 >= name.size()) return std::nullopt;
  int32_t value = 0;
  const auto result = std::from_chars(name.data() + open + 1, name.data() + name.size() - 1, value);
  if (result.ec != std::errc{} || result.ptr != name.data() + name.size() - 1) return std::nullopt;
  return IndexedName{std::string(name.substr(0, open)), value};
}

eccdb::verilog::Direction toDir(LibraryMasterTermDirection value)
{
  switch (value) {
    case LibraryMasterTermDirection::kInput: return eccdb::verilog::Direction::input;
    case LibraryMasterTermDirection::kOutput: return eccdb::verilog::Direction::output;
    case LibraryMasterTermDirection::kInOut: return eccdb::verilog::Direction::inout;
    default: return eccdb::verilog::Direction::none;
  }
}
DesignBlockTermDirection toIoDir(eccdb::verilog::Direction value)
{
  switch (value) {
    case eccdb::verilog::Direction::input: return DesignBlockTermDirection::kInput;
    case eccdb::verilog::Direction::output: return DesignBlockTermDirection::kOutput;
    case eccdb::verilog::Direction::inout: return DesignBlockTermDirection::kInOut;
    default: return DesignBlockTermDirection::kNone;
  }
}
DesignSignalUse toUse(eccdb::verilog::NetType value)
{
  return value == eccdb::verilog::NetType::supply0 ? DesignSignalUse::kGround
       : value == eccdb::verilog::NetType::supply1 ? DesignSignalUse::kPower : DesignSignalUse::kSignal;
}

class LibraryLookup
{
 public:
  explicit LibraryLookup(const LibraryStore& value) : _library(value) {}
  const eccdb::verilog::ImportCellInterface* find(std::string_view name)
  {
    if (const auto cached = _cells.find(std::string(name)); cached != _cells.end()) return &cached->second;
    const auto master = _library.cellMasterStorage().findCellMaster(name);
    if (!master) return nullptr;
    eccdb::verilog::ImportCellInterface result;
    const auto& cell = _library.cellMasterStorage().cellMaster(master);
    std::map<std::string, std::map<int32_t, LibraryMasterTermId, std::greater<int32_t>>> buses;
    for (const auto term_id : cell.terms) {
      const auto& term = _library.masterTermStorage().masterTerm(term_id);
      result.ports.emplace(term.name, eccdb::verilog::ImportCellPort{{term.name}, toDir(term.direction), {}});
      if (const auto item = indexed(term.name); item && item->index >= 0) buses[item->base].emplace(item->index, term_id);
    }
    for (const auto& [base, members] : buses) {
      if (result.ports.contains(base)) continue;
      const auto high = members.begin()->first;
      const auto low = members.rbegin()->first;
      if (high > static_cast<int32_t>(eccdb::verilog::BitVector::kMaxWidth)
          || static_cast<int64_t>(high) - low + 1 != static_cast<int64_t>(members.size())) continue;
      const auto direction = toDir(_library.masterTermStorage().masterTerm(members.begin()->second).direction);
      eccdb::verilog::ImportCellPort port{{}, direction, std::pair<int, int>{high, low}};
      for (const auto& [index, term_id] : members) {
        const auto& term = _library.masterTermStorage().masterTerm(term_id);
        if (toDir(term.direction) != direction)
          throw eccdb::verilog::detail::Error({}, "inconsistent LEF bus directions: master=" + cell.name + ", port=" + base);
        port.pins.push_back(term.name);
      }
      result.has_buses = true;
      result.ports.emplace(base, std::move(port));
    }
    for (const auto& [name, port] : result.ports)
      result.semantic.ports.emplace(name, eccdb::verilog::PortShape{port.direction, static_cast<uint32_t>(port.pins.size()),
                                                                false, false, eccdb::verilog::NetType::wire, false, port.range});
    return &_cells.emplace(std::string(name), std::move(result)).first->second;
  }
  const eccdb::verilog::LibraryCell* lookup(std::string_view name)
  {
    const auto* interface = find(name);
    return interface ? &interface->semantic : nullptr;
  }
 private:
  const LibraryStore& _library;
  std::map<std::string, eccdb::verilog::ImportCellInterface> _cells;
};

// The parser resolves electrical aliases before projection. Keep local
// representatives in their scope, and pass shared nets through child ports.
class HierarchyProjection
{
 public:
  HierarchyProjection(const eccdb::verilog::VerilogImportPlan& plan, const LibraryStore& library,
                      const DesignNetlistStorage& target, bool flatten)
  {
    for (const auto& net : plan.nets) {
      if (flatten && target.findRegularNet(net.name)) throw std::invalid_argument("duplicate design net: " + net.name);
      _net_names.insert(net.name);
      _net_names.insert(std::string(localName(net.name)));
    }
    for (const auto& instance : plan.instances) {
      if (flatten && target.findInstance(instance.name)) throw std::invalid_argument("duplicate design instance: " + instance.name);
      _instance_names.insert(instance.name);
    }
    for (const auto& port : plan.ports) {
      if (flatten && target.findBlockTerm(port.name)) throw std::invalid_argument("duplicate design port: " + port.name);
      _port_names.insert(port.name);
    }

    _root.module.name = plan.top;
    for (const auto& port : plan.hierarchical_ports) {
      if (validPath(port.instance) && !hasLeafAncestor(port.instance)) {
        static_cast<void>(scopeFor(port.instance));
      }
    }
    std::vector<Scope*> scopes;
    scopes.reserve(plan.instances.size());
    for (const auto& cell : plan.instances) {
      auto& key = instance_keys.emplace_back(cell.name);
      const auto prefix = pathPrefix(key);
      // Escaped leaf identifiers may contain the hierarchy separator.
      if (!validPath(key) || hasLeafAncestor(prefix) || _scopes.contains(key)) {
        key = temporaryName(_instance_names, [&](const auto& name) { return target.findInstance(name); });
      }
      const auto parent = pathPrefix(key);
      scopes.push_back(parent.empty() ? &_root : &scopeFor(parent));
    }

    std::vector<Scope*> owners;
    owners.reserve(plan.nets.size());
    for (const auto& net : plan.nets) {
      const auto found = _scopes.find(pathPrefix(net.name));
      owners.push_back(found != _scopes.end() && validPath(net.name) ? found->second : &_root);
    }
    for (const auto& port : plan.ports) owners.at(port.net) = &_root;
    for (std::size_t i = 0; i < plan.instances.size(); ++i) {
      for (const auto& pin : plan.instances[i].pins) {
        auto*& owner = owners.at(pin.net);
        if (owner != &_root && owner != scopes[i] && !scopes[i]->path.starts_with(owner->path + '/')) owner = &_root;
      }
    }

    for (std::size_t i = 0; i < plan.nets.size(); ++i) {
      const auto& net = plan.nets[i];
      auto name = net.name;
      if (owners[i] != &_root) name = localName(net.name);
      else if (net.name.find('/') != std::string::npos) {
        name = temporaryName(_net_names, [&](const auto& key) { return target.findRegularNet(key); });
      }
      net_keys.push_back(owners[i] == &_root ? name : net.name);
      owners[i]->local_nets.emplace(i, owners[i]->module.nets.size());
      owners[i]->module.nets.push_back({std::move(name), toUse(net.type)});
    }
    for (const auto& port : plan.ports) {
      auto name = port.name;
      if (name.find('/') != std::string::npos) {
        name = temporaryName(_port_names, [&](const auto& key) { return target.findBlockTerm(key); });
      }
      port_keys.push_back(name);
      _root.module.ports.push_back({std::move(name), _root.local_nets.at(port.net), toIoDir(port.direction)});
    }
    for (std::size_t i = 0; i < plan.instances.size(); ++i) {
      const auto& cell = plan.instances[i];
      auto& scope = *scopes[i];
      DesignModInst leaf{.name = std::string(localName(instance_keys[i])),
                         .master = library.cellMasterStorage().findCellMaster(cell.master)};
      for (const auto& pin : cell.pins) leaf.bindings.push_back({pin.name, localNet(scope, pin.net)});
      scope.module.instances.push_back(std::move(leaf));
    }
    hierarchy.setTop(install(_root));
  }

  DesignHierarchyStorage hierarchy;
  std::vector<std::string> net_keys;
  std::vector<std::string> port_keys;
  std::vector<std::string> instance_keys;

 private:
  struct Scope
  {
    DesignModule module;
    std::string path;
    std::map<std::size_t, std::size_t> local_nets;
    std::map<std::size_t, std::string> parent_ports;
    std::map<std::string, Scope> children;
  };

  static bool validPath(std::string_view path)
  {
    return !path.empty() && !path.starts_with('/') && !path.ends_with('/') && path.find("//") == std::string_view::npos;
  }

  static std::string_view pathPrefix(std::string_view path)
  {
    const auto separator = path.rfind('/');
    return separator == std::string_view::npos ? std::string_view{} : path.substr(0, separator);
  }

  static std::string_view localName(std::string_view path) { return path.substr(path.rfind('/') + 1); }

  bool hasLeafAncestor(std::string_view path) const
  {
    for (; !path.empty(); path = pathPrefix(path)) {
      if (_instance_names.contains(path)) return true;
    }
    return false;
  }

  Scope& scopeFor(std::string_view path)
  {
    const auto found = _scopes.find(path);
    if (found != _scopes.end()) return *found->second;
    auto& parent = pathPrefix(path).empty() ? _root : scopeFor(pathPrefix(path));
    auto& scope = parent.children[std::string(localName(path))];
    scope.path = path;
    scope.module.name = localName(path);
    _scopes.emplace(scope.path, &scope);
    return scope;
  }

  std::size_t localNet(Scope& scope, std::size_t canonical)
  {
    const auto [it, inserted] = scope.local_nets.try_emplace(canonical, scope.module.nets.size());
    if (inserted) {
      auto name = temporaryName(_net_names, [](const auto&) { return false; });
      scope.parent_ports.emplace(canonical, name);
      scope.module.nets.push_back({name});
      scope.module.ports.push_back({std::move(name), it->second});
    }
    return it->second;
  }

  DesignModuleId install(Scope& scope)
  {
    for (auto& [name, child] : scope.children) {
      DesignModInst instance{.name = name, .module = install(child)};
      for (const auto& [canonical, port] : child.parent_ports) {
        instance.bindings.push_back({port, localNet(scope, canonical)});
      }
      scope.module.instances.push_back(std::move(instance));
    }
    return hierarchy.addModule(std::move(scope.module));
  }

  std::string temporaryName(std::set<std::string, std::less<>>& names, const auto& exists)
  {
    for (;;) {
      auto name = "__ecc_verilog_import_" + std::to_string(_next_name++);
      if (!exists(name) && names.insert(name).second) return name;
    }
  }

  Scope _root;
  std::map<std::string, Scope*, std::less<>> _scopes;
  std::set<std::string, std::less<>> _net_names;
  std::set<std::string, std::less<>> _instance_names;
  std::set<std::string, std::less<>> _port_names;
  std::size_t _next_name = 0;
};

}

VerilogNetlistImportError::VerilogNetlistImportError(std::size_t line, std::string message)
    : std::runtime_error(line == 0 ? message : "Verilog import error at line " + std::to_string(line) + ": " + message), _line(line) {}

VerilogNetlistImportResult VerilogNetlistImportService::import(const std::filesystem::path& file, std::string_view top_module)
{ return import(VerilogNetlistImportOptions{.file = file, .top_module = std::string(top_module)}); }

VerilogNetlistImportResult VerilogNetlistImportService::import(const VerilogNetlistImportOptions& options)
{
  if (options.file.empty()) throw VerilogNetlistImportError(0, "Verilog input path is empty");
  auto* library = _context.library(); if (library == nullptr) throw VerilogNetlistImportError(0, "Verilog import requires a loaded EccDB library");
  LibraryLookup lookup(*library);
  auto result = eccdb::verilog::compileFiles({options.file.string()}, options.top_module, {},
                                         [&](std::string_view name) { return lookup.lookup(name); });
  if (!result) {
    if (!result.diagnostics.empty()) throw VerilogNetlistImportError(result.diagnostics.front().location.line, result.diagnostics.front().text());
    throw VerilogNetlistImportError(0, "failed to compile Verilog input");
  }
  auto planned = eccdb::verilog::makeImportPlan(*result.design, [&](std::string_view name) { return lookup.find(name); });
  if (!planned) {
    if (!planned.diagnostics.empty())
      throw VerilogNetlistImportError(planned.diagnostics.front().location.line, planned.diagnostics.front().text());
    throw VerilogNetlistImportError(0, "failed to plan Verilog input");
  }
  result.design.reset();
  auto& plan = *planned.plan;
  VerilogNetlistImportResult imported{.top_module = plan.top, .instances = plan.instances.size(),
                                     .block_terms = plan.ports.size(), .nets = plan.nets.size(),
                                     .aliases = plan.alias_count};
  for (const auto& instance : plan.instances) imported.instance_terms += instance.pins.size();

  auto& design = _context.design();
  auto& netlist = design.netlistStorage();
  try {
    HierarchyProjection projection(plan, *library, netlist, options.flatten_hierarchy);
    if (!options.flatten_hierarchy) {
      imported.hierarchy = std::make_shared<DesignHierarchyStorage>(std::move(projection.hierarchy));
      return imported;
    }

    std::vector<DesignNetId> nets;
    std::vector<DesignInstanceId> instances;
    std::vector<DesignBlockTermId> ports;
    nets.reserve(plan.nets.size());
    instances.reserve(plan.instances.size());
    ports.reserve(plan.ports.size());
    const bool add_info = !design.globalStorage().hasInfo();
    bool flattened = false;
    try {
      if (add_info) design.globalStorage().setInfo({.name = plan.top, .database_units_per_micron = 1000});
      projection.hierarchy.flattenTo(netlist);
      flattened = true;
      for (const auto& key : projection.net_keys) nets.push_back(netlist.findRegularNet(key));
      for (const auto& key : projection.instance_keys) instances.push_back(netlist.findInstance(key));
      for (const auto& key : projection.port_keys) ports.push_back(netlist.findBlockTerm(key));
      for (std::size_t i = 0; i < nets.size(); ++i) {
        auto& net = plan.nets[i];
        if (net.name != projection.net_keys[i]) {
          auto value = netlist.net(nets[i]);
          value.name = std::move(net.name);
          netlist.updateNet(nets[i], std::move(value));
        }
        if (!net.aliases.empty()) netlist.setNetAliases(nets[i], {std::move(net.aliases)});
      }
      for (std::size_t i = 0; i < instances.size(); ++i) {
        if (plan.instances[i].name != projection.instance_keys[i]) {
          auto value = netlist.instance(instances[i]);
          value.name = std::move(plan.instances[i].name);
          netlist.updateInstance(instances[i], std::move(value));
        }
      }
      for (std::size_t i = 0; i < ports.size(); ++i) {
        auto value = netlist.blockTerm(ports[i]);
        if (value.name != plan.ports[i].name || value.use != DesignSignalUse::kSignal) {
          value.name = std::move(plan.ports[i].name);
          value.use = DesignSignalUse::kSignal;
          netlist.updateBlockTerm(ports[i], std::move(value));
        }
      }
    } catch (...) {
      if (flattened) {
        for (const auto id : nets) netlist.disconnectAll(id);
        for (const auto id : ports) static_cast<void>(netlist.destroyBlockTerm(id));
        for (const auto id : instances) static_cast<void>(netlist.destroyInstance(id));
        for (const auto id : nets) static_cast<void>(netlist.destroyNet(id));
      }
      if (add_info) design.designRegistry().registry().remove<DesignInfo>(design.rootId().entity());
      throw;
    }
    _context.notifyAfter({.domains = DatabaseChangeDomain::kInstances | DatabaseChangeDomain::kConnectivity |
                                    DatabaseChangeDomain::kGeometry,
                          .instances = instances, .nets = nets});
  } catch (const std::invalid_argument& error) {
    throw VerilogNetlistImportError(0, error.what());
  }
  return imported;
}
}  // namespace eccdb
