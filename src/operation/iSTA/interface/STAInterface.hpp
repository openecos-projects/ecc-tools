// SPDX-License-Identifier: MulanPSL-2.0
#pragma once
#include <any>
#include <cstdint>
#include <map>
#include <memory>
#include <string>

#include "ClockTreeData.hpp"
#include "TimingData.hpp"
#include "TimingSlackData.hpp"

namespace idm {
class RawLibertyGeneration;
}

namespace ista {
#define STAI (ista::STAInterface::getInst())

// Cross-tool entry to the shared STA session. Calls must be serialized with
// design/database mutation; this interface does not provide independent sessions.
class STAInterface
{
 public:
  static STAInterface& getInst();
  static void destroyInst();

  // Uses the design already loaded in iDB. runSTA() makes timing export ready.
  bool initSTA(std::map<std::string, std::any> config_map);
  // Load only the native Network, shared Liberty and SDC; do not import SPEF or
  // run timing. Exceptions become owned diagnostics. Caller owns session cleanup.
  bool tryInitConstraints(std::map<std::string, std::any> config_map, std::string& diagnostic, bool defer_internal_network = false,
                          std::shared_ptr<const idm::RawLibertyGeneration> liberty = {});
  // Build structural timing state without numeric clock/data propagation.
  void prepareTimingModel();
  void runSTA();
  void extractLib();
  // Export the effective constraints after initSTA(); timing need not be run.
  void writeSdc(const std::string& file_path);
  void destroySTA();
  bool isInitialized() const { return _initialized; }
  bool isModelReady() const { return _model_ready; }
  bool isTimingReady() const;

  // Requires a successful runSTA(); throws std::runtime_error if not ready.
  // The returned value owns its data and remains usable after destroySTA().
  TimingData exportTimingData();
  // Export the structural model after prepareTimingModel() without running
  // numeric clock/data/required propagation.
  TimingData exportTimingModel();
  // Export the clock network and source-rise late physical timing from the
  // current completed timing run. The returned graph owns all strings.
  ClockTreeGraphData exportClockTreeGraph();

  // Fidelity-harness exports (plan §4.6, channels [B] and [C]). Both need only
  // a successful initSTA() - timing need not be run - and return a JSON document
  // the Python comparator parses. They never expose a verdict: the third axis is
  // computed independently against the hand-written oracle.
  //
  // [B] what iSTA did: per-command Execution Status + Reason + evaluation mode.
  std::string exportSdcTraceJson();
  // [C] what iSTA kept: the retained constraint model, without write_sdc text.
  std::string exportSdcModelJson();

  // Per-path slack with its point decomposition (plan TA-1). Requires a
  // completed runSTA(). The numbers come from the analyzer's own TimingPath, not
  // from a report rendering, and the points let a check verify the path
  // decomposition rather than only its sum.
  std::vector<TimingSlackData> exportSlackData();

 private:
  static STAInterface* _sta_interface_instance;

  enum class InputScope
  {
    kTiming,
    kConstraints,
    kPortConstraints
  };
  bool initialize(std::map<std::string, std::any> config_map, InputScope scope, std::shared_ptr<const idm::RawLibertyGeneration> liberty = {});
  void readDesign(std::map<std::string, std::any>& config_map, InputScope scope, std::shared_ptr<const idm::RawLibertyGeneration> liberty = {});

  bool _initialized = false;
  bool _model_ready = false;
  bool _timing_ready = false;
  std::uint64_t _analyzed_sdc_revision = 0;

  STAInterface() = default;
  STAInterface(const STAInterface& other) = delete;
  STAInterface(STAInterface&& other) = delete;
  ~STAInterface() = default;
  STAInterface& operator=(const STAInterface& other) = delete;
  STAInterface& operator=(STAInterface&& other) = delete;
};

}  // namespace ista
