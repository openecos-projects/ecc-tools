// SPDX-License-Identifier: MulanPSL-2.0

#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

#include "design/netlist/model/NetlistComponents.h"
#include "library/master_term/model/MasterTermComponents.h"

namespace eccdb {

class PhysicalDesignService;

}  // namespace eccdb

namespace eccdb::adapter::icts::detail {

struct NativeEndpoint
{
  bool is_instance = false;
  DesignInstanceTermId instance_term;
  DesignBlockTermId block_term;
  LibraryMasterTermDirection instance_direction = LibraryMasterTermDirection::kNone;
  DesignBlockTermDirection block_direction = DesignBlockTermDirection::kNone;
  std::string debug_name;
  Point location;
  std::string cell_master;
  std::string port_name;
};

auto resolveDriverIndex(const std::vector<NativeEndpoint>& endpoints) -> std::optional<std::size_t>;
auto averageInstancePinLocationLikeIdb(const PhysicalDesignService& physical, DesignInstanceTermId pin, Point fallback) -> Point;
auto averageBlockPinLocation(const PhysicalDesignService& physical, DesignBlockTermId pin, Point fallback) -> Point;

}  // namespace eccdb::adapter::icts::detail
