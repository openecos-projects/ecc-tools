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

#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace eccdb {
class LibArc;
class LibArcSet;
class LibCell;
class LibLibrary;
class LibPort;
class LibTable;
}  // namespace eccdb

struct LibertyExpr;

namespace ista {
class LogicExpression;
class TimingArc;
class LibertyCell;
class TimingCellArc;
class TimingCheckArc;
class TimingTable;
enum class LogicOperationType;
enum class TimingArcSense;
enum class TimingCapacitiveUnit;
enum class TimingCheckType;
enum class TimingResistanceUnit;
enum class TimingTableVariableType;
enum class TimingTimeUnit;
enum class TransType;

class LibertyLibrary;
class Network;
class ReadLiberty
{
 public:
  ReadLiberty(LibertyLibrary& liberty, const Network& network) : _liberty(liberty), _network(network) {}
  // Native database users supply the already parsed libraries explicitly.
  // This overload deliberately has no DataManager dependency.
  void read(const std::vector<eccdb::LibLibrary*>& libraries, const std::vector<std::string>& min_lib_paths = {});
  using MasterCounts = std::map<std::string, int32_t>;
  bool readMetadata(const std::vector<eccdb::LibLibrary*>& libraries, const MasterCounts& counts, const std::set<std::string>& signal_masters);
  void checkCellReferences() const;
  void readPort(LibertyCell& timing_cell, eccdb::LibPort* lib_port);
  LogicExpression readLogicExpression(const std::string& expression_string);
  void readLibraryInfo(const std::vector<eccdb::LibLibrary*>& lib_list, const MasterCounts& counts = {});
  LibertyCell readCell(eccdb::LibCell* lib_cell);
  void readCellArcs(LibertyCell& timing_cell, eccdb::LibArcSet* lib_arc_set);

 private:
  LibertyLibrary& _liberty;
  const Network& _network;
  void readCells(const std::vector<eccdb::LibLibrary*>& lib_list, const std::vector<std::string>& min_lib_paths);
  eccdb::LibLibrary* findReferenceLibrary(const std::vector<eccdb::LibLibrary*>& lib_list, const MasterCounts& counts);
  TimingCapacitiveUnit capacitanceUnit(eccdb::LibLibrary* lib_library);
  TimingResistanceUnit resistanceUnit(eccdb::LibLibrary* lib_library);
  TimingTimeUnit timeUnit(eccdb::LibLibrary* lib_library);
  void readClockChecks(LibertyCell& cell, eccdb::LibPort* port);
  void readLogicTerms(LogicExpression& logic_expression, LibertyExpr* liberty_expr);
  LogicOperationType logicOperation(const int32_t liberty_expr_op);
  bool isSdfDelayArc(eccdb::LibArc* lib_arc);
  bool isSdfCheckArc(eccdb::LibArc* lib_arc);
  TimingCellArc readDelayArc(eccdb::LibArcSet* lib_arc_set);
  void readClearPresetArc(LibertyCell& timing_cell, eccdb::LibArc* lib_arc);
  TimingCheckArc readCheckArc(eccdb::LibArcSet* lib_arc_set);
  std::vector<TimingArc> readArcs(eccdb::LibArcSet* lib_arc_set);
  TimingArc readArc(eccdb::LibArc* lib_arc);
  void readArcTables(TimingArc& timing_arc, eccdb::LibArc* lib_arc);
  TimingTable readTable(eccdb::LibTable* lib_table);
  TimingTableVariableType tableVariableType(eccdb::LibTable* lib_table, bool is_first_variable);
  double timeUnitScale(eccdb::LibLibrary* lib_library);
  double capacitanceUnitScale(eccdb::LibLibrary* lib_library);
  TimingArcSense arcSense(eccdb::LibArc* lib_arc);
  TransType triggerTransition(eccdb::LibArc* lib_arc);
  TransType checkTransition(eccdb::LibArc* lib_arc);
  TimingCheckType checkType(eccdb::LibArc* lib_arc);
  void readCellInfo(LibertyCell& timing_cell);
};
}  // namespace ista
