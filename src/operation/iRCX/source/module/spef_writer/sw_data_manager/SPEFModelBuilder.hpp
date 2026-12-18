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
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <string_view>

#include "Database.hpp"
#include "Direction.hpp"
#include "SPEFModel.hpp"
#include "SPEFNameMap.hpp"

namespace ircx {

std::size_t findSPEFPinDelimiter(std::string_view name);
Direction findNetPinDirection(Net& net, const std::string& pin_name);
std::string formatNodeSPEFName(Database& database, const SPEFNameMap& name_map, TopoNode& node);

SPEFNameMap buildSPEFNameMap(Database& database);
SPEFCornerModel buildSPEFCornerModel(Database& database, int32_t corner_idx, bool report_geometry);
NetCapacitanceSummary collectNetCapacitances(Database& database, const SPEFCornerModel& model,
                                             const SPEFNameMap& name_map, int32_t corner_idx, int32_t net_idx,
                                             std::span<TopoNode> node_list, std::span<TopoEdge> edge_list);

}  // namespace ircx
