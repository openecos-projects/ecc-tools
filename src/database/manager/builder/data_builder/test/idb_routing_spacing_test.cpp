// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// ***************************************************************************************

#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>

#include "IdbLayer.h"

namespace {

void requireSpacing(idb::IdbLayerRouting& layer, int32_t width, int32_t expected, const std::string& message)
{
  const int32_t spacing = layer.get_spacing_table_from_spacing_list()->get_parallel_spacing(width, 0);
  if (spacing != expected) {
    throw std::runtime_error(message + ": expected " + std::to_string(expected) + ", got " + std::to_string(spacing));
  }
}

void addSpacing(idb::IdbLayerRouting& layer, idb::IdbLayerSpacingType type, int32_t spacing, int32_t min_width = -1, int32_t max_width = -1)
{
  auto* rule = new idb::IdbLayerSpacing();
  rule->set_spacing_type(type);
  rule->set_min_spacing(spacing);
  rule->set_min_width(min_width);
  rule->set_max_width(max_width);
  layer.get_spacing_list()->add_spacing(rule);
}

// SPACING 0.1 ; SPACING 0.12 ENDOFLINE 0.12 WITHIN 0 ;
void testEndOfLineDoesNotReplaceDefaultSpacing()
{
  idb::IdbLayerRouting layer;
  addSpacing(layer, idb::IdbLayerSpacingType::kSpacingDefault, 100);
  addSpacing(layer, idb::IdbLayerSpacingType::kSpacingEndOfLine, 120);
  requireSpacing(layer, 100, 100, "end-of-line spacing must not apply to the default width");
  requireSpacing(layer, 2000, 100, "end-of-line spacing must not apply to wide metal");
}

void testRangeSpacingIsKept()
{
  idb::IdbLayerRouting layer;
  addSpacing(layer, idb::IdbLayerSpacingType::kSpacingEndOfLine, 120);
  addSpacing(layer, idb::IdbLayerSpacingType::kSpacingRange, 500, 1500, 10000);
  addSpacing(layer, idb::IdbLayerSpacingType::kSpacingDefault, 100);
  requireSpacing(layer, 100, 100, "default width must use the default spacing");
  requireSpacing(layer, 2000, 500, "wide metal must use the range spacing");
}

}  // namespace

int main()
{
  try {
    testEndOfLineDoesNotReplaceDefaultSpacing();
    testRangeSpacingIsKept();
  } catch (const std::exception& error) {
    std::cerr << error.what() << std::endl;
    return 1;
  }
  return 0;
}
