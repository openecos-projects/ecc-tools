// SPDX-License-Identifier: MulanPSL-2.0

#include <atomic>
#include <cstdio>

#include "c_internal.h"

namespace {
thread_local char last_error[1024];
}

void eccdb::c_api::setError(const char* message) noexcept
{
  std::snprintf(last_error, sizeof(last_error), "%s", message);
}

uint64_t eccdb::c_api::nextToken()
{
  static std::atomic<uint64_t> counter{1};
  auto value = counter.load(std::memory_order_relaxed);
  do {
    require(value < UINTPTR_MAX, "handle space exhausted", ECCDB_ERR_INTERNAL);
  } while (!counter.compare_exchange_weak(value, value + 1, std::memory_order_relaxed));
  return value;
}

uint32_t eccdb_abi_version(void)
{
  return (ECCDB_C_ABI_MAJOR << 16) | ECCDB_C_ABI_MINOR;
}

const char* eccdb_last_error_message(void)
{
  return last_error;
}
