// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#pragma once

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>

#include "tech/layer/TechLayerTypes.h"

namespace eccdb::lef_detail::property_parsing {

inline std::string upper(std::string value)
{
  std::transform(value.begin(), value.end(), value.begin(),
                 [](unsigned char character) { return static_cast<char>(std::toupper(character)); });
  return value;
}

inline int32_t toSignedDatabaseUnits(double value, int32_t units, const char* field)
{
  if (units <= 0) {
    throw std::invalid_argument("database units per micron must be positive");
  }
  if (!std::isfinite(value)) {
    throw std::runtime_error(std::string(field) + " must be finite");
  }
  const auto scaled = value * static_cast<double>(units);
  if (!std::isfinite(scaled) || scaled < static_cast<double>(std::numeric_limits<int32_t>::min())
      || scaled > static_cast<double>(std::numeric_limits<int32_t>::max())) {
    throw std::runtime_error(std::string(field) + " is outside int32 DBU range");
  }
  return static_cast<int32_t>(std::llround(scaled));
}

inline int32_t toDatabaseUnits(double value, int32_t units, const char* field)
{
  if (value < 0.0) {
    throw std::runtime_error(std::string(field) + " must be non-negative");
  }
  return toSignedDatabaseUnits(value, units, field);
}

template <typename Parser, typename Value>
void requireParsed(const TechProperty& property, Parser&& parser, Value& value)
{
  auto text = property.value;
  const auto last = text.find_last_not_of(" \t\r\n");
  if (last == std::string::npos || text[last] != ';') {
    text += " ;";
  }
  if (!parser(text.cbegin(), text.cend(), value)) {
    throw std::runtime_error("failed to parse " + property.name + " property");
  }
}

inline CutLayerSide cutSide(std::string_view value) noexcept
{
  if (value == "ABOVE") {
    return CutLayerSide::kAbove;
  }
  if (value == "BELOW") {
    return CutLayerSide::kBelow;
  }
  return CutLayerSide::kUnknown;
}

}  // namespace eccdb::lef_detail::property_parsing
