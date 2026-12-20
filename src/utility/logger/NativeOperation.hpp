// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <cstdlib>
#include <string_view>

#include "utility/ecos_diag/NativeToolError.hpp"

namespace ecc {

// A binding may call several libraries and re-enter another operation. Attribute
// logger failures to the active call without changing the process environment.
class NativeOperation
{
 public:
  explicit NativeOperation(const char* name) : previous_(current_) { current_ = name; }
  ~NativeOperation() { current_ = previous_; }
  NativeOperation(const NativeOperation&) = delete;
  NativeOperation& operator=(const NativeOperation&) = delete;

  static const char* nameOr(const char* fallback) noexcept { return current_ ? current_ : fallback; }

  static bool throwOnError() noexcept
  {
    if (current_) {
      return true;
    }
    const char* value = std::getenv("ECC_LOGGER_THROW_ON_ERROR");
    const std::string_view flag = value ? value : "";
    return !flag.empty() && flag != "0" && flag != "false" && flag != "FALSE";
  }

 private:
  inline static thread_local const char* current_ = nullptr;
  const char* previous_;
};

}  // namespace ecc
