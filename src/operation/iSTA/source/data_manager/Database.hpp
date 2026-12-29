// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <memory>
#include <utility>
#include <vector>

#include "check/ClockCheck.hpp"
#include "check/ElectricalCheck.hpp"
#include "check/FanoutCheck.hpp"
#include "common/TimingExecutionStats.hpp"
#include "graph/Graph.hpp"
#include "liberty/LibertyLibrary.hpp"
#include "network/Network.hpp"
#include "parasitics/Parasitics.hpp"
#include "path/PathGroup.hpp"
#include "path/PathStats.hpp"
#include "sdc/Sdc.hpp"

namespace ista {
class QueryCacheHandle
{
 public:
  QueryCacheHandle() = default;
  QueryCacheHandle(const QueryCacheHandle&) {}
  QueryCacheHandle& operator=(const QueryCacheHandle&)
  {
    _storage.reset();
    return *this;
  }
  QueryCacheHandle(QueryCacheHandle&&) noexcept = default;
  QueryCacheHandle& operator=(QueryCacheHandle&&) noexcept = default;
  std::shared_ptr<void>& storage() const { return _storage; }
  void clear() const { _storage.reset(); }

 private:
  mutable std::shared_ptr<void> _storage;
};

// Session-owned domain composition. Network and Graph retain shared ownership
// of append-only name storage; copies never borrow the containing Database.
// Graph repairs its vertex references on copy.
class Database
{
 public:
  Database() : Database(std::make_shared<StringTable>()) {}
  explicit Database(std::shared_ptr<StringTable> strings) : _network(std::move(strings)), _graph(_network.stringStorage()) {}
  StringTable& strings() { return _network.strings(); }
  const StringTable& strings() const { return _network.strings(); }
  Network& network() { return _network; }
  const Network& network() const { return _network; }
  Graph& graph() { return _graph; }
  const Graph& graph() const { return _graph; }
  LibertyLibrary& liberty() { return _liberty; }
  const LibertyLibrary& liberty() const { return _liberty; }
  Parasitics& parasitics() { return _parasitics; }
  const Parasitics& parasitics() const { return _parasitics; }
  Sdc& sdc() { return _sdc; }
  const Sdc& sdc() const { return _sdc; }
  std::vector<PathGroup>& pathGroups() { return _path_groups; }
  const std::vector<PathGroup>& pathGroups() const { return _path_groups; }
  PathStats& pathStats() { return _path_stats; }
  const PathStats& pathStats() const { return _path_stats; }
  std::vector<FanoutCheck>& fanoutChecks() { return _fanout_checks; }
  const std::vector<FanoutCheck>& fanoutChecks() const { return _fanout_checks; }
  std::vector<ElectricalCheck>& electricalChecks() { return _electrical_checks; }
  const std::vector<ElectricalCheck>& electricalChecks() const { return _electrical_checks; }

  std::vector<ClockCheck>& clockChecks() { return _clock_checks; }
  const std::vector<ClockCheck>& clockChecks() const { return _clock_checks; }
  TimingExecutionStats& timingExecutionStats() { return _timing_execution_stats; }
  const TimingExecutionStats& timingExecutionStats() const { return _timing_execution_stats; }
  const QueryCacheHandle& queryCache() const { return _query_cache; }
  void invalidateQueryCache() const { _query_cache.clear(); }

 private:
  Network _network;
  Graph _graph;
  LibertyLibrary _liberty;
  Parasitics _parasitics;
  Sdc _sdc;
  std::vector<PathGroup> _path_groups;
  PathStats _path_stats;
  std::vector<FanoutCheck> _fanout_checks;
  std::vector<ElectricalCheck> _electrical_checks;
  std::vector<ClockCheck> _clock_checks;
  TimingExecutionStats _timing_execution_stats;
  QueryCacheHandle _query_cache;
};
}  // namespace ista
