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
#include "RCXInterface.hpp"
#include "tcl_rcx.h"
#include "tcl_util.h"

namespace tcl {

TclSetFS::TclSetFS(const char* cmd_name) : TclCmd(cmd_name)
{
  static const char* const kAttrNames[] = {
      // FDM2D grid attributes
      "use_uniform_grid",
      "h_min",
      "stretch_ratio",
      "h_max",
      "open_padding_xy",
      "padding_xy",
      "open_padding_z",
      "padding_z_top",
      "coord_eps",
      // FRWCompile attributes
      "enable_layered_diel",
      "unit_cube_panels",
      "diel_z_slots",
      "open_kill_radius_factor",
      "kill_radius_factor",
      "octree_max_depth",
      "octree_leaf_max_cands",
      // FRWSolve attributes
      "target_rel_error",
      "target_coupling_rel_error",
      "coupling_min_ratio",
      "min_walks",
      "max_walks",
      "batch_size",
      "seed",
      "use_antithetic",
      "report_subnode_couplings",
      "enable_tag_attribution",
      "absorb_eps",
      "default_inflate",
      "max_hops_per_walk",
      "halo_margin",
      // Shared & host filtering attributes
      "num_threads",
      "coup_cap_thresh",
      "coupling_cap_threshold_ff",
  };

  for (const char* name : kAttrNames) {
    _config_list.emplace_back(std::string("-") + name, ValueType::kString);
    _config_list.emplace_back(std::string("--") + name, ValueType::kString);
  }

  TclUtil::addOption(this, _config_list);
}

unsigned TclSetFS::exec()
{
  if (!check()) {
    return 0;
  }
  std::map<std::string, std::any> config_map = TclUtil::getConfigMap(this, _config_list);
  RCXI.setFS(config_map);
  return 1;
}

}  // namespace tcl
