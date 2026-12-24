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
#ifndef IEDA_PY_IMP_BUFFER_MASTER_H
#define IEDA_PY_IMP_BUFFER_MASTER_H

#include <memory>
#include <string>
#include <unordered_map>
#include <variant>

#include "IdbCellMaster.h"
#include "idm.h"

namespace python_interface {

struct BufferPins
{
  std::string input;
  std::string output;

  bool operator==(const BufferPins& other) const = default;
};

struct ResolvedBufferMaster
{
  idb::IdbCellMaster* master = nullptr;
  BufferPins pins;
};

struct BufferValidationError
{
  std::string code;
  std::string reason;
};

using BufferMasterResult = std::variant<ResolvedBufferMaster, BufferValidationError>;

class BufferMasterResolver
{
 public:
  explicit BufferMasterResolver(std::shared_ptr<const idm::RawLibertyGeneration> liberty_generation);

  bool has_liberty() const;
  BufferMasterResult resolve(idb::IdbCellMaster* master);

 private:
  BufferMasterResult resolve_uncached(idb::IdbCellMaster* master) const;

  std::shared_ptr<const idm::RawLibertyGeneration> _liberty_generation;
  std::unordered_map<idb::IdbCellMaster*, BufferMasterResult> _cache;
};

}  // namespace python_interface

#endif
