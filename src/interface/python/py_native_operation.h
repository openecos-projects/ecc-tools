// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <pybind11/pybind11.h>

#include <cstdlib>
#include <string>

#include "ecos_native/ToolResultWriter.hpp"
#include "json.hpp"
#include "utility/logger/NativeOperation.hpp"

namespace python_interface {

inline void publishNativeResult(const char* operation, const ecos::diag::NativeToolError* failure)
{
  using namespace ecos::diag;
  // Corner workers set identity variables but publish their own completion
  // after teardown. Only publish when the supervisor provided a destination.
  if (!std::getenv("ECOS_TOOL_RESULT_DIR_FD") && !std::getenv("ECOS_TOOL_RESULT_PATH"))
    return;
  auto identity = [](const char* key, const char* fallback) {
    const auto* value = std::getenv(key);
    return value ? value : fallback;
  };
  ToolResultPayload result;
  result.attempt_id = identity("ECOS_ATTEMPT_ID", "local");
  result.invocation_id = identity("ECOS_INVOCATION_ID", operation);
  result.pass_id = identity("ECOS_PASS_ID", "");
  result.tool_id = "ecc";
  result.status = failure ? "failed" : "ok";
  if (failure) {
    result.observations.push_back({.rule_id = failure->rule_id(), .substage = failure->substage(), .summary = failure->what()});
  }
  std::string error;
  if (!ToolResultWriter::PublishFromEnv(result, error) && !failure)
    throw NativeToolError("tool.result_publish_failed", operation, error);
}

// Keep argument and return conversion at the pybind11 boundary. Preserve
// typed native diagnostics, including the original engine substage.
template <class Invoke>
pybind11::object nativeOperation(const std::string& name, Invoke invoke)
{
  using namespace ecos::diag;
  ecc::NativeOperation scope(name.c_str());
  pybind11::object result;
  try {
    try {
      result = invoke();
    } catch (const NativeToolError&) {
      throw;
    } catch (const pybind11::builtin_exception&) {
      throw;
    } catch (const pybind11::error_already_set&) {
      throw;
    } catch (const std::invalid_argument& error) {
      throw NativeArgumentError("input.invalid_argument", name, error.what());
    } catch (const nlohmann::json::exception& error) {
      throw NativeToolError("artifact.corrupt_or_stale", name, error.what());
    } catch (const std::exception& error) {
      throw NativeToolError("tool.unclassified_failure", name, error.what());
    }
  } catch (const NativeToolError& error) {
    publishNativeResult(name.c_str(), &error);
    throw;
  }
  publishNativeResult(name.c_str(), nullptr);
  return result;
}

}  // namespace python_interface
