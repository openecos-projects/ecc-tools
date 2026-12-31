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
#include "SdcTclCmd.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <functional>
#include <iomanip>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "DataManager.hpp"
#include "Logger.hpp"
#include "SdcCommand.hpp"
#include "SdcTraceContext.hpp"

namespace ista::sdc {
namespace {

// The direct Tcl invocation is already active when this guard is constructed.
// Destruction on every return (including parse failures) captures exactly the
// options that this command accepted, without perturbing interpreter state.
struct ParsedOptionsGuard
{
  Tcl_Interp* interp;
  const char* command;
  int objc;
  Tcl_Obj* const* objv;
  const std::vector<SdcParsedOption>* options;
  bool capture;

  ~ParsedOptionsGuard()
  {
    if (!capture)
      return;
    try {
      ista::SdcTraceContext::recordParsedOptions(interp, command, objc, objv, *options);
    } catch (...) {
    }
  }
};

}  // namespace

SdcTclCmd::SdcTclCmd(const char* cmd_name, ClientData client_data) : ecc::TclCmd(cmd_name), _client_data(client_data)
{
}

void SdcTclCmd::addOption(ecc::TclOption* option)
{
  ecc::TclCmd::addOption(option);
  if (!option->is_arg())
    _named_options.emplace(option->get_option_name(), option);
}

ecc::TclOption* SdcTclCmd::findOption(const std::string& name) const
{
  if (name.empty() || name.front() != '-')
    return nullptr;
  if (const auto exact = _named_options.find(name); exact != _named_options.end())
    return exact->second;

  ecc::TclOption* match = nullptr;
  for (auto it = _named_options.lower_bound(name); it != _named_options.end() && it->first.starts_with(name); ++it) {
    if (match != nullptr)
      throw InvalidOption("ambiguous option '" + name + "': " + match->get_option_name() + " or " + it->first);
    match = it->second;
  }
  return match;
}

int SdcTclCmd::execute(Tcl_Interp* interp, int objc, Tcl_Obj* const objv[])
{
  resetExecutionState();
  _interp = interp;
  // Evidence is only built while a trace will read it, so leaving the trace
  // off costs nothing beyond what the command already does.
  const bool capturing = SdcTraceContext::isCapturing(interp);
  _capturing = capturing;
  _invocation_objc = objc;
  _invocation_objv = objv;
  ParsedOptionsGuard parsed_options_guard{interp, get_cmd_name(), objc, objv, &_parsed_options, capturing};

  bool next_is_option_value = false;
  ecc::TclOption* current_option = nullptr;
  int argument_index = 0;
  for (int index = 1; index < objc; ++index) {
    const char* value = Tcl_GetString(objv[index]);
    if (next_is_option_value) {
      _option_object_map[current_option->get_option_name()] = objv[index];
      _option_object_value_list.emplace_back(current_option->get_option_name(), objv[index]);
      const std::string parsed_value = setOptionValue(current_option, value, capturing);
      if (capturing)
        _parsed_options.push_back({current_option->get_option_name(), parsed_value, false});
      next_is_option_value = false;
      continue;
    }

    ecc::TclOption* option = findOption(value);
    if (option != nullptr) {
      current_option = option;
      if (option->isSwitchOption()) {
        option->setVal(nullptr);
        if (capturing)
          _parsed_options.push_back({option->get_option_name(), "", true});
      } else {
        next_is_option_value = true;
      }
      continue;
    }

    ecc::TclOption* argument = getArg(argument_index++);
    if (argument == nullptr) {
      throw InvalidOption(std::string("unexpected argument '") + value + "'");
    }
    _option_object_map[argument->get_option_name()] = objv[index];
    _option_object_value_list.emplace_back(argument->get_option_name(), objv[index]);
    const std::string parsed_value = setOptionValue(argument, value, capturing);
    if (capturing)
      _parsed_options.push_back({argument->get_option_name(), parsed_value, false});
  }

  if (next_is_option_value) {
    throw InvalidOption(std::string("option '") + current_option->get_option_name() + "' requires a value");
  }
  if (!check()) {
    setTclError(std::string("invalid ") + get_cmd_name() + " command");
    setInterpreterError(interp);
    return TCL_ERROR;
  }
  if (DataManager::isInitialized() && STADM.hasDeferredSdcNetwork() && !acceptsPortView()) {
    STADM.ensureSdcNetwork(get_cmd_name());
  }
  // Mutators return status; queries replace it with their own typed result.
  Tcl_SetObjResult(interp, Tcl_NewIntObj(1));
  if (!exec()) {
    if (_error_message.empty()) {
      setTclError(std::string(get_cmd_name()) + " failed");
    }
    setInterpreterError(interp);
    return TCL_ERROR;
  }
  if (!_error_message.empty()) {
    setInterpreterError(interp);
    return TCL_ERROR;
  }

  if (_ignored != SdcIgnoreReason::kNone)
    SdcCommand::traceIgnored(interp, objv, _ignored);
  if (_has_list_result) {
    Tcl_Obj* list = Tcl_NewListObj(0, nullptr);
    for (const std::string& value : _list_result) {
      Tcl_ListObjAppendElement(interp, list, SdcObject::create(value, _list_result_type));
    }
    Tcl_SetObjResult(interp, list);
  } else if (_has_result) {
    Tcl_SetObjResult(interp, Tcl_NewStringObj(_result.c_str(), static_cast<int>(_result.size())));
  }
  if (capturing)
    SdcTraceContext::recordResult(interp, get_cmd_name(), objc, objv, Tcl_GetObjResult(interp));
  return TCL_OK;
}

bool SdcTclCmd::hasOnlyObjects(const std::string& argument, std::initializer_list<SdcObjectType> types)
{
  for (auto* object : getOptionObjects(argument)) {
    if (std::ranges::find(types, SdcObject::getType(object)) == types.end()) {
      return false;
    }
  }
  return true;
}

double SdcTclCmd::timeValue(const std::string& option)
{
  return getOptionOrArg(option.c_str())->getDoubleVal() * STADM.getDatabase().liberty().timeUnitInNs();
}
double SdcTclCmd::capValue(const std::string& option)
{
  return getOptionOrArg(option.c_str())->getDoubleVal() * STADM.getDatabase().liberty().capUnitInPf();
}
std::vector<double> SdcTclCmd::timeValues(const std::string& option)
{
  auto values = getOptionOrArg(option.c_str())->getDoubleList();
  for (auto& value : values)
    value *= STADM.getDatabase().liberty().timeUnitInNs();
  return values;
}

std::string SdcTclCmd::setOptionValue(ecc::TclOption* option, const char* value, bool capture)
{
  _option_value_list.emplace_back(option->get_option_name(), value);
  if (option->isDoubleOption()) {
    double number = 0.0;
    if (Tcl_GetDouble(nullptr, value, &number) != TCL_OK || !std::isfinite(number)) {
      throw std::invalid_argument(std::string(option->get_option_name()) + " requires a finite number: " + value);
    }
    // The stored value keeps the interpreter's existing formatting so replayed
    // output is unchanged; the trace reports the canonical shortest round-trip
    // form the command actually accepted.
    std::ostringstream number_stream;
    number_stream << std::setprecision(std::numeric_limits<double>::max_digits10) << number;
    option->setVal(number_stream.str().c_str());
    if (!capture)
      return {};
    char buffer[64];
    const auto converted = std::to_chars(buffer, buffer + sizeof(buffer), number);
    if (converted.ec != std::errc{})
      return number_stream.str();
    return std::string(buffer, converted.ptr);
  }
  if (option->isIntOption()) {
    int number = 0;
    if (Tcl_GetInt(nullptr, value, &number) != TCL_OK) {
      throw std::invalid_argument(std::string(option->get_option_name()) + " requires an integer: " + value);
    }
    const std::string canonical = std::to_string(number);
    option->setVal(canonical.c_str());
    if (!capture)
      return {};
    return canonical;
  }
  option->setVal(value);
  if (!capture)
    return {};
  return std::string(value);
}

void SdcTclCmd::recordAppliedTo(std::vector<SdcAppliedObject> objects, std::string scope, std::vector<std::string> wildcards)
{
  if (!_capturing)
    return;
  ista::SdcTraceContext::recordAppliedTo(interpreter(), get_cmd_name(), _invocation_objc, _invocation_objv, objects, scope, wildcards);
}

void SdcTclCmd::addAppliedTo(std::string type, std::string name, std::string role, std::string scope)
{
  if (!_capturing)
    return;
  recordAppliedTo({{std::move(type), std::move(name), std::move(role)}}, std::move(scope));
}

void SdcTclCmd::markAppliedTo(std::string attribution, std::string scope, std::vector<std::string> wildcards)
{
  if (!_capturing)
    return;
  ista::SdcTraceContext::markAppliedTo(interpreter(), get_cmd_name(), _invocation_objc, _invocation_objv, attribution, scope, wildcards);
}

std::string SdcTclCmd::appliedPinOrPortType(const Database& database, const std::string& name) const
{
  const auto pin = database.network().pins().find(name);
  return pin != database.network().pins().end() && pin->second.get_is_port() ? "port" : "pin";
}

void SdcTclCmd::warn(const std::string& message) const
{
  STALOG.warn(Loc::current(), message);
}

void SdcTclCmd::setResult(std::string result)
{
  _result = std::move(result);
  _has_result = true;
  _has_list_result = false;
}

void SdcTclCmd::setResult(std::vector<std::string> result, SdcObjectType type)
{
  _list_result = std::move(result);
  _list_result_type = type;
  _has_list_result = true;
  _has_result = false;
}

std::vector<Tcl_Obj*> SdcTclCmd::getOptionObjects(const std::string& name)
{
  auto option = _option_object_map.find(name);
  if (option == _option_object_map.end()) {
    return {};
  }
  return SdcObject::collection(option->second);
}

std::vector<std::string> SdcTclCmd::getObjectCollectionNames(Tcl_Obj* object)
{
  std::vector<std::string> names;
  for (auto* value : SdcObject::collection(object))
    names.emplace_back(Tcl_GetString(value));
  return names;
}

std::vector<std::string> SdcTclCmd::getOptionObjectNames(const std::string& name)
{
  const auto option = _option_object_map.find(name);
  return option == _option_object_map.end() ? std::vector<std::string>{} : getObjectCollectionNames(option->second);
}

void SdcTclCmd::resetExecutionState()
{
  resetOptionArgValue();
  _ignored = SdcIgnoreReason::kNone;
  _error_message.clear();
  _result.clear();
  _list_result.clear();
  _list_result_type = SdcObjectType::kNone;
  _option_object_map.clear();
  _option_object_value_list.clear();
  _option_value_list.clear();
  _parsed_options.clear();
  _invocation_objc = 0;
  _invocation_objv = nullptr;
  _capturing = false;
  _has_result = false;
  _has_list_result = false;
}

void SdcTclCmd::setInterpreterError(Tcl_Interp* interp) const
{
  Tcl_SetObjResult(interp, Tcl_NewStringObj(_error_message.c_str(), static_cast<int>(_error_message.size())));
}

}  // namespace ista::sdc
