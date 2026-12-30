// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#pragma once

#include <cstdint>
#include <string>

namespace eccdb {

enum class DesignPropertyType : uint8_t
{
  kString,
  kInteger,
  kReal
};

// One DEF + PROPERTY name value occurrence. PROPERTYDEFINITIONS is a separate
// schema concern from this reusable value type.
struct DesignProperty
{
  std::string name;
  std::string value;
  DesignPropertyType type = DesignPropertyType::kString;
};

enum class DesignAxis : uint8_t
{
  kX,
  kY
};

[[nodiscard]] inline bool isValidDesignAxis(DesignAxis axis) noexcept
{
  return axis == DesignAxis::kX || axis == DesignAxis::kY;
}

}  // namespace eccdb
