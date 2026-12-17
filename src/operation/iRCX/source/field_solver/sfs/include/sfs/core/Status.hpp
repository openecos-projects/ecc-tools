#pragma once

#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace sfs {

enum class ErrorCode : std::uint32_t {
  Ok = 0,
  InvalidGeometry,
  InvalidDielectric,
  InvalidBoundary,
  InvalidConfig,
  UnsupportedFeature,
  IndexOutOfRange,
  UninitializedState,
  BackendUnavailable,
  NumericalBreakdown
};

std::string_view error_code_name(ErrorCode code) noexcept;

struct Status {
  ErrorCode code = ErrorCode::Ok;
  std::string message;

  Status() noexcept = default;
  Status(ErrorCode code_, std::string message_)
      : code(code_), message(std::move(message_)) {}

  constexpr bool ok() const noexcept { return code == ErrorCode::Ok; }
  constexpr explicit operator bool() const noexcept { return ok(); }

  static Status success() noexcept { return {}; }
  static Status error(ErrorCode c, std::string msg) { return Status(c, std::move(msg)); }
};

class InvalidArgumentError : public std::invalid_argument {
 public:
  InvalidArgumentError(ErrorCode code, const std::string& msg)
      : std::invalid_argument(msg), _code(code) {}
  ErrorCode error_code() const noexcept { return _code; }

 private:
  ErrorCode _code;
};

class OutOfRangeError : public std::out_of_range {
 public:
  OutOfRangeError(ErrorCode code, const std::string& msg)
      : std::out_of_range(msg), _code(code) {}
  ErrorCode error_code() const noexcept { return _code; }

 private:
  ErrorCode _code;
};

class LogicStateError : public std::logic_error {
 public:
  LogicStateError(ErrorCode code, const std::string& msg)
      : std::logic_error(msg), _code(code) {}
  ErrorCode error_code() const noexcept { return _code; }

 private:
  ErrorCode _code;
};

class RuntimeSolverError : public std::runtime_error {
 public:
  RuntimeSolverError(ErrorCode code, const std::string& msg)
      : std::runtime_error(msg), _code(code) {}
  ErrorCode error_code() const noexcept { return _code; }

 private:
  ErrorCode _code;
};

[[noreturn]] void throw_status_error(const Status& status);

inline void ensure_ok(const Status& status) {
  if (!status.ok()) {
    throw_status_error(status);
  }
}

}  // namespace sfs
