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
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
/**
 * @file DataManager.hh
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-07-30
 * @brief CTS process-wide state ownership and stage coordination contracts.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ClockDAG.hh"
#include "PostIcgTransaction.hh"
#include "TimingConstraints.hh"
#include "adapter/fast_sta/FastSTA.hh"
#include "config/Config.hh"
#include "design/ClockLayout.hh"
#include "design/Design.hh"
#include "io/Wrapper.hh"
#include "policy/ClockCellPolicy.hh"
#include "summary/StageSummary.hh"

namespace icts {

#define CTSDM (icts::DataManager::getInst())

enum class DataManagerStatusCode
{
  kOk,
  kConfigError,
  kExternalDataError,
  kInvalidState,
  kCommitError
};

struct DataManagerStatus
{
  DataManagerStatusCode code = DataManagerStatusCode::kOk;
  std::string message;
  std::string human_message;
  std::vector<std::string> diagnostics;
  std::vector<ClockGraphIssue> graph_issues;

  auto ok() const -> bool { return code == DataManagerStatusCode::kOk; }
};

struct DataManagerInput
{
  std::string config_file;
  std::string work_dir;
};

enum class CTSRunState
{
  kEmpty,
  kInputReady,
  kSynthesisCommitted,
  kInstantiationCommitted,
  kEvaluationCommitted,
  kFailed
};

class DataManager final
{
  struct ConstructionKey
  {
  };

 public:
  explicit DataManager(ConstructionKey);

  static void initInst();
  static auto getInst() -> DataManager&;
  static auto hasInst() -> bool { return _instance != nullptr; }
  static void destroyInst();

  auto input(const DataManagerInput& input) -> DataManagerStatus;
  void reset();
  void markFailed() { _state = CTSRunState::kFailed; }

  auto getState() const -> CTSRunState { return _state; }
  auto isInputReady() const -> bool { return _state >= CTSRunState::kInputReady && _state != CTSRunState::kFailed; }
  auto getLogPath() const -> const std::string& { return _config.get_log_file(); }

  auto getConfig() -> Config& { return _config; }
  auto getConfig() const -> const Config& { return _config; }
  auto getDesign() -> Design& { return *_design; }
  auto getDesign() const -> const Design& { return *_design; }
  auto cloneDesign() const -> std::unique_ptr<Design> { return _design->clone(); }
  auto getWrapper() -> Wrapper& { return _wrapper; }
  auto getWrapper() const -> const Wrapper& { return _wrapper; }
  auto getFastSTA() -> FastSTA& { return _fast_sta; }
  auto getFastSTA() const -> const FastSTA& { return _fast_sta; }
  auto getTimingConstraints() const -> const SdcClockData& { return _timing_constraints; }
  auto getClockLayout() -> ClockLayout& { return _clock_layout; }
  auto getClockLayout() const -> const ClockLayout& { return _clock_layout; }
  auto getDesignGeneration() const -> std::uint64_t { return _design_generation; }
  auto getTimingContextPolicy() const -> TimingContextPolicy { return {.require_power = false, .optional_power = true}; }
  auto prepareVerifiedTimingContext(const Design& design, const ClockLayout& clock_layout, ScopedFastStaContext& verified_timing) -> bool;
  auto adoptVerifiedTimingContext(const Design& design, const ClockLayout& clock_layout, ScopedFastStaContext& verified_timing) -> bool;
  auto adoptOrPrepareVerifiedTimingContext(const Design& design, const ClockLayout& clock_layout, ScopedFastStaContext& verified_timing) -> bool;
  auto getClockCellPolicy() const -> const ClockCellPolicyResult& { return _clock_cell_policy; }

  auto getClockTimingContext(std::string_view clock_name, std::string_view clock_net_name) const -> std::optional<FastStaContextId>;
  auto getUnclockedTimingContext() const -> std::optional<FastStaContextId> { return _timing_contexts.unclocked; }
  // Temporary clock-only analysis of a physical proposal. It may reject work
  // before complete logic propagation; it is never a publication authority.
  auto buildClockProposalContext(const Design& design, const ClockLayout& clock_layout, std::size_t clock_index,
                                 std::optional<FastStaContextId> prepared_context = std::nullopt, bool require_power = true) -> FastStaBuildResult;
  auto buildClockProposalBatch(const Design& design, const ClockLayout& clock_layout, std::optional<FastStaContextId> prepared_context = std::nullopt,
                               bool require_power = false, const std::unordered_set<std::string>* dirty_nets = nullptr) -> FastStaClockProposalBatch;

  auto commitSynthesis(std::unique_ptr<Design> design, ClockLayout clock_layout, const SynthesisTraceSummary& summary, bool verify_clock_electrical = false,
                       ScopedFastStaContext* reusable_routes = nullptr, OptimizationSummary* optimization = nullptr, bool reject_electrical_regression = false,
                       ScopedFastStaContext* verified_timing = nullptr) -> DataManagerStatus;
  auto commitInstantiation(const InstantiationSummary& summary) -> DataManagerStatus;
  auto commitEvaluation(EvaluationState state) -> DataManagerStatus;

  auto getSynthesisSummary() const -> const SynthesisTraceSummary& { return _synthesis_summary; }
  auto getOptimizationSummary() const -> const OptimizationSummary& { return _optimization_summary; }
  void setOptimizationSummary(OptimizationSummary summary) { _optimization_summary = std::move(summary); }
  auto getInstantiationSummary() const -> const InstantiationSummary& { return _instantiation_summary; }
  auto getEvaluationState() const -> const EvaluationState& { return _evaluation_state; }
  auto hasCommittedEvaluation() const -> bool;
  auto getCommittedEvaluationState() const -> const EvaluationState*;

  static auto makeClockGraphFailureStatus(DataManagerStatusCode code, std::string message, const ClockDAG& clock_dag) -> DataManagerStatus;

  DataManager(const DataManager& other) = delete;
  DataManager(DataManager&& other) = delete;
  auto operator=(const DataManager& other) -> DataManager& = delete;
  auto operator=(DataManager&& other) -> DataManager& = delete;

 private:
  friend struct std::default_delete<DataManager>;
  friend struct DataManagerTestAccess;

  ~DataManager() = default;

  struct TimingContextSet
  {
    std::map<std::pair<std::string, std::string>, FastStaContextId> clocks;
    std::optional<FastStaContextId> unclocked;

    auto uniqueIds() const -> std::vector<FastStaContextId>;
  };

  auto readClockData() -> DataManagerStatus;
  auto initializeClockCellPolicy() -> void;
  auto resetClockCellPolicy() -> void;
  auto initializeTiming() -> DataManagerStatus;
  auto buildTimingContexts(const Design& design, const ClockLayout& clock_layout, bool require_power, TimingContextSet& contexts, bool optional_power = false)
      -> DataManagerStatus;
  auto prepareTimingContexts(const Design& design, const ClockLayout& clock_layout, TimingContextSet& contexts, ScopedFastStaContext* reusable_routes = nullptr,
                             ScopedFastStaContext* verified_timing = nullptr) -> DataManagerStatus;
  auto commitPreparedTimingContexts(TimingContextSet& contexts) -> DataManagerStatus;
  auto releaseTimingContexts(TimingContextSet& contexts) -> void;
  auto replaceCommittedDesign(std::unique_ptr<Design> design, ClockLayout clock_layout, TimingContextSet contexts) -> void;
  static auto okStatus(std::string message) -> DataManagerStatus;
  static auto failureStatus(DataManagerStatusCode code, std::string message) -> DataManagerStatus;
  static std::unique_ptr<DataManager> _instance;

  Config _config;
  std::unique_ptr<Design> _design;
  Wrapper _wrapper;
  FastSTA _fast_sta;
  SdcClockData _timing_constraints;
  TimingContextSet _timing_contexts;
  ClockLayout _clock_layout;
  SynthesisTraceSummary _synthesis_summary;
  OptimizationSummary _optimization_summary;
  InstantiationSummary _instantiation_summary;
  EvaluationState _evaluation_state;
  std::uint64_t _design_generation = 1U;
  struct VerifiedTimingStamp
  {
    std::uint64_t generation = 0U;
    std::size_t layout_digest = 0U;
    TimingContextPolicy policy;
  };
  std::optional<VerifiedTimingStamp> _verified_timing_stamp;
  ClockCellPolicyResult _clock_cell_policy;
  CTSRunState _state = CTSRunState::kEmpty;
};

}  // namespace icts
