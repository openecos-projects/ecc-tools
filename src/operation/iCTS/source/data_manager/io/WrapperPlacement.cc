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
/**
 * @file WrapperPlacement.cc
 * @brief Read-only row/site, placed footprint and placement-constraint extraction.
 */
#include <algorithm>

#include "CtsDesignSource.hh"
#include "Wrapper.hh"

namespace icts {

auto Wrapper::queryInstOrientation(const std::string& name) const -> std::optional<CellOrientation>
{
  return _source ? _source->queryInstOrientation(name) : std::nullopt;
}

auto Wrapper::queryClockPlacementEnvironment(bool footprints_only) const -> std::optional<CellPlacementEnvironment>
{
  return _source ? _source->queryClockPlacementEnvironment(footprints_only) : std::nullopt;
}

auto Wrapper::queryInstFenceRects(const std::string& inst_name) const -> std::optional<std::vector<Rect<int>>>
{
  const auto fence_regions = _source ? _source->queryFenceRegions() : std::nullopt;
  if (!fence_regions.has_value()) {
    return std::nullopt;
  }
  const std::vector<Rect<int>>* matched = nullptr;
  for (const auto& fence : *fence_regions) {
    if (!std::ranges::binary_search(fence.inst_names, inst_name)) {
      continue;
    }
    if (matched != nullptr) {
      return std::nullopt;
    }
    matched = &fence.rects;
  }
  if (matched == nullptr) {
    return std::vector<Rect<int>>{};
  }
  if (matched->empty()) {
    return std::nullopt;
  }
  return *matched;
}

}  // namespace icts
