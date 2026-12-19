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

TclCaptabGen::TclCaptabGen(const char* cmd_name) : TclCmd(cmd_name)
{
  static const char* const kOptNames[] = {
      "mode",
      "itf",
      "map",
      "width_map",
      "width_map_units",
      "directional",
      "out",
      "preset",
      "plane",
      "ratios",
      "threads",
      "apply_scale",
      "process",
      "etch_mode",
      "widths_mode",
      "side_tangent",
      "via_cap_ff",
      "domain",
      "allow_missing_rc",
      "min_step",
      "growth",
  };

  for (const char* name : kOptNames) {
    _config_list.emplace_back(std::string("-") + name, ValueType::kString);
    _config_list.emplace_back(std::string("--") + name, ValueType::kString);
  }

  TclUtil::addOption(this, _config_list);
}

unsigned TclCaptabGen::exec()
{
  if (!check()) {
    return 0;
  }
  std::map<std::string, std::any> config_map = TclUtil::getConfigMap(this, _config_list);
  RCXI.captabGen(config_map);
  return 1;
}

}  // namespace tcl
