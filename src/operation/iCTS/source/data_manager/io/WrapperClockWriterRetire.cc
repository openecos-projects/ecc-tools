// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You may use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO, NON-INFRINGEMENT,
// FITNESS FOR A PARTICULAR PURPOSE, OR NONINFRINGEMENT.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
/**
 * @file WrapperClockWriterRetire.cc
 * @brief Pre-retirement notification for destructive iDB clock writeback operations.
 */

#include "WrapperClockWriterRetire.hh"

#include <array>
#include <vector>

#include "IdbDesign.h"
#include "IdbInstance.h"
#include "IdbNet.h"
#include "IdbPins.h"

namespace icts {

auto AttachIdbPinToClockTreeNet(idb::IdbDesign* idb_design, idb::IdbNet* idb_net, idb::IdbPin* idb_pin) -> bool
{
  return idb_design != nullptr && idb_net != nullptr && idb_pin != nullptr && idb_design->connectPinToNet(idb_pin, idb_net);
}

auto DetachIdbNetPins(idb::IdbDesign* idb_design, idb::IdbNet* idb_net) -> void
{
  if (idb_design != nullptr && idb_net != nullptr) {
    idb_design->disconnectAllPinsFromNet(idb_net);
  }
}

auto WrapperClockWriterRetire::notify(idb::IdbInstance* instance) -> void
{
  if (_callback == nullptr || instance == nullptr || instance->get_pin_list() == nullptr) {
    return;
  }
  std::vector<const idb::IdbPin*> pins;
  pins.reserve(instance->get_pin_list()->get_pin_list().size());
  for (auto* pin : instance->get_pin_list()->get_pin_list()) {
    if (pin != nullptr) {
      pins.push_back(pin);
    }
  }
  _callback(std::span<const idb::IdbPin* const>{pins}, std::span<const idb::IdbNet* const>{});
}

auto WrapperClockWriterRetire::notify(idb::IdbNet* net) -> void
{
  if (_callback == nullptr || net == nullptr) {
    return;
  }
  const std::array<const idb::IdbNet*, 1U> nets{net};
  _callback(std::span<const idb::IdbPin* const>{}, std::span<const idb::IdbNet* const>{nets});
}

}  // namespace icts
