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

#include <exception>
#include <initializer_list>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "ScriptEngine.hh"
#include "SdcError.hpp"
#include "SdcTrace.hpp"
#include "query/SdcObject.hpp"

namespace ista {
class Database;
}

namespace ista::sdc {

struct ObjectQueryOptions;

class SdcTclCmd : public ecc::TclCmd
{
 public:
  SdcTclCmd(const char* cmd_name, ClientData client_data);
  ~SdcTclCmd() override = default;

  void addOption(ecc::TclOption* option);
  int execute(Tcl_Interp* interp, int objc, Tcl_Obj* const objv[]);
  Tcl_Interp* interpreter() const { return _interp; }
  Tcl_Obj* getOptionObject(const std::string& name) const
  {
    const auto found = _option_object_map.find(name);
    return found == _option_object_map.end() ? nullptr : found->second;
  }
  std::vector<Tcl_Obj*> getOptionObjects(const std::string& name);

 protected:
  // Preserve the Tcl success result while reporting that no target was applied.
  unsigned ignoreCommand(SdcIgnoreReason reason)
  {
    _ignored = reason;
    return 1;
  }
  virtual bool acceptsPortView() { return false; }
  bool hasOnlyObjects(const std::string& argument, std::initializer_list<SdcObjectType> types);
  bool hasOnlyPortObjects(const std::string& argument) { return hasOnlyObjects(argument, {SdcObjectType::kPort}); }
  double timeValue(const std::string& option);
  double capValue(const std::string& option);
  std::vector<double> timeValues(const std::string& option);
  std::string setOptionValue(ecc::TclOption* option, const char* value, bool capture);
  void setTclError(std::string error_message) { _error_message = std::move(error_message); }
  void warn(const std::string& message) const;
  void recordAppliedTo(std::vector<SdcAppliedObject> objects, std::string scope = "OBJECTS", std::vector<std::string> wildcards = {});
  void addAppliedTo(std::string type, std::string name, std::string role = "target", std::string scope = "OBJECTS");
  void markAppliedTo(std::string attribution, std::string scope, std::vector<std::string> wildcards = {});
  std::string appliedPinOrPortType(const Database& database, const std::string& name) const;
  void setResult(std::string result);
  void setResult(std::vector<std::string> result, SdcObjectType type = SdcObjectType::kNone);
  static std::vector<std::string> getObjectCollectionNames(Tcl_Obj* object);
  std::vector<std::string> getOptionObjectNames(const std::string& name);
  const std::vector<std::pair<std::string, Tcl_Obj*>>& getOptionObjectValueList() const { return _option_object_value_list; }
  const std::vector<std::pair<std::string, std::string>>& getOptionValueList() const { return _option_value_list; }

  ClientData getClientData() const { return _client_data; }

 private:
  friend ObjectQueryOptions getObjectQueryOptions(SdcTclCmd& command);
  void resetExecutionState();
  void setInterpreterError(Tcl_Interp* interp) const;
  ecc::TclOption* findOption(const std::string& name) const;

  Tcl_Interp* _interp = nullptr;
  ClientData _client_data = nullptr;
  // The base TclCmd owns these options; arguments are deliberately excluded.
  std::map<std::string, ecc::TclOption*> _named_options;
  SdcIgnoreReason _ignored = SdcIgnoreReason::kNone;
  std::string _error_message;
  std::string _result;
  std::vector<std::string> _list_result;
  SdcObjectType _list_result_type = SdcObjectType::kNone;
  std::map<std::string, Tcl_Obj*> _option_object_map;
  std::vector<std::pair<std::string, Tcl_Obj*>> _option_object_value_list;
  std::vector<std::pair<std::string, std::string>> _option_value_list;
  std::vector<SdcParsedOption> _parsed_options;
  int _invocation_objc = 0;
  Tcl_Obj* const* _invocation_objv = nullptr;
  // Captured once per invocation: evidence hooks are skipped outright when no
  // trace will read them, so tracing off costs nothing.
  bool _capturing = false;
  bool _has_result = false;
  bool _has_list_result = false;
};

template <typename Command>
int executeTclCommand(ClientData client_data, Tcl_Interp* interp, int objc, Tcl_Obj* const objv[])
{
  if (objc == 0) {
    Tcl_SetObjResult(interp, Tcl_NewStringObj("empty Tcl command", -1));
    return TCL_ERROR;
  }

  try {
    Command command(Tcl_GetString(objv[0]), client_data);
    return command.execute(interp, objc, objv);
  } catch (const EmptySelection& error) {
    Tcl_SetObjResult(interp, Tcl_NewStringObj(error.what(), -1));
    Tcl_SetErrorCode(interp, kErrorDomain, EmptySelection::code, Tcl_GetString(objv[0]), nullptr);
    return TCL_ERROR;
  } catch (const InvalidOption& error) {
    Tcl_SetObjResult(interp, Tcl_NewStringObj(error.what(), -1));
    Tcl_SetErrorCode(interp, kErrorDomain, InvalidOption::code, Tcl_GetString(objv[0]), nullptr);
    return TCL_ERROR;
  } catch (const std::exception& error) {
    Tcl_SetObjResult(interp, Tcl_NewStringObj(error.what(), -1));
    return TCL_ERROR;
  }
}

}  // namespace ista::sdc
