// SPDX-License-Identifier: MulanPSL-2.0

#pragma once

#include <mutex>

namespace eccdb::adapters {

// Native operation interfaces share process-wide singleton state.
inline std::mutex& nativeStageMutex()
{
  static std::mutex mutex;
  return mutex;
}

}  // namespace eccdb::adapters
