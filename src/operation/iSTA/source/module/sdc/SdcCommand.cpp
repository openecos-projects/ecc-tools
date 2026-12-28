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

// Collapse runs of whitespace (including newlines) into single spaces so a
// trace record's `raw` is a one-line rendering of the command.
std::string collapseWhitespace(const std::string& text)
{
  std::string out;
  bool pending = false;
  for (char c : text) {
    if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
      pending = !out.empty();
    } else {
      if (pending) {
        out.push_back(' ');
        pending = false;
      }
      out.push_back(c);
    }
  }
  return out;
}

struct EnumeratedCommand
{
  unsigned line = 0;
  std::string name;
  std::string raw;
};

// Read-only enumeration of the top-level Tcl commands in `script`. Performs no
// evaluation, so it cannot perturb interpreter state. Returns false when the
// script does not parse; then `error_line`/`error_msg` describe the failure.
bool enumerateTopLevel(Tcl_Interp* interp, const std::string& script, std::vector<EnumeratedCommand>& out, unsigned& error_line, std::string& error_msg)
{
  std::size_t offset = 0;
  unsigned line_number = 1;
  while (offset < script.size()) {
    Tcl_Parse parse{};
    const char* command_start = script.data() + offset;
    const int parse_result = Tcl_ParseCommand(interp, command_start, static_cast<int>(script.size() - offset), 0, &parse);
    if (parse_result != TCL_OK) {
      const char* error_start = parse.commandStart != nullptr ? parse.commandStart : command_start;
      error_line = line_number + static_cast<unsigned>(std::count(command_start, error_start, '\n'));
      error_msg = Tcl_GetStringResult(interp);
      Tcl_ResetResult(interp);
      Tcl_FreeParse(&parse);
      return false;
    }
    const char* command_end = parse.commandStart + parse.commandSize;
    std::size_t consumed = static_cast<std::size_t>(command_end - command_start);
    if (consumed == 0) {
      consumed = script.size() - offset;
    }
    const unsigned command_line = line_number + static_cast<unsigned>(std::count(command_start, parse.commandStart, '\n'));
    if (parse.numWords > 0 && parse.tokenPtr != nullptr) {
      EnumeratedCommand command;
      command.line = command_line;
      command.name.assign(parse.tokenPtr[0].start, static_cast<std::size_t>(parse.tokenPtr[0].size));
      command.raw = collapseWhitespace(std::string(command_start, consumed));
      out.push_back(std::move(command));
    }
    line_number += static_cast<unsigned>(std::count(command_start, command_start + consumed, '\n'));
    offset += consumed;
    Tcl_FreeParse(&parse);
  }
  return true;
}

// Map a Tcl/handler error message onto the Reason axis (plan Appendix C).
// This is intentionally conservative: it recognises the well-established iSTA
// and Tcl message shapes. Anything unrecognised degrades to OPTION_UNSUPPORTED
// (a registered command refused by an option/usage condition), never to a
// silently-successful status.
std::string classifyReason(const std::string& message)
{
  if (message.find("invalid command name") != std::string::npos)
    return trace_reason::kNoHandler;
  // Empty-selector errors: the collection resolved to zero objects. Both the
  // central ObjectQuery checks ("non-empty ... collection") and the per-handler
  // checks ("requires at least one ...") signal an empty match.
  if (message.find("requires at least one") != std::string::npos || message.find("non-empty") != std::string::npos
      || message.find("requires input ports") != std::string::npos || message.find("requires output ports") != std::string::npos)
    return trace_reason::kEmptyMatch;
  // Option / argument problems surfaced by the option parser or handler.
  return trace_reason::kOptionUnsupported;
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
    // Preserve Tcl's file context for [info script], nested source, return,
    // and file/line diagnostics. Evaluating individual strings loses it.
    sdc::SdcObject::recordResolvedCount(-1);
    const int result = Tcl_EvalFile(_interp, file_name.c_str());
    const bool success = (result == TCL_OK);
    int error_line = 0;
    std::string error_msg;
    if (!success) {
      error_line = Tcl_GetErrorLine(_interp);
      error_msg = Tcl_GetStringResult(_interp);  // copy before buildTrace resets the result
      addError(error_line, error_msg);
    }
    // Read the file again (read-only) so the trace can enumerate its commands;
    // Tcl_EvalFile has already executed it independently of this copy.
    std::string script;
    std::ifstream script_file(file_name);
    if (script_file.is_open())
      script.assign(std::istreambuf_iterator<char>(script_file), std::istreambuf_iterator<char>());
    buildTrace(script, success, error_line, error_msg);
    return result;
  }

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
  // evalString always uses Tcl_EvalEx, i.e. normal abort-on-error semantics
  // regardless of the ignore-unknown flag, so the trace mode is pinned normal.
  sdc::SdcObject::recordResolvedCount(-1);
  const int result = Tcl_EvalEx(_interp, command.c_str(), static_cast<int>(command.size()), TCL_EVAL_GLOBAL);
  const bool success = (result == TCL_OK);
  int error_line = 0;
  std::string error_msg;
  if (!success) {
    error_line = Tcl_GetErrorLine(_interp);
    error_msg = Tcl_GetStringResult(_interp);  // copy before buildTrace resets the result
    addError(error_line, error_msg);
  }
  buildTrace(command, success, error_line, error_msg);
  return result;
}

