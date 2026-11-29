// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <eccdb_c/eccdb_types.h>

#include <cstdint>
#include <stdexcept>
#include <string_view>

namespace eccdb::sdk {

class Error : public std::runtime_error
{
 public:
  explicit Error(eccdb_status_t status) : Error(status, eccdb_last_error_message()) {}
  Error(eccdb_status_t status, const char* message) : std::runtime_error(message), _status(status) {}

  [[nodiscard]] eccdb_status_t status() const noexcept { return _status; }

 private:
  eccdb_status_t _status;
};

inline void checkStatus(eccdb_status_t status)
{
  if (status != ECCDB_OK) {
    throw Error(status);
  }
}

namespace detail {

template <class T, class Function, class... Args>
T read(Function function, Args... args)
{
  T value{};
  checkStatus(function(args..., &value));
  return value;
}

inline std::uint32_t abiCount(std::size_t size)
{
  if (size > UINT32_MAX) {
    throw Error(ECCDB_ERR_INVALID_ARGUMENT, "size exceeds the EccDB ABI limit");
  }
  return static_cast<std::uint32_t>(size);
}

inline eccdb_str_view_t abiString(std::string_view value)
{
  return {value.data(), abiCount(value.size())};
}

inline std::string_view stringView(eccdb_str_view_t value) noexcept
{
  return value.len == 0 ? std::string_view{} : std::string_view(value.data, value.len);
}

}  // namespace detail
}  // namespace eccdb::sdk
