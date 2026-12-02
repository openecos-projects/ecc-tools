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
#include "tcl_ctsconfig.h"

#include <any>
#include <map>
#include <string>
#include <vector>

#include "operation/iCTS/source/data_manager/config/Config.hh"
#include "tcl_util.h"
#include "utility/logger/Logger.hpp"

namespace tcl {
namespace {

const std::vector<std::pair<std::string, ValueType>> kSupportedCtsConfigOptions = {
    {"-config_json_path", ValueType::kString}, {"-skew_bound", ValueType::kDouble},    {"-max_buf_tran", ValueType::kDouble},
    {"-root_input_slew", ValueType::kDouble},  {"-max_sink_tran", ValueType::kDouble}, {"-max_cap", ValueType::kDouble},
    {"-wire_width", ValueType::kDouble},       {"-max_fanout", ValueType::kInt},       {"-routing_layer", ValueType::kIntList},
    {"-buffer_type", ValueType::kStringList},
};

// The dispatcher marks switches as soon as it sees them, even without a value.
class RetiredCtsConfigOption : public ecc::TclSwitchOption
{
 public:
  using ecc::TclSwitchOption::TclSwitchOption;

  void setVal(const char* value) override
  {
    ecc::TclSwitchOption::setVal(value);
    ECCLOG.warn(ecc::Loc::current(), "CTS config option \"", get_option_name(),
                "\" is retired and has no effect in this iCTS version; remove it from the cts_config command.");
  }
};

}  // namespace

CmdCTSConfig::CmdCTSConfig(const char* cmd_name) : TclCmd(cmd_name)
{
  TclUtil::addOption(this, kSupportedCtsConfigOptions);
  for (const auto key : icts::kRetiredConfigKeys) {
    const auto option_name = "-" + std::string(key);
    addOption(new RetiredCtsConfigOption(option_name.c_str()));
  }
}

unsigned CmdCTSConfig::exec()
{
  for (const auto key : icts::kRetiredConfigKeys) {
    const auto option_name = "-" + std::string(key);
    if (getOptionOrArg(option_name.c_str())->is_set_val()) {
      return 0;
    }
  }

  std::map<std::string, std::any> config_map = TclUtil::getConfigMap(this, kSupportedCtsConfigOptions);
  if (config_map.empty()) {
    return 0;
  }

  const auto config_path_iter = config_map.find("-config_json_path");
  if (config_path_iter == config_map.end()) {
    ECCLOG.warn(ecc::Loc::current(), "CTS config update requires -config_json_path.");
    return 0;
  }
  const auto config_json_path = std::any_cast<std::string>(config_path_iter->second);
  config_map.erase(config_path_iter);

  if (!config_map.empty() && !TclUtil::alterJsonConfig(config_json_path, config_map)) {
    return 0;
  }
  return 1;
}

}  // namespace tcl
