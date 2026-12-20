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
#include "py_ipw.h"

#include "PWInterface.hpp"
#include "py_path_utils.h"
#include "utility/ecos_diag/NativeToolError.hpp"

namespace python_interface {

bool initPW(const std::optional<std::filesystem::path>& config, std::map<std::string, std::string>& config_dict)
{
  const std::string config_ = path_or_empty(config);
  std::map<std::string, std::any> config_map;

  if (!config_.empty() && !initPwConfigMapByJSON(config_, config_map)) {
    throw ecos::diag::NativeToolError("artifact.missing", "init_pw", "Cannot open PW configuration file: " + config_);
  }
  initPwConfigMapByDict(config_dict, config_map);
  PWI.initPW(config_map);
  return true;
}

ecc::PowerDataset runPW(const std::string& mode, std::optional<double> window_ns)
{
  return PWI.runPW(ecc::parsePowerMode(mode), window_ns);
}

bool destroyPW()
{
  PWI.destroyPW();
  return true;
}

}  // namespace python_interface
