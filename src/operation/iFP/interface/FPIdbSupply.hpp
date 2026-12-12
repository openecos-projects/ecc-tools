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
#pragma once

#include <algorithm>

#include "Config.hpp"
#include "IdbNet.h"
#include "IdbPins.h"
#include "IdbSpecialNet.h"
#include "IdbTerm.h"

namespace ifp::detail {

inline bool isConfiguredSupply(const Config& config, const std::string& name)
{
  return !name.empty()
         && (name == config.core_power_net || name == config.core_ground_net
             || std::any_of(config.pg_connect_list.begin(), config.pg_connect_list.end(),
                            [&](const PGGlobalConnect& rule) { return rule.get_net_name() == name; }));
}

inline bool isSupplyNet(const idb::IdbSpecialNet& net, const Config& config)
{
  return net.get_connect_type() == idb::IdbConnectType::kPower || net.get_connect_type() == idb::IdbConnectType::kGround
         || isConfiguredSupply(config, net.get_net_name());
}

inline bool isPGIOPin(idb::IdbPin& pin, const Config& config)
{
  if (auto* special = pin.get_special_net(); special != nullptr) {
    auto* term = pin.get_term();
    if (isSupplyNet(*special, config) || (term != nullptr && (term->is_power() || term->is_ground()))) {
      return true;
    }
  }
  auto* regular = pin.get_net();
  return regular != nullptr && isConfiguredSupply(config, regular->get_net_name());
}

}  // namespace ifp::detail
