// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <atomic>
#include <cstddef>
#include <vector>

namespace eccdb {

template <class Id>
struct SpatialQueryPrefix
{
  std::vector<Id> handles;
  bool truncated = false;
  bool cancelled = false;
};

namespace detail {

inline constexpr std::size_t kSpatialCancelInterval = 4096;

inline bool spatialQueryCancelled(const std::atomic<bool>* cancel) noexcept
{
  return cancel && cancel->load(std::memory_order_relaxed);
}

}  // namespace detail
}  // namespace eccdb
