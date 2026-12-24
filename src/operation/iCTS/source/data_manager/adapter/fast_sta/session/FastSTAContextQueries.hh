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
 * @file FastSTAContextQueries.hh
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-09-13
 * @brief Export validated context timing, topology and electrical facts.
 */

#pragma once

#include <optional>
#include <span>
#include <string>
#include <vector>

#include "FastSTATypes.hh"

namespace icts {
struct FastStaClockCellArc;
struct FastStaContext;

namespace fast_sta {

class LibertyElectricalLookup;
auto IsNegativeClockCellArc(const FastStaContext& context, FastStaNodeId input_id, FastStaNodeId output_id, const FastStaClockCellArc* resolved = nullptr)
    -> bool;
auto QueryClockElectricalScope(const FastStaContext& context) -> std::optional<FastStaClockElectricalScope>;
auto CollectClockGraph(const FastStaContext& context, bool include_topology = true) -> std::optional<FastStaClockGraph>;
auto ProjectClockPathLimits(const FastStaContext& context) -> FastStaClockPathLimits;
auto ProjectClockPathLimits(const FastStaContext& context, std::string_view clock_name) -> FastStaClockPathLimits;
auto ProjectClockPathLimits(const FastStaContext& context, std::span<const FastStaTimingRelationFact> relations) -> FastStaClockPathLimits;
auto CollectClockPathLimits(const FastStaContext& context) -> std::optional<FastStaClockPathLimits>;
auto ResolveClockArcCell(const FastStaContext& context, const std::string& inst_name, const std::string& cell_master, const std::string& input_port,
                         const std::string& output_port, FastStaLibertyCell& out) -> bool;
auto ResolveClockRootCell(const FastStaContext& context, const std::string& output_pin) -> std::optional<FastStaClockRootCell>;
auto QueryCapStatus(const FastStaContext& context, FastStaNetId net_id) -> std::optional<FastStaCapStatus>;
auto QueryFanoutStatus(const FastStaContext& context, FastStaNetId net_id) -> std::optional<FastStaFanoutStatus>;
auto QuerySlewStatus(const FastStaContext& context, FastStaNodeId node_id, LibertyElectricalLookup* lookup = nullptr, bool include_name = true)
    -> std::optional<FastStaSlewStatus>;
auto CollectParasiticNetFacts(const FastStaContext& context) -> std::vector<FastStaParasiticNetFact>;

}  // namespace fast_sta
}  // namespace icts
