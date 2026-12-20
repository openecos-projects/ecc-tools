// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <pybind11/pybind11.h>

#include <stdexcept>
#include <utility>

#include "json.hpp"
#include "utility/logger/NativeOperation.hpp"

namespace python_interface {
namespace {

// Wrap the native invocation only. pybind11 still owns argument conversion,
// keyword validation and return-value conversion, including __fspath__.
class NativeBindings
{
 public:
  explicit NativeBindings(pybind11::module& module, const char* failure_code = "tool.unclassified_failure")
      : module_(module), failure_code_(failure_code)
  {
  }

  template <typename Result, typename... Args, typename... Options>
  void def(const char* name, Result (*function)(Args...), const Options&... options) const
  {
    module_.def(
        name,
        [name, function, code = failure_code_](Args... args) -> Result {
          ecc::NativeOperation operation(name);
          try {
            return function(std::forward<Args>(args)...);
          } catch (const ecos::diag::NativeToolError&) {
            throw;
          } catch (const pybind11::builtin_exception&) {
            throw;
          } catch (const std::invalid_argument& e) {
            throw ecos::diag::NativeArgumentError("input.invalid_argument", name, e.what());
          } catch (const nlohmann::json::exception& e) {
            throw ecos::diag::NativeToolError("artifact.corrupt_or_stale", name, e.what());
          } catch (const std::logic_error& e) {
            throw ecos::diag::NativeToolError(code, name, e.what());
          } catch (const std::runtime_error& e) {
            throw ecos::diag::NativeToolError(code, name, e.what());
          }
        },
        options...);
  }

 private:
  pybind11::module& module_;
  const char* failure_code_;
};

}  // namespace
}  // namespace python_interface