int SdcCommand::evalScript(const std::string& script)
{
  clearErrors();
  _ignored_commands.clear();
  // This per-command scan only runs in the ignore-unknown-commands mode (the
  // normal loader path uses Tcl_EvalFile). The fidelity harness pins normal
  // mode, so records are not reconstructed here; the mode is recorded so a
  // consumer can tell the trace came from the excluded reader.
  _trace = SdcTrace{};
  _trace.mode = trace_mode::kIgnoreUnknown;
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

void SdcCommand::buildTrace(const std::string& script, bool success, int error_line, const std::string& error_msg)
{
  _trace = SdcTrace{};
  _trace.mode = _ignore_unknown_commands ? trace_mode::kIgnoreUnknown : trace_mode::kNormal;

  std::vector<EnumeratedCommand> commands;
  unsigned parse_line = 0;
  std::string parse_msg;
  const bool parsed = enumerateTopLevel(_interp, script, commands, parse_line, parse_msg);

  auto push = [this](const EnumeratedCommand& command, const char* status, const std::string& reason, const std::string& error, long resolved) {
    SdcTraceRecord record;
    record.line = command.line;
    record.command = command.name;
    record.raw = command.raw;
    record.execution_status = status;
    record.reason = reason;
    record.error = error;
    record.resolved_count = resolved;
    _trace.records.push_back(std::move(record));
  };

  if (!parsed) {
    // Parse failure: every command that parsed already ran; the unparseable
    // remainder never executed. Surface a single REJECTED/PARSE_ERROR record.
    _trace.aborted = true;
    for (const EnumeratedCommand& command : commands)
      push(command, trace_status::kApplied, trace_reason::kNone, "", -1);
    SdcTraceRecord record;
    record.line = parse_line;
    record.execution_status = trace_status::kRejected;
    record.reason = trace_reason::kParseError;
    record.error = parse_msg;
    _trace.records.push_back(std::move(record));
    return;
  }

  if (success) {
    for (const EnumeratedCommand& command : commands)
      push(command, trace_status::kApplied, trace_reason::kNone, "", -1);
    return;
  }

  // Eval error: the failing command is the last one starting at or before the
  // reported error line. This stays correct for multi-line commands (their
  // recorded line is the start line) and for several commands sharing a line
  // (only the last one before the error failed).
  _trace.aborted = true;
  const std::string reason = classifyReason(error_msg);
  long failing_index = -1;
  for (long index = 0; index < static_cast<long>(commands.size()); ++index) {
    if (commands[static_cast<std::size_t>(index)].line <= static_cast<unsigned>(error_line))
      failing_index = index;
  }

  for (long index = 0; index < static_cast<long>(commands.size()); ++index) {
    const EnumeratedCommand& command = commands[static_cast<std::size_t>(index)];
    if (failing_index >= 0 && index < failing_index) {
      push(command, trace_status::kApplied, trace_reason::kNone, "", -1);
    } else if (index == failing_index) {
      // Only an empty-selector rejection carries a resolved-count fact; other
      // reasons must not inherit a stale value from a previous command.
      const long resolved = (reason == trace_reason::kEmptyMatch) ? sdc::SdcObject::lastResolvedCount() : -1;
      push(command, trace_status::kRejected, reason, error_msg, resolved);
    } else {
      push(command, trace_status::kNotExecuted, trace_reason::kNone, "", -1);
    }
  }

  // The error precedes every top-level command (or none was parsed): it cannot
  // be attributed to one, so surface it as its own rejected record.
  if (failing_index < 0) {
    SdcTraceRecord record;
    record.line = static_cast<unsigned>(error_line);
    record.execution_status = trace_status::kRejected;
    record.reason = reason;
    record.error = error_msg;
    _trace.records.push_back(std::move(record));
  }
}

void SdcCommand::addError(unsigned line_number, std::string message)
{
  _errors.emplace_back(SdcError{line_number, std::move(message)});
}

}  // namespace ista
