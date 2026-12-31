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
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#include "SdcCommand.hpp"

#include <algorithm>
#include <cstddef>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>

#include "Singleton.hpp"
#include "query/SdcObject.hpp"

#ifndef _WIN32
#include <dlfcn.h>
#endif

#include <cstdlib>
#include <filesystem>

namespace ista {

namespace {

// The python wheel bundles the matching Tcl script library next to the module
// (ecc_tools_bin/tcl8.6, installed by tcl_engine/CMakeLists.txt) because the
// search paths compiled into libtcl only exist on RHEL-like distros (Debian
// uses /usr/share/tcltk). Returns an empty path for unpackaged builds, where
// the system paths apply.
std::filesystem::path getBundledTclLibrary()
{
#ifndef _WIN32
  namespace fs = std::filesystem;
  Dl_info info;
  if (dladdr(reinterpret_cast<void*>(&SdcCommand::getInst), &info) == 0 || info.dli_fname == nullptr) {
    return {};
  }
  const fs::path bundled = fs::path(info.dli_fname).parent_path() / "tcl8.6";
  std::error_code ec;
  return fs::exists(bundled / "init.tcl", ec) ? bundled : fs::path{};
#else
  // No module self-location on Windows; fall back to the system Tcl paths.
  return {};
#endif
}

void setScreenVariables(Tcl_Interp* interp)
{
  // The screening SDC uses Tcl globals. Import the documented environment
  // overrides into the embedded interpreter and clear values left by a
  // previous in-process STA run.
  for (const char* name : {"MCU_MHZ", "MCU_VIEW"}) {
    Tcl_UnsetVar(interp, name, TCL_GLOBAL_ONLY);
    Tcl_ResetResult(interp);
    if (const char* value = std::getenv(name); value != nullptr) {
      Tcl_SetVar(interp, name, value, TCL_GLOBAL_ONLY);
    }
  }
}

}  // namespace

void SdcCommand::initInst()
{
  Singleton<SdcCommand>::initInst();
}

void SdcCommand::initInst(std::initializer_list<Command> commands)
{
  Singleton<SdcCommand>::initInst(commands);
}

SdcCommand& SdcCommand::getInst()
{
  return Singleton<SdcCommand>::getInst();
}

void SdcCommand::destroyInst()
{
  Singleton<SdcCommand>::destroyInst();
}

SdcCommand::SdcCommand()
{
  _interp = Tcl_CreateInterp();
  // An explicit TCL_LIBRARY always wins; only fall back to the bundled
  // scripts when the user has not chosen a script library themselves.
  if (std::getenv("TCL_LIBRARY") == nullptr) {
    const std::filesystem::path bundled_library = getBundledTclLibrary();
    if (!bundled_library.empty()) {
      Tcl_SetVar(_interp, "tcl_library", bundled_library.string().c_str(), TCL_GLOBAL_ONLY);
    }
  }
  if (Tcl_Init(_interp) != TCL_OK) {
    const std::string message = Tcl_GetStringResult(_interp);
    Tcl_DeleteInterp(_interp);
    _interp = nullptr;
    throw std::runtime_error("failed to initialize SDC Tcl interpreter: " + message);
  }
}

SdcCommand::~SdcCommand()
{
  if (_interp != nullptr) {
    Tcl_DeleteInterp(_interp);
  }
}

SdcCommand::SdcCommand(std::initializer_list<Command> commands) : SdcCommand()
{
  registerCommands(commands);
}

bool SdcCommand::isInitialized()
{
  return Singleton<SdcCommand>::isInitialized();
}

namespace {
thread_local bool g_trace_enabled = false;
}

void SdcCommand::setTraceEnabled(bool enabled)
{
  g_trace_enabled = enabled;
}

bool SdcCommand::isTraceEnabled()
{
  return g_trace_enabled;
}

Tcl_Command SdcCommand::createCmd(const char* cmd_name, Tcl_ObjCmdProc* proc, ClientData client_data, Tcl_CmdDeleteProc* delete_proc)
{
  return Tcl_CreateObjCommand(_interp, cmd_name, proc, client_data, delete_proc);
}

void SdcCommand::registerCommands(std::initializer_list<Command> commands)
{
  for (const Command& command : commands) {
    createCmd(command.name, command.proc, command.client_data, command.delete_proc);
  }
}

void SdcCommand::markSelectorCommand(const char* name)
{
  const std::string normalized = std::string(name).starts_with("::") ? std::string(name).substr(2) : std::string(name);
  std::string qualified = "::" + normalized;
  if (Tcl_Command token = Tcl_FindCommand(_interp, qualified.c_str(), nullptr, TCL_GLOBAL_ONLY); token != nullptr)
    _selector_tokens.emplace(normalized, token);
}

bool SdcCommand::isSelectorCommand(std::string_view name) const
{
  if (name.starts_with("::"))
    name.remove_prefix(2);
  return _selector_tokens.contains(std::string(name));
}

void SdcCommand::markConstraintCommand(const char* name)
{
  _constraint_commands.emplace(name);
}

bool SdcCommand::isConstraintCommand(std::string_view name) const
{
  if (name.starts_with("::"))
    name.remove_prefix(2);
  return _constraint_commands.contains(std::string(name));
}

bool SdcCommand::isSelectorInvocation(std::string_view name, Tcl_Command token) const
{
  if (name.starts_with("::"))
    name.remove_prefix(2);
  const auto found = _selector_tokens.find(std::string(name));
  return found != _selector_tokens.end() && found->second == token;
}

void SdcCommand::setIgnoreUnknownCommands(bool ignore)
{
  _ignore_unknown_commands = ignore;
  sdc::SdcObject::allowUnboundObjects(_interp, ignore);
}

int SdcCommand::evalScriptFile(const std::string& file_name)
{
  clearErrors();
  _ignored_commands.clear();
  setScreenVariables(_interp);
  if (!_ignore_unknown_commands) {
    return evaluate(file_name, true);
  }
  clearTrace();
  _trace.mode = trace_mode::kIgnoreUnknown;
  std::ifstream script_file(file_name);
  if (!script_file.is_open()) {
    addError(0, "failed to open SDC file '" + file_name + "'");
    return TCL_ERROR;
  }

  const std::string script((std::istreambuf_iterator<char>(script_file)), std::istreambuf_iterator<char>());
  return evalScript(script);
}

int SdcCommand::evalString(const std::string& command)
{
  clearErrors();
  return evaluate(command, false);
}

int SdcCommand::evalScript(const std::string& script)
{
  clearErrors();
  _ignored_commands.clear();
  int result = TCL_OK;
  std::size_t offset = 0;
  unsigned line_number = 1;

  while (offset < script.size()) {
    Tcl_Parse parse{};
    const char* command_start = script.data() + offset;
    const int parse_result = Tcl_ParseCommand(_interp, command_start, static_cast<int>(script.size() - offset), 0, &parse);
    if (parse_result != TCL_OK) {
      const char* error_start = parse.commandStart != nullptr ? parse.commandStart : command_start;
      const unsigned command_line = line_number + static_cast<unsigned>(std::count(command_start, error_start, '\n'));
      addError(command_line, Tcl_GetStringResult(_interp));
      Tcl_ResetResult(_interp);
      Tcl_FreeParse(&parse);
      return TCL_ERROR;
    }

    const char* command_end = parse.commandStart + parse.commandSize;
    std::size_t consumed = static_cast<std::size_t>(command_end - command_start);
    if (consumed == 0) {
      consumed = script.size() - offset;
    }

    const unsigned command_line = line_number + static_cast<unsigned>(std::count(command_start, parse.commandStart, '\n'));

    // Preserve the clock-subset reader used by iCTS. Non-clock commands may
    // initialize Tcl variables, but failures outside its scope are non-fatal.
    if (_ignore_unknown_commands && parse.numWords > 0 && parse.tokenPtr != nullptr) {
      const std::string command_name(parse.tokenPtr[0].start, static_cast<std::size_t>(parse.tokenPtr[0].size));
      const bool registered = Tcl_FindCommand(_interp, command_name.c_str(), nullptr, 0) != nullptr;
      const bool clock_command = command_name == "create_clock" || command_name == "create_generated_clock" || command_name == "set_propagated_clock"
                                 || command_name == "set_clock_transition" || command_name == "set_case_analysis";
      if (!registered || !clock_command) {
        if (registered && Tcl_EvalEx(_interp, parse.commandStart, parse.commandSize, TCL_EVAL_GLOBAL) != TCL_OK)
          Tcl_ResetResult(_interp);
        if (std::ranges::find(_ignored_commands, command_name) == _ignored_commands.end())
          _ignored_commands.push_back(command_name);
        line_number += static_cast<unsigned>(std::count(command_start, command_start + consumed, '\n'));
        offset += consumed;
        Tcl_FreeParse(&parse);
        continue;
      }
    }

    if (parse.numWords > 0) {
      Tcl_SetErrorLine(_interp, static_cast<int>(command_line));
      const int command_result = Tcl_EvalEx(_interp, parse.commandStart, parse.commandSize, TCL_EVAL_GLOBAL);
      if (command_result != TCL_OK) {
        addError(command_line, Tcl_GetStringResult(_interp));
        Tcl_ResetResult(_interp);
        Tcl_FreeParse(&parse);
        return TCL_ERROR;
      }
    }

    line_number += static_cast<unsigned>(std::count(command_start, command_start + consumed, '\n'));
    offset += consumed;
    Tcl_FreeParse(&parse);
  }

  return result;
}

void SdcCommand::addError(unsigned line_number, std::string message)
{
  _errors.emplace_back(SdcError{line_number, std::move(message)});
}

}  // namespace ista
