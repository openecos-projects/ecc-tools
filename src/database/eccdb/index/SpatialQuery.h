// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace eccdb {

template <class Id>
struct SpatialQueryPrefix
{
  std::vector<Id> handles;
  bool truncated = false;
  bool cancelled = false;
};

struct SpatialCancel
{
  SpatialCancel() = default;
  SpatialCancel(const std::atomic<bool>* flag) : boolean(flag) {}
  explicit SpatialCancel(const volatile int32_t* flag) : integer(flag) {}

  [[nodiscard]] bool requested() const noexcept
  {
    return integer ? __atomic_load_n(integer, __ATOMIC_RELAXED) != 0
                   : boolean && boolean->load(std::memory_order_relaxed);
  }

 private:
  const std::atomic<bool>* boolean = nullptr;
  const volatile int32_t* integer = nullptr;
};

namespace detail {

inline constexpr std::size_t kSpatialCancelInterval = 4096;

inline bool spatialQueryCancelled(SpatialCancel cancel) noexcept
{
  return cancel.requested();
}

}  // namespace detail
}  // namespace eccdb
