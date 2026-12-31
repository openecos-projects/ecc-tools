// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <cstddef>
#include <memory>
#include <string>
#include <vector>

#include "SdcTrace.hpp"

#if __has_include(<tcl8.6/tcl.h>)
#include <tcl8.6/tcl.h>
#else
#include <tcl.h>
#endif

namespace ista {

class SdcCommand;

class SdcTraceContext
{
 public:
  SdcTraceContext(Tcl_Interp* interp, const SdcCommand& commands);
  ~SdcTraceContext();
  SdcTraceContext(const SdcTraceContext&) = delete;
  SdcTraceContext& operator=(const SdcTraceContext&) = delete;

  static void recordResult(Tcl_Interp* interp, const char* command, int objc, Tcl_Obj* const objv[], Tcl_Obj* result);
  static void recordParsedOptions(Tcl_Interp* interp, const char* command, int objc, Tcl_Obj* const objv[], const std::vector<SdcParsedOption>& options);
  static void recordAppliedTo(Tcl_Interp* interp, const char* command, int objc, Tcl_Obj* const objv[], const std::vector<SdcAppliedObject>& objects,
                              const std::string& scope, const std::vector<std::string>& wildcards);
  static void markAppliedTo(Tcl_Interp* interp, const char* command, int objc, Tcl_Obj* const objv[], const std::string& attribution, const std::string& scope,
                            const std::vector<std::string>& wildcards);
  // True while a trace is capturing this interpreter, so callers can skip
  // building evidence that nothing will read.
  static bool isCapturing(Tcl_Interp* interp);

  void prepareRecord(SdcTraceRecord& record, const std::string& source) const;
  void observeEnter(const char* command, Tcl_Command token, int objc, Tcl_Obj* const objv[]);
  void beginDirectCommand(SdcTrace& trace, std::size_t record_index, const std::string& source, Tcl_Command token, int objc, Tcl_Obj* const objv[]);
  void endDirectCommand(SdcTrace& trace, std::size_t record_index, int code);
  void clearCompletedInvocations();
  void clearFailedInvocations();

 private:
  struct Invocation;
  struct ActiveCommand;

  static SdcTraceContext* current(Tcl_Interp* interp);
  static int leaveInvocation(ClientData data[], Tcl_Interp* interp, int code);
  void recordInvocationResult(const char* command, int objc, Tcl_Obj* const objv[], Tcl_Obj* result);
  void recordOptions(const char* command, int objc, Tcl_Obj* const objv[], const std::vector<SdcParsedOption>& options);
  void recordAppliedObjects(const char* command, int objc, Tcl_Obj* const objv[], const std::vector<SdcAppliedObject>& objects, const std::string& scope,
                            const std::vector<std::string>& wildcards);
  void markAppliedObjects(const char* command, int objc, Tcl_Obj* const objv[], const std::string& attribution, const std::string& scope,
                          const std::vector<std::string>& wildcards);
  void attributeSelectors(SdcTraceRecord& record, const std::string& source, int objc, Tcl_Obj* const objv[]) const;
  void bindDirectSelector(SdcTraceRecord& record, const std::string& source, int code) const;

  Tcl_Interp* _interp;
  const SdcCommand& _commands;
  SdcTraceContext* _previous = nullptr;
  std::vector<std::unique_ptr<Invocation>> _invocations;
  std::vector<std::unique_ptr<ActiveCommand>> _active_commands;
};

}  // namespace ista
