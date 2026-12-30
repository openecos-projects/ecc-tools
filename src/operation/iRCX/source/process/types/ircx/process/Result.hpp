#pragma once

#include <optional>
#include <string>
#include <utility>

namespace ircx::process {
// Checked results keep the process library independent of application logging.
// A failed operation never exposes a partial value.
template <class T, class Error = std::string>
struct [[nodiscard]] Result
{
  std::optional<T> value;
  Error error{};

  Result(T result) : value(std::move(result)) {}
  Result(Error failure) : error(std::move(failure)) {}
  explicit operator bool() const { return value.has_value(); }
  T& operator*() { return *value; }
  const T& operator*() const { return *value; }
  T* operator->() { return &*value; }
  const T* operator->() const { return &*value; }
};

template <class Error>
struct [[nodiscard]] Result<void, Error>
{
  Error error{};
  bool succeeded = true;

  Result() = default;
  Result(Error failure) : error(std::move(failure)), succeeded(false) {}
  explicit operator bool() const { return succeeded; }
};
}  // namespace ircx::process
