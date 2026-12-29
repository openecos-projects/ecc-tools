// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <pybind11/pybind11.h>

#include <stdexcept>
#include <string>

#include "json.hpp"
#include "utility/logger/NativeOperation.hpp"

namespace python_interface {

// Keep argument and return conversion at the pybind11 boundary. Preserve
// typed native diagnostics, including the original engine substage.
template <class Invoke>
pybind11::object nativeOperation(const std::string& name, Invoke invoke)
{
  using namespace ecos::diag;
  ecc::NativeOperation scope(name.c_str());
  try {
    return invoke();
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
}

}  // namespace python_interface
