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
#include <cstdlib>
#include <cstring>
#include <exception>
#include <string>

#include "ScriptEngine.hh"
#include "ecos_native/CrashSignalHandler.hpp"
#include "py_register_config.h"
#include "py_register_feature.h"
#include "py_register_flow.h"
#include "py_register_icts.h"
#include "py_register_idb.h"
#include "py_register_idrc.h"
#include "py_register_iemir.h"
#include "py_register_ifp.h"
#include "py_register_ilvs.h"
#include "py_register_imj.h"
#include "py_register_imp.h"
#include "py_register_ipw.h"
#include "py_register_ircx.h"
#include "py_register_irt.h"
#include "py_register_ista.h"
#include "py_register_report.h"
#include "python_module.h"
#include "utility/ecos_diag/NativeToolError.hpp"

namespace python_interface {

// Replacing invalid POSIX path bytes with U+FFFD can expand a bounded message.
// Limit the encoded result again, dropping only a partial final character.
static py::str nativeMessage(const char* message)
{
  auto text = py::reinterpret_steal<py::str>(PyUnicode_DecodeUTF8(message, std::strlen(message), "replace"));
  Py_ssize_t length = 0;
  const char* utf8 = text ? PyUnicode_AsUTF8AndSize(text.ptr(), &length) : nullptr;
  constexpr Py_ssize_t limit = ecos::diag::NativeToolError::kMaxMessageBytes;
  if (!utf8) {
    throw py::error_already_set();
  }
  if (length > limit) {
    return py::reinterpret_steal<py::str>(PyUnicode_DecodeUTF8(utf8, limit, "ignore"));
  }
  return text;
}

PYBIND11_MODULE(ecc_py, m)
{
  using ecos::diag::NativeArgumentError;
  using ecos::diag::NativeToolError;
  static py::exception<NativeToolError> native_error(m, "NativeToolError", PyExc_RuntimeError);
  // run_pw callers already catch ValueError for bad modes and windows.
  static py::exception<NativeArgumentError> argument_error(m, "NativeArgumentError",
                                                           py::make_tuple(native_error, py::handle(PyExc_ValueError)));
  py::register_local_exception_translator([](std::exception_ptr p) {
    try {
      if (p) {
        std::rethrow_exception(p);
      }
    } catch (const NativeToolError& e) {
      py::handle type = dynamic_cast<const NativeArgumentError*>(&e) ? argument_error.ptr() : native_error.ptr();
      auto message = nativeMessage(e.what());
      if (!message) {
        return;
      }
      py::object error = type(message);
      error.attr("canonical_code") = py::str(e.canonical_code());
      error.attr("operation") = py::str(e.operation());
      error.attr("message") = message;
      error.attr("rule_id") = py::str(e.rule_id());
      error.attr("substage") = py::str(e.substage());
      PyErr_SetObject(type.ptr(), error.ptr());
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
