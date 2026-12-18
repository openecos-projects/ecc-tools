// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, EITHER EXPRESS OR IMPLIED, INCLUDING
// BUT NOT LIMITED TO NON-INFRINGEMENT, MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#include "ScriptEngine.hh"
#include "ecos_native/CrashSignalHandler.hpp"
#include "ecos_native/ToolResultWriter.hpp"
#include "utility/logger/Logger.hpp"
#include "py_register_config.h"
#include "py_register_feature.h"
#include "py_register_flow.h"
#include "py_register_icts.h"
#include "py_register_idb.h"
#include "py_register_idrc.h"
#include "py_register_ifp.h"
#include "py_register_iemir.h"
#include "py_register_ilvs.h"
#include "py_register_imp.h"
#include "py_register_irt.h"
#include "py_register_ircx.h"
#include "py_register_ista.h"
#include "py_register_ipw.h"
#include "py_register_imj.h"
#include "py_register_report.h"
#include "python_module.h"

#include <cstdlib>
#include <stdexcept>
#include <string>

namespace python_interface {

// Structured module-local native exception bridged across pybind11 without ABI coupling (S8).
class NativeToolError : public std::runtime_error {
 public:
  NativeToolError(std::string rule_id, std::string substage, std::string message)
      : std::runtime_error(message),
        rule_id_(std::move(rule_id)),
        substage_(std::move(substage)) {}

  const std::string& rule_id() const noexcept { return rule_id_; }
  const std::string& substage() const noexcept { return substage_; }

 private:
  std::string rule_id_;
  std::string substage_;
};

static PyObject* g_native_tool_error_type = nullptr;

PYBIND11_MODULE(ecc_py, m)
{
  // Module-local exception types with structured rule_id / substage attributes (P0-R01 / P1-N10).
  static py::exception<NativeToolError> native_exc(m, "NativeToolError", PyExc_RuntimeError);
  g_native_tool_error_type = native_exc.ptr();
  py::register_local_exception_translator([](std::exception_ptr p) {
    try {
      if (p) std::rethrow_exception(p);
    } catch (const ecc::LoggerToolError& e) {
      if (g_native_tool_error_type != nullptr) {
        py::object py_err = py::handle(g_native_tool_error_type)(e.what());
        py_err.attr("rule_id") = py::str(e.rule_id());
        py_err.attr("substage") = py::str(e.substage());
        PyErr_SetObject(g_native_tool_error_type, py_err.ptr());
      } else {
        PyErr_SetString(PyExc_RuntimeError, e.what());
      }
    } catch (const NativeToolError& e) {
      if (g_native_tool_error_type != nullptr) {
        py::object py_err = py::handle(g_native_tool_error_type)(e.what());
        py_err.attr("rule_id") = py::str(e.rule_id());
        py_err.attr("substage") = py::str(e.substage());
        PyErr_SetObject(g_native_tool_error_type, py_err.ptr());
      } else {
        PyErr_SetString(PyExc_RuntimeError, e.what());
      }
    }
  });

  m.def(
      "install_crash_handler",
      [](const std::string& crash_raw_path, bool disable_core) -> bool {
        const char* p = crash_raw_path.empty() ? std::getenv("ECOS_CRASH_RAW_PATH") : crash_raw_path.c_str();
        return ecos::diag::CrashSignalGuard::InstallProcessHandlers(p, disable_core);
      },
      py::arg("crash_raw_path") = "",
      py::arg("disable_core") = true,
      "Install async-signal-safe per-thread crash fact capture (FIFO path or no-pipe) and enforce RLIMIT_CORE=0.");

  m.def(
      "install_crash_handler_fd",
      [](int pipe_fd, bool disable_core) -> bool {
        return ecos::diag::CrashSignalGuard::InstallWithPipeFd(pipe_fd, disable_core);
      },
      py::arg("pipe_fd") = -1,
      py::arg("disable_core") = true,
      "Install async-signal-safe crash fact capture using a supervisor pre-opened non-blocking pipe FD.");

  m.def(
      "set_crash_stage_id",
      [](uint32_t stage_id) { ecos::diag::CrashSignalGuard::SetStageId(stage_id); },
      py::arg("stage_id"),
      "Record numeric stage identifier for async-signal-safe crash attribution.");

  register_config(m);
  register_flow(m);
  register_icts(m);
  register_idb(m);
  register_idb_op(m);
  register_idrc(m);
  register_ifp(m);
  register_iemir(m);
  register_ilvs(m);
  register_imp(m);
  register_irt(m);
  register_ircx(m);
  register_ista(m);
  register_ipw(m);
  register_imj(m);
  register_report(m);
  register_feature(m);
}

}  // namespace python_interface
