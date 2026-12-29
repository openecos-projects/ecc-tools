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
#pragma once

#include <any>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "PowerDataset.hpp"

#if 1  // 前向声明

namespace eccdb {
class LibArc;
class LibArcSet;
class LibAxis;
class LibAttrValue;
class LibCell;
class LibInternalPowerInfo;
class LibLeakagePower;
class LibLibrary;
class LibLutTableTemplate;
class LibPort;
class LibPowerArc;
class LibPowerArcSet;
class LibTable;
class LibTableModel;
}  // namespace eccdb

namespace spef {
struct ConnEntry;
struct Net;
struct ResCap;
class SpefReader;
}  // namespace spef

namespace vcd {
class VcdReader;
}  // namespace vcd

struct LibertyExpr;

namespace ipw {
class LogicExpression;
class ParasiticNet;
enum class PinDirection;
enum class TimingCaseValue;
class Net;
class Pin;
class TimingArc;
class TimingCell;
class TimingCellArc;
class TimingLeakagePower;
class TimingPowerArc;
class TimingTable;
enum class LogicOperationType;
enum class TimingArcSense;
enum class TimingTableVariableType;
enum class TransType;
}  // namespace ipw

#endif

namespace ipw {

#define PWI (ipw::PWInterface::getInst())

// An external design source borrows analysis inputs from the surrounding flow.
// The caller owns every pointer and keeps it valid until releaseTransientInputs() or session teardown.
struct NativePowerInputs
{
  std::vector<eccdb::LibLibrary*> liberty_libraries;
  spef::SpefReader* spef_reader = nullptr;
  vcd::VcdReader* vcd_reader = nullptr;
  std::string sdc_path;
  std::string spef_path;
  std::string vcd_path;
};

class PWInterface
{
 public:
  static PWInterface& getInst();
  static void destroyInst();

#if 1  // 外部调用PW的API

#if 1  // iPW
  void initPW(std::map<std::string, std::any> config_map);
  // After initialization (including SDC), the caller may release the borrowed inputs.
  void releaseTransientInputs() noexcept;
  [[nodiscard]] std::optional<double> shortestClockPeriodNs() const;
  ecc::PowerDataset runPW(
      ecc::PowerMode mode = ecc::PowerMode::kAverage,
      std::optional<double> window_ns = std::nullopt
  );
  void destroyPW();
  // Releases an incomplete PW session without producing reports.
  void abortPW() noexcept;
  void reportCellPower(const std::string& directory_path, const int32_t top_num, const bool is_all);
  void reportNetPower(const std::string& directory_path, const int32_t top_num, const bool is_all);
  void reportPeakPowerWaveform(const std::string& file_path);
#endif

#endif

#if 1  // PW调用外部的API

#if 1  // TopData

#if 1  // input
  void input(std::map<std::string, std::any>& config_map);
  void wrapConfig(std::map<std::string, std::any>& config_map);
  void wrapDatabase();
  // The active analysis
  // inputs are supplied at execution time so callers may update them between
  // sessions without rebinding the source.
  void setDatabaseWrapper(std::function<void(const NativePowerInputs&)> database_wrapper);
  [[nodiscard]] bool hasDatabaseWrapper() const noexcept { return static_cast<bool>(_database_wrapper); }
  void setPowerInputs(NativePowerInputs inputs);
  void wrapVcdActivity();
  void wrapPowerIndex();
  void wrapTimingLibrary();
  void wrapTimingCellMap(const std::vector<eccdb::LibLibrary*>& lib_list);
  // 按需 wrap 一个库 cell（惰性 wrap 的兜底路径，供 SDC 命令使用）。
  bool wrapTimingCellByName(const std::string& cell_name);
  // 最近一次 wrapTimingLibrary 用到的库列表，供按需 wrap 反查。
  std::vector<eccdb::LibLibrary*> _lib_list;
  void wrapTimingLibraryInfo(const std::vector<eccdb::LibLibrary*>& lib_list);
  eccdb::LibLibrary* wrapReferenceLib(const std::vector<eccdb::LibLibrary*>& lib_list);
  void wrapTimingCell(eccdb::LibCell* lib_cell);
  void wrapTimingCellPort(TimingCell& timing_cell, eccdb::LibPort* lib_port);
  void wrapTimingCellSequential(TimingCell& timing_cell, const eccdb::LibCell* lib_cell);
  void wrapTimingCellPower(TimingCell& timing_cell, eccdb::LibCell* lib_cell);
  void wrapTimingCellLeakagePower(TimingCell& timing_cell, eccdb::LibCell* lib_cell);
  void wrapTimingCellPowerConditions(TimingCell& timing_cell);
  TimingPowerArc wrapTimingPowerArc(eccdb::LibPowerArc* lib_power_arc);
  TimingPowerArc wrapTimingPortPowerArc(
      eccdb::LibInternalPowerInfo* internal_power_info,
      std::string& port_name,
      eccdb::LibLibrary* lib_library
  );
  void wrapTimingPowerArcTable(
      TimingPowerArc& timing_power_arc,
      eccdb::LibTableModel* power_table_model,
      eccdb::LibLibrary* lib_library
  );
  TimingLeakagePower wrapTimingLeakagePower(eccdb::LibLeakagePower* lib_leakage_power);
  LogicExpression wrapLogicExpression(const std::string& expression_string);
  void wrapLogicExpressionTermList(LogicExpression& logic_expression, LibertyExpr* liberty_expr);
  LogicOperationType wrapLogicOperationType(int32_t liberty_expr_op);
  void wrapTimingCellArc(TimingCell& timing_cell, eccdb::LibArcSet* lib_arc_set);
  bool isTimingDelayArc(eccdb::LibArc* lib_arc);
  TimingCellArc wrapDelayArc(eccdb::LibArcSet* lib_arc_set);
  std::vector<TimingArc> wrapTimingArcList(eccdb::LibArcSet* lib_arc_set);
  TimingArc wrapTimingArc(eccdb::LibArc* lib_arc);
  void wrapTimingArcTable(TimingArc& timing_arc, eccdb::LibArc* lib_arc);
  TimingTable wrapTimingTable(eccdb::LibTable* lib_table);
  TimingTableVariableType wrapTimingTableVariableType(eccdb::LibTable* lib_table);
  double wrapLibTimeUnitScale(eccdb::LibLibrary* lib_library);
  double wrapLibCapUnitScale(eccdb::LibLibrary* lib_library);
  TimingArcSense wrapTimingArcSense(eccdb::LibArc* lib_arc);
  TransType wrapTriggerTransType(eccdb::LibArc* lib_arc);
  void wrapParasiticLibrary();
  double wrapSpefUnitScale(std::string& spef_unit, std::string& target_unit);
  void wrapParasiticNet(spef::Net& spef_net, double capacitance_scale, double resistance_scale);
  void wrapParasiticConnection(ParasiticNet& parasitic_net, spef::ConnEntry& spef_conn);
  void wrapParasiticResistance(ParasiticNet& parasitic_net, spef::ResCap& spef_res, double resistance_scale);
  void wrapParasiticCapacitance(ParasiticNet& parasitic_net, spef::ResCap& spef_cap, double capacitance_scale);
  void wrapParasiticNode(ParasiticNet& parasitic_net, const std::string& node_name);
#endif

#if 1  // output
  void output();
#endif

#endif

#endif

 private:
  void runAveragedPower();

  static PWInterface* _pw_interface_instance;
  std::function<void(const NativePowerInputs&)> _database_wrapper;
  NativePowerInputs _native_power_inputs;
  double _trace_begin_ns = 0.0;
  double _trace_end_ns = 0.0;

  PWInterface() = default;
  PWInterface(const PWInterface& other) = delete;
  PWInterface(PWInterface&& other) = delete;
  ~PWInterface() = default;
  PWInterface& operator=(const PWInterface& other) = delete;
  PWInterface& operator=(PWInterface&& other) = delete;
};

}  // namespace ipw
