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
#pragma once

#include <initializer_list>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "SdcTrace.hpp"

#if __has_include(<tcl8.6/tcl.h>)
#include <tcl8.6/tcl.h>
#else
#include <tcl.h>
#endif

namespace ista {

struct SdcError
{
  unsigned line_number = 0;
  std::string message;
};

class SdcCommand
{
 public:
  struct Command
  {
    const char* name;
    Tcl_ObjCmdProc* proc;
    ClientData client_data = nullptr;
    Tcl_CmdDeleteProc* delete_proc = nullptr;
  };

  static void initInst();
  static void initInst(std::initializer_list<Command> commands);
  static SdcCommand& getInst();
  static void destroyInst();
  static bool isInitialized();
  // Opt in on the calling thread before loading constraints.
  static void setTraceEnabled(bool enabled);
  static bool isTraceEnabled();

  SdcCommand();
  SdcCommand(std::initializer_list<Command> commands);
  ~SdcCommand();

  Tcl_Interp* getInterp() const { return _interp; }

  Tcl_Command createCmd(const char* cmd_name, Tcl_ObjCmdProc* proc, ClientData client_data = nullptr, Tcl_CmdDeleteProc* delete_proc = nullptr);
  void registerCommands(std::initializer_list<Command> commands);
  void markSelectorCommand(const char* name);
  bool isSelectorCommand(std::string_view name) const;
  bool isSelectorInvocation(std::string_view name, Tcl_Command token) const;
  void markConstraintCommand(const char* name);
  bool isConstraintCommand(std::string_view name) const;

  int evalScriptFile(const std::string& file_name);
  int evalString(const std::string& command);

  void setIgnoreUnknownCommands(bool ignore);
  const std::vector<std::string>& getIgnoredCommands() const { return _ignored_commands; }

  const std::vector<SdcError>& getErrors() const { return _errors; }
  void clearErrors() { _errors.clear(); }

  static void traceIgnored(Tcl_Interp* interp, Tcl_Obj* const objv[], SdcIgnoreReason reason);

  // Top-level commands from the most recent normal evaluation.
  const SdcTrace& getTrace() const { return _trace; }
  void clearTrace() { _trace = SdcTrace{}; }

 private:
  SdcCommand(const SdcCommand&) = delete;
  SdcCommand& operator=(const SdcCommand&) = delete;

  int evalScript(const std::string& script);
  void addError(unsigned line_number, std::string message);

  int evaluate(const std::string& input, bool is_file);

  Tcl_Interp* _interp = nullptr;
  std::vector<SdcError> _errors;
  bool _ignore_unknown_commands = false;
  std::vector<std::string> _ignored_commands;
  std::unordered_map<std::string, Tcl_Command> _selector_tokens;
  std::unordered_set<std::string> _constraint_commands;
  SdcTrace _trace;
};

namespace sdc {

/**
 * Register the iSTA Tcl command set used by SDC scripts.
 *
 * Tcl language commands such as set, if, foreach and source are installed by
 * Tcl_Init(). This function only registers commands implemented by iSTA,
 * including collection helpers, object queries, and timing constraints.
 */
void registerSdcCommands(SdcCommand& interpreter);

}  // namespace sdc

}  // namespace ista
