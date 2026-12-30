// SPDX-License-Identifier: MulanPSL-2.0

#pragma once

#include <algorithm>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "Logger.hh"
#include "service/connectivity/ConnectivityService.h"
#include "service/instance/InstanceService.h"
#include "storage/design/DesignStore.h"

namespace eccdb::adapter::icts {

class CtsWritebackRollback
{
 public:
  CtsWritebackRollback(DatabaseContext& context, std::size_t instance_count, std::size_t net_count, bool& restored)
      : _instances(context), _connectivity(context), _netlist(context.design().netlistStorage()), _restored(restored)
  {
    created_instances.reserve(instance_count);
    created_nets.reserve(net_count);
    _placements.reserve(instance_count);
  }

  ~CtsWritebackRollback()
  {
    if (_committed)
      return;
    try {
      for (const auto& [term, supply] : added_pg_bindings)
        if (_netlist.instanceTerm(term).special_net == supply)
          _connectivity.disconnect(term, supply);
      for (const auto net : created_nets)
        static_cast<void>(_connectivity.deleteNet(net));
      for (auto& [net, prior] : _nets) {
        _connectivity.replaceNetConnections(net, prior.instance_terms, prior.block_terms, _allowed_sources);
        _connectivity.setNetProperties(net, std::move(prior.properties));
      }
      for (const auto instance : created_instances)
        static_cast<void>(_instances.destroy(instance));
      for (const auto& [id, prior] : _placements) {
        if (_netlist.instance(id).master != prior.master)
          _instances.swapMasterCompatible(id, prior.master);
        _instances.place(id, prior.origin, prior.orientation, prior.placement_status);
      }
      _restored = true;
    } catch (const std::exception& error) {
      ::icts::Logger::getInst().warn(::icts::Loc::current(), "CTS writeback rollback failed: ", error.what());
    }
  }

  void rememberInstance(DesignInstanceId id)
  {
    if (_saved_instances.insert(id.packed()).second)
      _placements.emplace_back(id, _netlist.instance(id));
  }

  void rememberNet(DesignNetId net)
  {
    if (_nets.contains(net) || std::ranges::find(created_nets, net) != created_nets.end())
      return;
    const auto terms = _netlist.instanceTerms(net);
    const auto ports = _netlist.blockTerms(net);
    _allowed_sources.push_back(net);
    _nets.emplace(net, PriorNet{_netlist.net(net), {terms.begin(), terms.end()}, {ports.begin(), ports.end()}});
  }

  void commit() noexcept { _committed = true; }

  std::vector<DesignInstanceId> created_instances;
  std::vector<DesignNetId> created_nets;
  std::vector<std::pair<DesignInstanceTermId, DesignNetId>> added_pg_bindings;

 private:
  struct PriorNet
  {
    DesignNet properties;
    std::vector<DesignInstanceTermId> instance_terms;
    std::vector<DesignBlockTermId> block_terms;
  };
  struct NetHash
  {
    auto operator()(DesignNetId net) const -> std::size_t { return std::hash<uint64_t>{}(net.packed()); }
  };

  InstanceService _instances;
  ConnectivityService _connectivity;
  const DesignNetlistStorage& _netlist;
  std::vector<std::pair<DesignInstanceId, DesignInstance>> _placements;
  std::unordered_map<DesignNetId, PriorNet, NetHash> _nets;
  std::vector<DesignNetId> _allowed_sources;
  std::unordered_set<uint64_t> _saved_instances;
  bool& _restored;
  bool _committed = false;
};

}  // namespace eccdb::adapter::icts
