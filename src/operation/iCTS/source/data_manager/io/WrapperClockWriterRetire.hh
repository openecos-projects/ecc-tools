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
 * @file WrapperClockWriterRetire.hh
 * @brief Pre-retirement notification for destructive iDB clock writeback operations.
 */

#pragma once

#include "Wrapper.hh"

namespace idb {
class IdbDesign;
class IdbInstance;
class IdbNet;
class IdbPin;
}  // namespace idb

namespace icts {

auto AttachIdbPinToClockTreeNet(idb::IdbDesign* idb_design, idb::IdbNet* idb_net, idb::IdbPin* idb_pin) -> bool;
auto DetachIdbNetPins(idb::IdbDesign* idb_design, idb::IdbNet* idb_net) -> void;

class WrapperClockWriterRetire
{
 public:
  explicit WrapperClockWriterRetire(IdbObjectRetireCallback callback) : _callback(std::move(callback)) {}

  auto notify(idb::IdbInstance* instance) -> void;
  auto notify(idb::IdbNet* net) -> void;

 private:
  IdbObjectRetireCallback _callback;
};

}  // namespace icts
