// SPDX-License-Identifier: MulanPSL-2.0

#pragma once

#include <algorithm>
#include <cstddef>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>

namespace eccdb::detail {

template <typename Registry, typename Component>
void replaceWithRollback(Registry& registry, typename Registry::entity_type entity, Component& replacement)
{
  static_assert(std::is_nothrow_swappable_v<Component>);
  try {
    registry.template patch<Component>(entity, [&](Component& current) noexcept { std::swap(current, replacement); });
  } catch (...) {
    if (auto* current = registry.template try_get<Component>(entity)) {
      std::swap(*current, replacement);
    }
    throw;
  }
}

template <typename Map>
void reserveDenseMapInsert(Map& map)
{
  const auto next_size = map.size() + 1u;
  const auto bucket_capacity = static_cast<std::size_t>(static_cast<float>(map.bucket_count()) * map.max_load_factor());
  if (next_size > bucket_capacity) {
    map.reserve(std::max(next_size, map.size() * 2u));
  }
}

template <typename T>
void reserveAppendSlot(std::vector<T>& values)
{
  if (values.size() != values.capacity()) return;

  const auto size = values.size();
  const auto maximum = values.max_size();
  if (size == maximum) throw std::length_error("vector has no append capacity");

  // A vector close to max_size cannot double. Reserving the single required
  // slot avoids overflow and avoids requesting an unnecessarily huge buffer.
  const auto next_capacity = size == 0u ? 1u : (size > maximum / 2u ? size + 1u : size * 2u);
  values.reserve(next_capacity);
}

}  // namespace eccdb::detail
