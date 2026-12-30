// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#pragma once

#include <cstdint>

namespace eccdb {

enum class DesignOrientation : uint8_t
{
  kN,
  kS,
  kE,
  kW,
  kFN,
  kFS,
  kFE,
  kFW,
};

[[nodiscard]] inline bool isValidDesignOrientation(DesignOrientation orientation) noexcept
{
  switch (orientation) {
    case DesignOrientation::kN:
    case DesignOrientation::kS:
    case DesignOrientation::kE:
    case DesignOrientation::kW:
    case DesignOrientation::kFN:
    case DesignOrientation::kFS:
    case DesignOrientation::kFE:
    case DesignOrientation::kFW:
      return true;
  }
  return false;
}

[[nodiscard]] inline bool isQuarterTurnOrientation(DesignOrientation orientation) noexcept
{
  return orientation == DesignOrientation::kE || orientation == DesignOrientation::kW || orientation == DesignOrientation::kFE
         || orientation == DesignOrientation::kFW;
}

}  // namespace eccdb
