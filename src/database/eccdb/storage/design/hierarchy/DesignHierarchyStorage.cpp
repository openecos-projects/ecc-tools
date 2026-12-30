// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include "design/hierarchy/DesignHierarchyStorage.h"

#include <algorithm>
#include <map>
#include <set>
#include <stdexcept>
#include <utility>

#include "design/netlist/storage/DesignNetlistStorage.h"

namespace eccdb {
namespace {

struct FlatInstance
{
  DesignInstance instance;
  std::vector<DesignModBinding> bindings;
};

struct FlattenPlan
{
  std::vector<DesignNet> nets;
  std::vector<FlatInstance> instances;
  std::vector<DesignModPort> ports;
};

void requireLocalName(const std::string& name)
{
  if (name.empty() || name.find('/') != std::string::npos) {
    throw std::invalid_argument("hierarchy name must be a nonempty path segment");
  }
}

class Planner
{
 public:
  explicit Planner(const DesignHierarchyStorage& storage) : _storage(storage) {}

  FlattenPlan build(DesignModuleId top)
  {
    visit(top, "", {}, true);
    return std::move(_plan);
  }

 private:
  void visit(DesignModuleId id, const std::string& path, std::map<std::string, std::size_t> bindings, bool top = false)
  {
    if (!_ancestors.insert(id).second) {
      throw std::invalid_argument("recursive design module at " + path);
    }
    const auto& module = _storage.module(id);
    std::vector<std::optional<std::size_t>> net_indices(module.nets.size());
    std::set<std::string> port_names;
    for (const auto& port : module.ports) {
      requireLocalName(port.name);
      auto& index = net_indices.at(port.net);
      if (!port_names.insert(port.name).second) {
        throw std::invalid_argument("duplicate module port " + port.name);
      }
      auto match = bindings.extract(port.name);
      if (!match.empty()) {
        if (index && *index != match.mapped()) {
          throw std::invalid_argument("aliased module ports connect to distinct nets");
        }
        index = match.mapped();
      }
    }
    if (!bindings.empty()) {
      throw std::invalid_argument("unknown module port " + bindings.begin()->first);
    }

    std::vector<std::string> net_names;
    for (const auto& net : module.nets) {
      net_names.push_back(net.name);
    }
    std::set<std::size_t> bus_bits;
    for (const auto& bus : module.buses) {
      requireLocalName(bus.name);
      const int64_t width = std::max<int64_t>(bus.left, bus.right) - std::min<int64_t>(bus.left, bus.right) + 1;
      if (std::cmp_not_equal(width, bus.bits.size())) {
        throw std::invalid_argument("bus width does not match its net list");
      }
      int64_t bit = bus.left;
      for (const auto net : bus.bits) {
        if (!bus_bits.insert(net).second) {
          throw std::invalid_argument("net used as more than one bus bit");
        }
        net_names.at(net) = bus.name + "[" + std::to_string(bit) + "]";
        bit += bus.left <= bus.right ? 1 : -1;
      }
    }

    std::set<std::string> unique_nets;
    for (std::size_t i = 0; i < module.nets.size(); ++i) {
      requireLocalName(net_names[i]);
      if (!unique_nets.insert(net_names[i]).second) {
        throw std::invalid_argument("duplicate module net " + net_names[i]);
      }
      if (!net_indices[i]) {
        net_indices[i] = _plan.nets.size();
        _plan.nets.push_back({.name = path + net_names[i], .use = module.nets[i].use, .source = DesignNetSource::kNetlist});
      }
    }
    if (top) {
      for (const auto& port : module.ports) {
        _plan.ports.push_back({port.name, *net_indices.at(port.net), port.direction});
      }
    }

    std::set<std::string> instance_names;
    for (const auto& instance : module.instances) {
      requireLocalName(instance.name);
      if (!instance_names.insert(instance.name).second || instance.module.has_value() == static_cast<bool>(instance.master)) {
        throw std::invalid_argument("invalid module instance " + instance.name);
      }
      const auto name = path + instance.name;
      std::map<std::string, std::size_t> bound_nets;
      for (const auto& binding : instance.bindings) {
        if (!bound_nets.emplace(binding.port, *net_indices.at(binding.net)).second) {
          throw std::invalid_argument("duplicate binding for " + binding.port);
        }
      }
      if (instance.module) {
        visit(*instance.module, name + "/", std::move(bound_nets));
      } else {
        FlatInstance leaf{.instance = {.name = name, .master = instance.master, .source = DesignInstanceSource::kNetlist}};
        for (const auto& [port, net] : bound_nets) {
          leaf.bindings.push_back({port, net});
        }
        _plan.instances.push_back(std::move(leaf));
      }
    }
    _ancestors.erase(id);
  }

  const DesignHierarchyStorage& _storage;
  std::set<DesignModuleId> _ancestors;
  FlattenPlan _plan;
};

}  // namespace

DesignModuleId DesignHierarchyStorage::addModule(DesignModule module)
{
  _modules.push_back(std::move(module));
  return _modules.size() - 1;
}

void DesignHierarchyStorage::setTop(DesignModuleId id)
{
  static_cast<void>(module(id));
  _top = id;
}

void DesignHierarchyStorage::flattenTo(DesignNetlistStorage& target) const
{
  if (!_top) {
    if (_modules.empty()) {
      return;
    }
    throw std::logic_error("hierarchy has no top module");
  }
  auto plan = Planner{*this}.build(*_top);
  std::vector<DesignNetId> nets;
  std::vector<DesignInstanceId> instances;
  std::vector<DesignBlockTermId> ports;
  nets.reserve(plan.nets.size());
  instances.reserve(plan.instances.size());
  ports.reserve(plan.ports.size());
  try {
    for (auto& net : plan.nets) {
      nets.push_back(target.createNet(std::move(net)));
    }
    for (auto& leaf : plan.instances) {
      const auto instance = target.createInstance(std::move(leaf.instance));
      instances.push_back(instance);
      for (const auto& binding : leaf.bindings) {
        const auto pin = target.findInstanceTerm(instance, binding.port);
        if (!pin) {
          throw std::invalid_argument("unknown leaf terminal " + binding.port);
        }
        target.connect(pin, nets[binding.net]);
      }
    }
    for (auto& port : plan.ports) {
      const auto net = nets[port.net];
      const auto pin = target.createBlockTerm({.name = std::move(port.name), .direction = port.direction, .use = target.net(net).use});
      ports.push_back(pin);
      target.connect(pin, net);
    }
  } catch (...) {
    for (auto id : nets) {
      target.disconnectAll(id);
    }
    for (auto id : ports) {
      static_cast<void>(target.destroyBlockTerm(id));
    }
    for (auto id : instances) {
      static_cast<void>(target.destroyInstance(id));
    }
    for (auto id : nets) {
      static_cast<void>(target.destroyNet(id));
    }
    throw;
  }
}

}  // namespace eccdb
