// SPDX-License-Identifier: MulanPSL-2.0

#pragma once

#include <algorithm>
#include <cstddef>

namespace eccdb::detail {

template <typename Map>
void reserveDenseMapInsert(Map& map)
{
  const auto next_size = map.size() + 1u;
  const auto bucket_capacity = static_cast<std::size_t>(static_cast<float>(map.bucket_count()) * map.max_load_factor());
  if (next_size > bucket_capacity) {
    map.reserve(std::max(next_size, map.size() * 2u));
  }
}

}  // namespace eccdb::detail
