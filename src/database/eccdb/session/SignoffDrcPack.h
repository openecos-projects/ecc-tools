// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#pragma once

#include <vector>

#include "common/GeometryTypes.h"
#include "common/SymbolTable.h"
#include "session/DomainPack.h"

namespace eccdb {

struct SignoffDrcViolation
{
  Rect bounds;
  SymbolId type = SymbolId::kInvalid;
  SymbolId layer = SymbolId::kInvalid;
  // iDRC report indices are retained as signed values, including -1.
  std::vector<int32_t> net_indices;
  int32_t required_size = 0;
  bool is_routing = true;
};

class SignoffDrcPack final : public DomainPack
{
 public:
  static constexpr auto kKind = DomainPackKind::kSignoff;
  [[nodiscard]] DomainPackKind kind() const noexcept override { return kKind; }

  std::vector<SignoffDrcViolation> violations;

 private:
  void clearRecords() noexcept override { violations.clear(); }
};

}  // namespace eccdb
