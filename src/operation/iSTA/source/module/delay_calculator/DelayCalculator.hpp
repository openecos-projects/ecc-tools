// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// WHETHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#pragma once

#include <algorithm>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "ArnoldiResponseCalculator.hpp"
#include "CellDelayCalculator.hpp"
#include "CheckDelayCalculator.hpp"
#include "Config.hpp"
#include "Database.hpp"
#include "DelayResult.hpp"
#include "DmpResponseCalculator.hpp"
#include "InputPortResponseCalculator.hpp"
#include "LibertyArcSelector.hpp"
#include "LoadCalculator.hpp"
#include "PinCapacitanceCalculator.hpp"
#include "RcModelBuilder.hpp"
#include "RcTreeAnalyzer.hpp"
#include "ReceiverThresholdCalculator.hpp"
#include "WireDelayCalculator.hpp"

namespace ista {
// Evaluates explicit arc/cell/check requests. Owns one set of calculation caches; traversal lives elsewhere.
class DelayCalculator
{
  friend class SparseTimingExportAdapter;

 public:
  DelayCalculator(Database& database, const Config& config) : DelayCalculator(database, config, false) {}
  DelayCalculator(const DelayCalculator&) = delete;
  DelayCalculator& operator=(const DelayCalculator&) = delete;
  static void initInst();
  static DelayCalculator& getInst();
  static void destroyInst();

 private:
  DelayCalculator(Database& database, const Config& config, bool shard)
      : _database(database),
        _execution_stats(database.timingExecutionStats()),
        _pin_capacitance(database),
        _rc(database, _pin_capacitance),
        _load(database, _pin_capacitance, _rc),
        _models(database, config, _rc),
        _threshold(database),
        _dmp(database, _rc, _models, _threshold),
        _arnoldi(database, config, _rc, _models, _threshold),
        _input_port(database, _rc, _models, _threshold),
        _selection(database),
        _check(_selection),
        _cell(database, _load, _dmp, _arnoldi, _selection),
        _wire(database, _rc, _dmp, _arnoldi, _input_port),
        _thread_number(std::max(1, config.thread_number))
  {
    // Partition from the beginning of the run, so clock/startpoint entries
    // remain available to slew and later wire arcs. No cache or DB is copied.
    if (!shard && config.thread_number > 1) {
      // Keep four independently lockable caches per worker on wide machines.
      const int shards = 4 * std::clamp(config.thread_number, 32, 1024);
      _shards.reserve(shards);
      for (int index = 0; index < shards; ++index)
        _shards.emplace_back(new DelayCalculator(database, config, true));
    }
  }

 public:
  void clear()
  {
    for (auto& shard : _shards)
      shard->clear();
    _rc.clear();
    _models.clear();
    _dmp.clear();
    _arnoldi.clear();
    _input_port.clear();
    _active_net.clear();
  }
  void initialize(Arc& arc);
  bool hasConcurrentCaches() const { return !_shards.empty(); }
  // Reset old results and prepare transition masks without evaluating delays.
  void initialize(Graph& graph);
  void releaseDriver(const std::string& pin);
  void reportWork(const char* phase);
  // Use the same workspace as clock/startpoint seeding. Once locked, inner
  // requests do not route again or acquire a second lock.
  template <class Function> void withDriver(const std::string& pin, Function&& work)
  {
    if (auto* shard = shardForPin(pin)) {
      const std::lock_guard lock(shard->_shard_mutex);
      work(*shard);
      shard->releaseDriver(pin);
    } else {
      work(*this);
      releaseDriver(pin);
    }
  }
  std::size_t responseCount() const
  {
    std::size_t count = _arnoldi.responseCount() + _dmp.responseCount() + _input_port.responseCount();
    for (const auto& shard : _shards)
      count += shard->responseCount();
    return count;
  }
  // Complete unvisited conditional variants after propagation, for SDF/export.
  // Does not update the aggregate delays used by timing paths.
  void completeCellArcDelays(Graph& graph);
  // The same SDC electrical input drives both data and clock propagation.
  double inputPortSlew(std::string pin, AnalysisType analysis, TransType edge);
  std::optional<DelayResult> inputPortTiming(const std::string& pin, AnalysisType analysis, TransType edge);
  double pinLoad(std::string pin, AnalysisType analysis, TransType edge);
  std::optional<DelayResult> arcDelay(Arc& arc, AnalysisType analysis, TransType input, TransType output, double slew,
                                      std::optional<double> output_slew_input = std::nullopt);
  std::optional<DelayResult> cellDelay(const std::string& pin, TimingCellArc& arc, AnalysisType analysis, TransType input, TransType output, double slew);
  double checkDelay(TimingCheckArc& arc, AnalysisType analysis, TransType clock, TransType data, double clock_slew, double data_slew);
  bool calculateDrivingCell(const std::string& pin, TimingCellArc& arc, AnalysisType analysis, TransType output, double rise_slew, double fall_slew,
                            DelayResult& result);

 private:
  // Same-net work shares one calculator and lock, independent nets may run
  // concurrently. Inner calculators never route again or acquire nested locks.
  void activateNet(const std::string& net) { if (_active_net != net) { _rc.clear(); _models.clear(); _active_net = net; } }
  std::string _active_net;
  struct Work
  {
    std::uint64_t propagated = 0, candidates = 0, released = 0, peak = 0, release_ns = 0;
  } _work;
  DelayCalculator* shardForPin(const std::string& pin);
  DelayCalculator* shardForArc(Arc& arc);
  void completeCellArcDelay(Graph& graph, Arc& arc);
  double calcArcSlew(Arc& arc, AnalysisType analysis_type, TransType input_trans_type, TransType output_trans_type, double input_slew);
  double calcArcDelay(Arc& arc, AnalysisType analysis_type, TransType input_trans_type, TransType output_trans_type, double input_slew);
  Database& _database;
  TimingExecutionStats& _execution_stats;
  PinCapacitanceCalculator _pin_capacitance;
  RcTreeAnalyzer _rc;
  LoadCalculator _load;
  RcModelBuilder _models;
  ReceiverThresholdCalculator _threshold;
  DmpResponseCalculator _dmp;
  ArnoldiResponseCalculator _arnoldi;
  InputPortResponseCalculator _input_port;
  LibertyArcSelector _selection;
  CheckDelayCalculator _check;
  CellDelayCalculator _cell;
  WireDelayCalculator _wire;
  std::vector<std::unique_ptr<DelayCalculator>> _shards;
  std::mutex _shard_mutex;
  int _thread_number = 1;
};
#define STADC (ista::DelayCalculator::getInst())
}  // namespace ista
