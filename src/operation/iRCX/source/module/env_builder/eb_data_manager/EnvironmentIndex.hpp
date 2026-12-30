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
#include <map>
#include <vector>

#include "EdgeEnvInterval.hpp"
#include "EnvTrackIdx.hpp"
#include "EnvTypes.hpp"
#include "LayoutData.hpp"
#include "TopoPool.hpp"

namespace ircx {

// Same-layer track indices for process and resistance queries.
class EnvironmentIndex
{
 public:
  struct LayerIndex
  {
    bool is_prefer_horizontal = true;
    int32_t search_track_num = 10;
    EnvTrackIdx prefer_track;
    EnvTrackIdx nonprefer_track;
  };

  bool build(LayoutData& layout_data, TopoPool& topo_pool, double bucket_size_um = 5.0);

  std::vector<EdgeEnvInterval> querySameLayerEnv(TopoEdge& edge) const;

 private:
  bool addEdge(TopoEdge& edge);

  std::map<int32_t, LayerIndex> _layers;
};

}  // namespace ircx
