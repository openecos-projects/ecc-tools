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
#include <cctype>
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

// A top-level Tcl command found by the read-only parse, with the coordinates
// needed to identify it even when several share a line.
struct EnumeratedCommand
{
  unsigned ordinal = 0;        // 1-based within its own source file
  unsigned source_offset = 0;  // 0-based byte offset in its source file
  std::string source_file;
  unsigned line = 0;
  unsigned end_line = 0;
  std::string name;
  std::string raw;
  // True when the command's own text could stop its file early - a bare `return`
  // or `exit`, or a `source` whose target is not a literal path. Nothing after
  // such a command is reachable unless the error position proves otherwise.
  bool may_stop = false;
};

// True when `word` occurs in `text` as a whole word, so `return` does not match
// `returning` or `$returning`.
bool containsWord(const std::string& text, const std::string& word)
{
  for (std::size_t at = text.find(word); at != std::string::npos; at = text.find(word, at + 1)) {
    const bool left_ok = at == 0 || !(std::isalnum(static_cast<unsigned char>(text[at - 1])) || text[at - 1] == '_');
    const std::size_t stop = at + word.size();
    const bool right_ok = stop >= text.size() || !(std::isalnum(static_cast<unsigned char>(text[stop])) || text[stop] == '_');
    if (left_ok && right_ok)
      return true;
  }
  return false;
}

// The literal path of a `source` command, or empty when it is not a plain word.
// A path built from variables or command substitution is not resolved here; the
// caller treats that as an unprovable continuation rather than guessing.
std::string literalSourcePath(const std::string& raw)
{
  if (raw.compare(0, 6, "source") != 0)
    return {};
  std::size_t at = 6;
  while (at < raw.size() && (raw[at] == ' ' || raw[at] == '\t'))
    ++at;
  const std::size_t stop = raw.find_first_of(" \t", at);
  const std::string word = raw.substr(at, stop == std::string::npos ? std::string::npos : stop - at);
  if (word.empty() || word.find_first_of("$[]{}\"") != std::string::npos)
    return {};
  return word;
}

// Read-only enumeration of the top-level Tcl commands in a script. Performs no
// evaluation, so it cannot perturb interpreter state. A literal `source` is
// followed into its file so nested commands keep their own coordinates. Returns
// false when the script does not parse; then `error_line`/`error_msg` describe
// the failure.
bool enumerateFile(Tcl_Interp* interp, const std::string& script, const std::string& source_file, std::vector<EnumeratedCommand>& out, unsigned& error_line,
                   std::string& error_msg)
{
  const std::size_t source_dir_end = source_file.find_last_of('/');
  const std::string source_dir = source_dir_end == std::string::npos ? std::string{} : source_file.substr(0, source_dir_end + 1);

  std::size_t offset = 0;
  unsigned line_number = 1;
  unsigned ordinal = 0;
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
    // The span ends at the command's last real character: Tcl's commandSize
    // swallows the terminating newline, which would otherwise let a one-line
    // command claim the next line as its own and hide which command an error at
    // that line belongs to.
    const char* text_end = command_start + consumed;
    while (text_end > command_start && (text_end[-1] == '\n' || text_end[-1] == '\r' || text_end[-1] == ' ' || text_end[-1] == '\t'))
      --text_end;
    const unsigned command_end_line = command_line + static_cast<unsigned>(std::count(command_start, text_end, '\n'));

    if (parse.numWords > 0 && parse.tokenPtr != nullptr) {
      EnumeratedCommand command;
      command.ordinal = ++ordinal;
      command.source_offset = static_cast<unsigned>(offset);
      command.source_file = source_file;
      command.line = command_line;
      command.end_line = command_end_line;
      command.name.assign(parse.tokenPtr[0].start, static_cast<std::size_t>(parse.tokenPtr[0].size));
      command.raw = collapseWhitespace(std::string(command_start, consumed));
      command.may_stop = containsWord(command.raw, "return") || containsWord(command.raw, "exit");

      const std::string nested = literalSourcePath(command.raw);
      const std::string command_name = command.name;
      if (command_name == "source" && nested.empty())
        command.may_stop = true;  // a `source` whose target we cannot resolve
      out.push_back(std::move(command));

      // A literal `source` is followed so the nested file keeps its own line
      // numbers. Its commands land after the `source` in the flat list, which is
      // where Tcl runs them.
      if (command_name == "source" && !nested.empty()) {
        const std::string nested_path = nested.front() == '/' ? nested : source_dir + nested;
        std::ifstream nested_file(nested_path);
        if (!nested_file.is_open())
          nested_file.open(nested);
        if (nested_file.is_open()) {
          const std::string nested_script((std::istreambuf_iterator<char>(nested_file)), std::istreambuf_iterator<char>());
          if (!enumerateFile(interp, nested_script, nested.front() == '/' ? nested : nested_path, out, error_line, error_msg)) {
            Tcl_FreeParse(&parse);
            return false;
          }
        } else {
          out.back().may_stop = true;  // target unreadable: nothing after is provable
        }
      }
    }
    line_number += static_cast<unsigned>(std::count(command_start, command_start + consumed, '\n'));
    offset += consumed;
    Tcl_FreeParse(&parse);
  }
  return true;
}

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

