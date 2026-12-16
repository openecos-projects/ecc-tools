#include "sfs/core/Status.hpp"

namespace sfs {

std::string_view error_code_name(ErrorCode code) noexcept {
  switch (code) {
    case ErrorCode::Ok:
      return "Ok";
    case ErrorCode::InvalidGeometry:
      return "InvalidGeometry";
    case ErrorCode::InvalidDielectric:
      return "InvalidDielectric";
    case ErrorCode::InvalidBoundary:
      return "InvalidBoundary";
    case ErrorCode::InvalidConfig:
      return "InvalidConfig";
    case ErrorCode::UnsupportedFeature:
      return "UnsupportedFeature";
    case ErrorCode::IndexOutOfRange:
      return "IndexOutOfRange";
    case ErrorCode::UninitializedState:
      return "UninitializedState";
    case ErrorCode::BackendUnavailable:
      return "BackendUnavailable";
    case ErrorCode::NumericalBreakdown:
      return "NumericalBreakdown";
  }
  return "UnknownError";
}

[[noreturn]] void throw_status_error(const Status& status) {
  const std::string msg = status.message.empty()
                              ? std::string("sfs error: ") + std::string(error_code_name(status.code))
                              : status.message;

  switch (status.code) {
    case ErrorCode::Ok:
    case ErrorCode::InvalidGeometry:
    case ErrorCode::InvalidDielectric:
    case ErrorCode::InvalidBoundary:
    case ErrorCode::InvalidConfig:
    case ErrorCode::UnsupportedFeature:
      throw InvalidArgumentError(status.code, msg);
    case ErrorCode::IndexOutOfRange:
      throw OutOfRangeError(status.code, msg);
    case ErrorCode::UninitializedState:
      throw LogicStateError(status.code, msg);
    case ErrorCode::BackendUnavailable:
    case ErrorCode::NumericalBreakdown:
      throw RuntimeSolverError(status.code, msg);
  }
  throw RuntimeSolverError(status.code, msg);
}

}  // namespace sfs
