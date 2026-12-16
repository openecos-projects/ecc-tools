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

#include "IdbEnum.h"
#include "IdbNet.h"

namespace imj {

// When flattening a bound child, retain attributes already set on the parent.
inline void inheritNetAttributes(idb::IdbNet& target, idb::IdbNet& source)
{
  if (target.get_source_type() == idb::IdbInstanceType::kNone && source.get_source_type() != idb::IdbInstanceType::kNone) {
    target.set_source_type(idb::IdbEnum::GetInstance()->get_instance_property()->get_type_str(source.get_source_type()));
  }
  if (target.get_weight() == 0) {
    target.set_weight(source.get_weight());
  }
  if (target.get_original_net_name().empty()) {
    target.set_original_net_name(source.get_original_net_name());
  }
  if (source.has_regular_def_section()) {
    target.set_has_regular_def_section();
  }
  if (source.has_special_def_section()) {
    target.set_has_special_def_section();
  }
  for (const auto& pattern : source.get_special_pin_patterns()) {
    target.add_special_pin_pattern(pattern);
  }
}

}  // namespace imj
