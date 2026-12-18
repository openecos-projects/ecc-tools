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

#include <compare>
#include <cstdint>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

namespace ircx {

struct SPEFCouplingRef
{
  int32_t self_edge_idx = -1;
  int32_t other_edge_idx = -1;
  double coupling_capacitance = 0.0;
};

struct SPEFReportLayer
{
  int32_t report_layer_idx = -1;
  int32_t design_layer_idx = -1;
  std::string design_layer_name;
  std::string process_layer_name;
};

struct SPEFNodeCouplingKey
{
  int32_t local_node_idx = -1;
  std::string peer_node_name;

  auto operator<=>(const SPEFNodeCouplingKey&) const = default;
};

struct NetCapacitanceSummary
{
  std::vector<double> ground;
  std::map<SPEFNodeCouplingKey, double> coupling;
  double total = 0.0;
};

struct SPEFCornerModel
{
  std::vector<std::vector<SPEFCouplingRef>> net_coupling_refs;
  std::vector<SPEFReportLayer> report_layers;
  std::unordered_map<int32_t, int32_t> design_to_report_layer;

  int32_t reportLayerLevel(int32_t design_layer_idx) const
  {
    const auto it = design_to_report_layer.find(design_layer_idx);
    if (it != design_to_report_layer.end()) {
      return it->second;
    }
    return design_layer_idx == -1 ? 0 : design_layer_idx;
  }
};

}  // namespace ircx
