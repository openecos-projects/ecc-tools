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
#include "EnvBuilder.hpp"

#include "DataManager.hpp"
#include "DrawnRoutingShortChecker.hpp"
#include "EnvOverlapMerger.hpp"
#include "EnvironmentIndex.hpp"
#include "Logger.hpp"
#include "Monitor.hpp"
#include "Utility.hpp"

namespace ircx {
namespace {

bool buildNetEnvironments()
{
  Database& database = RCXDM.getDatabase();
  LayoutData& layout_data = database.get_layout_data();
  TopoPool& topo_pool = database.get_topo_pool();

  EnvironmentIndex index;
  if (!index.build(layout_data, topo_pool)) {
    return false;
  }

  const int32_t net_num = layout_data.get_regular_net_num();
  std::vector<NetEnv>& net_env_list = database.get_net_env_list();
  net_env_list.clear();
  net_env_list.resize(net_num);

  const int32_t max_threads = RCXDM.getConfig().thread_number > 0 ? RCXDM.getConfig().thread_number : omp_get_max_threads();
  const int32_t thread_num = RCXUTIL.getThreadNum(net_num, max_threads);
#pragma omp parallel for schedule(dynamic) num_threads(thread_num)
  for (int32_t net_idx = 0; net_idx < net_num; ++net_idx) {
    NetEnv& net_env = net_env_list[net_idx];
    for (TopoEdge& edge : topo_pool.get_net_edge_list(net_idx)) {
      if (!edge.get_is_wire()) {
        net_env.append_edge_interval_list({});  // placeholder to keep idx aligned with TopoPool
        continue;
      }

      const int32_t layer_idx = edge.get_layer_idx();
      const auto query_line = edge.get_capacitance_line();
      auto intervals = index.querySameLayerEnv(edge);
      const auto lower_pixels = index.queryCrossLayerPixels(query_line, layer_idx, false);
      const auto upper_pixels = index.queryCrossLayerPixels(query_line, layer_idx, true);
      const auto cross_overlaps = mergePixelOverlaps(query_line.get_lower(), query_line.get_upper(), lower_pixels, upper_pixels);

      for (EdgeEnvInterval& interval : intervals) {
        const auto [lo, hi] = edge.get_capacitance_span(interval.get_start_coord(), interval.get_end_coord());
        interval.set_cross_layer_overlap_list(clipCrossLayerOverlaps(cross_overlaps, lo, hi));
      }
      net_env.append_edge_interval_list(std::move(intervals));
    }
  }

  auto& special_edges = topo_pool.get_special_edge_pool();
  auto& special_env = database.get_special_edge_env_list();
  special_env.clear();
  special_env.resize(special_edges.size());
  const int32_t special_threads = RCXUTIL.getThreadNum(static_cast<int32_t>(special_edges.size()), max_threads);
#pragma omp parallel for schedule(dynamic) num_threads(special_threads)
  for (std::size_t i = 0; i < special_edges.size(); ++i) {
    if (special_edges[i].get_is_wire()) {
      special_env[i] = index.querySameLayerEnv(special_edges[i]);
    }
  }
  return true;
}

}  // namespace

// public

void EnvBuilder::initInst()
{
  if (_eb_instance == nullptr) {
    _eb_instance = new EnvBuilder();
  }
}

EnvBuilder& EnvBuilder::getInst()
{
  if (_eb_instance == nullptr) {
    RCXLOG.error(Loc::current(), "The instance not initialized!");
  }
  return *_eb_instance;
}

void EnvBuilder::destroyInst()
{
  if (_eb_instance != nullptr) {
    delete _eb_instance;
    _eb_instance = nullptr;
  }
}

void EnvBuilder::build()
{
  Monitor monitor;
  RCXLOG.info(Loc::current(), "Starting...");

  if (!buildNetEnvironments()) {
    RCXLOG.error(Loc::current(), "Build net env failed!");
  }
  reportDrawnRoutingShorts(RCXDM.getDatabase().get_layout_data());

  RCXLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

// private

EnvBuilder* EnvBuilder::_eb_instance = nullptr;

}  // namespace ircx
