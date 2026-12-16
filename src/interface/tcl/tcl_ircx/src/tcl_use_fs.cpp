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

TclUseFS::TclUseFS(const char* cmd_name) : TclCmd(cmd_name)
{
  _config_list.push_back(std::make_pair("-preset", ValueType::kString));
  _config_list.push_back(std::make_pair("--preset", ValueType::kString));

  TclUtil::addOption(this, _config_list);
  addOption(new TclStringOption("preset_arg", 1));
}

unsigned TclUseFS::check()
{
  TclOption* opt1 = getOptionOrArg("-preset");
  TclOption* opt2 = getOptionOrArg("--preset");
  TclOption* arg0 = getOptionOrArg("preset_arg");
  const bool has_opt1 = opt1 != nullptr && opt1->is_set_val() && opt1->getStringVal() != nullptr && opt1->getStringVal()[0] != '\0';
  const bool has_opt2 = opt2 != nullptr && opt2->is_set_val() && opt2->getStringVal() != nullptr && opt2->getStringVal()[0] != '\0';
  const bool has_arg0 = arg0 != nullptr && arg0->is_set_val() && arg0->getStringVal() != nullptr && arg0->getStringVal()[0] != '\0';
  return (has_opt1 || has_opt2 || has_arg0) ? 1 : 0;
}

unsigned TclUseFS::exec()
{
  if (!check()) {
    return 0;
  }
  std::map<std::string, std::any> config_map = TclUtil::getConfigMap(this, _config_list);
  if (config_map.find("-preset") == config_map.end() && config_map.find("--preset") == config_map.end()) {
    TclOption* arg0 = getOptionOrArg("preset_arg");
    if (arg0 != nullptr && arg0->is_set_val() && arg0->getStringVal() != nullptr) {
      config_map["-preset"] = std::string(arg0->getStringVal());
    }
  }
  RCXI.useFS(config_map);
  return 1;
}

}  // namespace tcl
