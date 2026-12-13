// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include "fill/FillService.h"

#include <array>
#include <utility>

#include "design/DesignStore.h"

namespace eccdb {

DesignFillId FillService::createFill(DesignFill fill)
{
  const auto write = _context.writeGuard();
  auto& design = _context.design();
  const auto id = design.fillStorage().createFill(std::move(fill));
  const std::array replacements{designFillOwner(id)};
  _context.notifyAfter(DatabaseChange{.domains = DatabaseChangeDomain::kGeometry, .geometry_replacements = replacements});
  return id;
}

void FillService::updateFill(DesignFillId id, DesignFill fill)
{
  const auto write = _context.writeGuard();
  auto& design = _context.design();
  design.fillStorage().updateFill(id, std::move(fill));
  const std::array replacements{designFillOwner(id)};
  _context.notifyAfter(DatabaseChange{.domains = DatabaseChangeDomain::kGeometry, .geometry_replacements = replacements});
}

bool FillService::destroyFill(DesignFillId id)
{
  const auto write = _context.writeGuard();
  auto& design = _context.design();
  if (!design.fillStorage().destroyFill(id)) return false;
  const std::array replacements{designFillOwner(id)};
  _context.notifyAfter(DatabaseChange{.domains = DatabaseChangeDomain::kGeometry, .geometry_replacements = replacements});
  return true;
}

}  // namespace eccdb