namespace {
// Observability only: with the trace off the loader behaves exactly as it
// did before the trace existed, which is what the compatibility check proves.
bool g_trace_enabled = true;
}  // namespace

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

// Rebuilding the trace after evaluation reads the source with Tcl_ParseCommand,
// which is an interpreter call: it can set and reset the interpreter result.
// Nothing about the evaluation may leak out of that, so the result and error
// line are restored on the way out. Without this a caller that reads the result
// after loading would see the parse's leftovers instead of the command's.
struct InterpResultGuard
{
  Tcl_Interp* interp;
  Tcl_Obj* result;
  int error_line;

  explicit InterpResultGuard(Tcl_Interp* target) : interp(target)
  {
    result = Tcl_GetObjResult(interp);
    Tcl_IncrRefCount(result);
    error_line = Tcl_GetErrorLine(interp);
  }
  ~InterpResultGuard()
  {
    Tcl_SetObjResult(interp, result);
    Tcl_SetErrorLine(interp, error_line);
    Tcl_DecrRefCount(result);
  }
  InterpResultGuard(const InterpResultGuard&) = delete;
  InterpResultGuard& operator=(const InterpResultGuard&) = delete;
};

void SdcCommand::buildTrace(const std::string& script, bool success, int error_line, const std::string& error_msg)
{
  const InterpResultGuard preserve_result(_interp);
  if (!g_trace_enabled) {
    _trace = SdcTrace{};
    _trace.mode = _ignore_unknown_commands ? trace_mode::kIgnoreUnknown : trace_mode::kNormal;
    return;
  }
  _trace = SdcTrace{};
  _trace.mode = _ignore_unknown_commands ? trace_mode::kIgnoreUnknown : trace_mode::kNormal;

  std::vector<EnumeratedCommand> commands;
  unsigned parse_line = 0;
  std::string parse_msg;
  const bool parsed = enumerateFile(_interp, script, "<sdc>", commands, parse_line, parse_msg);

  auto push = [this](const EnumeratedCommand& command, const char* status, const std::string& reason, const std::string& uncertainty, const std::string& error,
                     long resolved) {
    SdcTraceRecord record;
    record.ordinal = command.ordinal;
    record.source_offset = command.source_offset;
    record.source_file = command.source_file;
    record.line = command.line;
    record.command = command.name;
    record.raw = command.raw;
    record.execution_status = status;
    record.reason = reason;
    record.uncertainty = uncertainty;
    record.error = error;
    record.resolved_count = resolved;
    _trace.records.push_back(std::move(record));
  };

  if (!parsed) {
    // The script does not parse. Commands ahead of the break did run; nothing
    // can be shown about the remainder.
    _trace.aborted = true;
    for (const EnumeratedCommand& command : commands) {
      if (command.line < parse_line)
        push(command, trace_status::kApplied, trace_reason::kNone, trace_uncertainty::kNone, "", -1);
      else
        push(command, trace_status::kUnknown, trace_reason::kNone, trace_uncertainty::kParseError, "", -1);
    }
    SdcTraceRecord record;
    record.source_file = "<sdc>";
    record.line = parse_line;
    record.execution_status = trace_status::kRejected;
    record.reason = trace_reason::kParseError;
    record.error = parse_msg;
    _trace.records.push_back(std::move(record));
    return;
  }

  // The failing command is the one whose line span covers the reported error
  // line. Several commands can share a line (`a; b`), so this can match more
  // than one, and then none of them is identifiable.
  std::vector<std::size_t> covering;
  for (std::size_t index = 0; index < commands.size(); ++index) {
    const EnumeratedCommand& command = commands[index];
    if (command.line <= static_cast<unsigned>(error_line) && static_cast<unsigned>(error_line) <= command.end_line)
      covering.push_back(index);
  }

  if (success) {
    // The script completed. A command is only known to have run if nothing
    // before it could have stopped the file early: `return` at top level ends
    // the file while leaving Tcl_EvalFile reporting success.
    std::size_t unprovable_from = commands.size();
    for (std::size_t index = 0; index < commands.size(); ++index) {
      const EnumeratedCommand& command = commands[index];
      if (index >= unprovable_from) {
        push(command, trace_status::kUnknown, trace_reason::kNone, trace_uncertainty::kPossibleEarlyStop, "", -1);
        continue;
      }
      push(command, trace_status::kApplied, trace_reason::kNone, trace_uncertainty::kNone, "", -1);
      if (command.may_stop)
        unprovable_from = index + 1;
    }
    return;
  }

  _trace.aborted = true;
  const std::string reason = classifyReason(error_msg);
  const std::size_t first_covering = covering.empty() ? commands.size() : covering.front();
  const std::size_t last_covering = covering.empty() ? commands.size() : covering.back();

  for (std::size_t index = 0; index < commands.size(); ++index) {
    const EnumeratedCommand& command = commands[index];
    if (index < first_covering) {
      // Execution demonstrably reached the error line, so everything ahead of
      // the failing command ran - and none of them stopped the file.
      push(command, trace_status::kApplied, trace_reason::kNone, trace_uncertainty::kNone, "", -1);
    } else if (covering.size() == 1 && index == first_covering) {
      // Only an empty-selector rejection carries a resolved-count fact; other
      // reasons must not inherit a stale value from a previous command.
      const long resolved = (reason == trace_reason::kEmptyMatch) ? sdc::SdcObject::lastResolvedCount() : -1;
      push(command, trace_status::kRejected, reason, trace_uncertainty::kNone, error_msg, resolved);
    } else if (index <= last_covering) {
      // Sits with the failing command under the same reported line. Tcl reports
      // a line, not a command, so which of them failed cannot be shown. The
      // candidates may also come from different `source`d files, where the line
      // numbers mean different things; say which ambiguity applies.
      bool spans_files = false;
      for (std::size_t candidate : covering)
        spans_files = spans_files || commands[candidate].source_file != command.source_file;
      const char* why = spans_files ? trace_uncertainty::kNestedSource : trace_uncertainty::kSameLineAmbiguity;
      push(command, trace_status::kUnknown, trace_reason::kNone, why, "", -1);
    } else {
      push(command, trace_status::kNotExecuted, trace_reason::kNone, trace_uncertainty::kNone, "", -1);
    }
  }

  // The error covers no enumerated command; a nested file is the usual cause.
  // Surface it as its own record rather than blaming a command at random.
  if (covering.empty()) {
    SdcTraceRecord record;
    record.source_file = "<sdc>";
    record.line = static_cast<unsigned>(error_line);
    record.execution_status = trace_status::kRejected;
    record.reason = reason;
    record.uncertainty = trace_uncertainty::kNestedSource;
    record.error = error_msg;
    _trace.records.push_back(std::move(record));
  }
}

void SdcCommand::addError(unsigned line_number, std::string message)
{
  _errors.emplace_back(SdcError{line_number, std::move(message)});
}

}  // namespace ista
