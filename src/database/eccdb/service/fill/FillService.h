// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#pragma once

#include "context/DatabaseContext.h"
#include "design/fill/model/FillComponents.h"

namespace eccdb {

class FillService
{
 public:
  explicit FillService(DatabaseContext& context) noexcept : _context(context) {}

  [[nodiscard]] DesignFillId createFill(DesignFill fill);
  void updateFill(DesignFillId id, DesignFill fill);
  [[nodiscard]] bool destroyFill(DesignFillId id);

 private:
  DatabaseContext& _context;
};

}  // namespace eccdb
