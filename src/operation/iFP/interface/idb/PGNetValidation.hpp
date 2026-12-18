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

#include "Config.hpp"
#include "IdbDesign.h"
#include "IdbNet.h"
#include "IdbSpecialNet.h"
#include "Logger.hpp"

namespace ifp {

inline bool matchesPhysicalSupply(const idb::IdbNet& logical, const idb::IdbSpecialNet* supply)
{
  if (!supply || (supply->get_connect_type() != idb::IdbConnectType::kPower && supply->get_connect_type() != idb::IdbConnectType::kGround)) {
    return false;
  }
  return logical.get_connect_type() == supply->get_connect_type()
         || (logical.has_special_def_section() && logical.get_declared_connect_type() == idb::IdbConnectType::kNone);
}

inline void validateSupplyName(idb::IdbDesign& design, const std::string& name, idb::IdbConnectType expected)
{
  using Type = idb::IdbConnectType;
  if (name.empty()) {
    return;
  }
  auto* supply = design.get_special_net_list()->find_net(name);
  if (supply && supply->get_connect_type() != Type::kNone && expected != Type::kNone && supply->get_connect_type() != expected) {
    FPLOG.error(Loc::current(), "Conflicting PG types for '", name, "'.");
  }
  auto* logical = design.get_net_list()->find_net(name);
  if (!logical) {
    return;
  }
  // A Verilog supply can initially be a plain unrouted signal, including after
  // passing through an intermediate pre-PDN DEF (pre_floorplan -> DEF -> post_floorplan).
  // Only unrouted aliases without an existing SPECIALNETS entry can be removed
  // after checking PG terminal coverage in outputPGNetList().
  const auto type = logical->get_connect_type();
  const bool alias = (type == Type::kNone || type == Type::kSignal) && !logical->has_special_def_section() && !logical->has_special_wires()
                     && logical->get_segment_num() == 0 && (!logical->has_regular_def_section() || supply == nullptr);
  const bool matching_pg = (logical->is_pdn() && type == expected) || matchesPhysicalSupply(*logical, supply);
  if (!alias && !matching_pg) {
    FPLOG.error(Loc::current(), "SPECIALNETS/NETS name conflict: '", name, "'.");
  }
}

inline void validateConfiguredSupplies(idb::IdbDesign& design, const Config& config)
{
  using Type = idb::IdbConnectType;
  validateSupplyName(design, config.core_power_net, Type::kPower);
  validateSupplyName(design, config.core_ground_net, Type::kGround);
  for (const auto& rule : config.pg_connect_list) {
    validateSupplyName(design, rule.get_net_name(), rule.get_net_type() == PGNetType::kPower ? Type::kPower : Type::kGround);
  }
}

}  // namespace ifp
