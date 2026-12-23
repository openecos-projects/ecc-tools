// SPDX-License-Identifier: MulanPSL-2.0
#include "tcl_register_iemir.h"

#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "EMIRConfig.hpp"
#include "EMIRSession.hpp"
#include "ScriptEngine.hh"

namespace tcl {
namespace {

using ecc::ScriptEngine;
using ecc::TclCmd;
using ecc::TclCmds;
using ecc::TclStringListOption;
using ecc::TclStringOption;

std::unique_ptr<iemir::Session> g_tcl_session;

int parseStrictInt(const std::string& text, const char* option_name)
{
  int value = 0;
  const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
  if (ec != std::errc{} || end != text.data() + text.size()) {
    throw std::invalid_argument(std::string(option_name) + " must be an integer: " + text);
  }
  return value;
}

double parseStrictDouble(const std::string& text, const char* option_name)
{
  errno = 0;
  char* end = nullptr;
  const double value = std::strtod(text.c_str(), &end);
  if (end == text.c_str() || end == nullptr || *end != '\0' || errno == ERANGE || !std::isfinite(value)) {
    throw std::invalid_argument(std::string(option_name) + " must be a finite number: " + text);
  }
  return value;
}

bool parseStrictBool01(const std::string& text, const char* option_name)
{
  if (text == "0") {
    return false;
  }
  if (text == "1") {
    return true;
  }
  throw std::invalid_argument(std::string(option_name) + " must be 0 or 1");
}

void setTclError(const std::string& message)
{
  Tcl_SetObjResult(ScriptEngine::getOrCreateInstance()->get_interp(), Tcl_NewStringObj(message.c_str(), -1));
}

class TclInitEMIR : public TclCmd
{
 public:
  explicit TclInitEMIR(const char* cmd_name) : TclCmd(cmd_name)
  {
    addOption(new TclStringOption("-temp_directory_path", 0, nullptr));
    addOption(new TclStringOption("-power", 0, nullptr));
    addOption(new TclStringListOption("-ploc_files", 0, {}));
    addOption(new TclStringListOption("-gds_files", 0, {}));
    addOption(new TclStringOption("-gds_layer_map", 0, nullptr));
    addOption(new TclStringListOption("-supply_ground_nets", 0, {}));
    addOption(new TclStringOption("-technology_file_path", 0, nullptr));
    addOption(new TclStringOption("-temperature_c", 0, nullptr));
    addOption(new TclStringOption("-em_violation_threshold_percent", 0, nullptr));
    addOption(new TclStringOption("-thread_number", 0, nullptr));
    addOption(new TclStringOption("-allow_unmapped_pg_pins", 0, nullptr));
    addOption(new TclStringOption("-ir_solver", 0, nullptr));
    addOption(new TclStringOption("-ir_solver_tolerance", 0, nullptr));
    addOption(new TclStringOption("-ir_solver_max_iterations", 0, nullptr));
  }

  unsigned check() override { return 1; }

  unsigned exec() override
  {
    if (!check()) {
      return 0;
    }
    try {
      iemir::Config config;

      if (auto* opt = getOptionOrArg("-temp_directory_path"); opt && opt->is_set_val()) {
        config.output_directory = opt->getStringVal();
      }
      if (auto* opt = getOptionOrArg("-power"); opt && opt->is_set_val()) {
        config.power = opt->getStringVal();
      }
      if (auto* opt = getOptionOrArg("-technology_file_path"); opt && opt->is_set_val()) {
        config.technology_file = opt->getStringVal();
      }
      if (auto* opt = getOptionOrArg("-ploc_files"); opt && opt->is_set_val()) {
        for (const auto& entry : opt->getStringList()) {
          config.ploc_files.emplace_back(entry);
        }
      }
      if (auto* opt = getOptionOrArg("-gds_files"); opt && opt->is_set_val()) {
        for (const auto& entry : opt->getStringList()) {
          config.gds_files.emplace_back(entry);
        }
      }
      if (auto* opt = getOptionOrArg("-gds_layer_map"); opt && opt->is_set_val()) {
        config.gds_layer_map = opt->getStringVal();
      }
      if (auto* opt = getOptionOrArg("-supply_ground_nets"); opt && opt->is_set_val()) {
        for (const auto& entry : opt->getStringList()) {
          const auto eq = entry.find('=');
          if (eq == std::string::npos || eq == 0 || eq + 1 >= entry.size() || entry.find('=', eq + 1) != std::string::npos) {
            throw std::invalid_argument("supply_ground_nets entries must use POWER_NET=GROUND_NET format: " + entry);
          }
          const std::string power_net = entry.substr(0, eq);
          const std::string ground_net = entry.substr(eq + 1);
          auto [it, inserted] = config.supply_ground_nets.emplace(power_net, ground_net);
          if (!inserted && it->second != ground_net) {
            throw std::invalid_argument("Conflicting supply_ground_nets mapping for POWER net '" + power_net + "'");
          }
        }
      }
      if (auto* opt = getOptionOrArg("-temperature_c"); opt && opt->is_set_val()) {
        config.temperature_c = parseStrictDouble(opt->getStringVal(), "temperature_c");
      }
      if (auto* opt = getOptionOrArg("-em_violation_threshold_percent"); opt && opt->is_set_val()) {
        config.em_violation_threshold_percent = parseStrictDouble(opt->getStringVal(), "em_violation_threshold_percent");
      }
      if (auto* opt = getOptionOrArg("-thread_number"); opt && opt->is_set_val()) {
        config.thread_number = parseStrictInt(opt->getStringVal(), "thread_number");
      }
      if (auto* opt = getOptionOrArg("-allow_unmapped_pg_pins"); opt && opt->is_set_val()) {
        config.allow_unmapped_pg_pins = parseStrictBool01(opt->getStringVal(), "allow_unmapped_pg_pins");
      }
      if (auto* opt = getOptionOrArg("-ir_solver"); opt && opt->is_set_val()) {
        config.solver.method = iemir::parseSolverMethod(opt->getStringVal());
      }
      if (auto* opt = getOptionOrArg("-ir_solver_tolerance"); opt && opt->is_set_val()) {
        config.solver.relative_tolerance = parseStrictDouble(opt->getStringVal(), "ir_solver_tolerance");
      }
      if (auto* opt = getOptionOrArg("-ir_solver_max_iterations"); opt && opt->is_set_val()) {
        config.solver.max_iterations = parseStrictInt(opt->getStringVal(), "ir_solver_max_iterations");
      }

      auto next = std::make_unique<iemir::Session>(std::move(config));
      g_tcl_session = std::move(next);
      return 1;
    } catch (const std::exception& error) {
      setTclError(error.what());
      return 0;
    }
  }
};

class TclRunEMIR : public TclCmd
{
 public:
  explicit TclRunEMIR(const char* cmd_name) : TclCmd(cmd_name) {}
  unsigned check() override { return 1; }
  unsigned exec() override
  {
    if (!check()) {
      return 0;
    }
    try {
      if (!g_tcl_session) {
        throw std::logic_error("EMIR is not initialized; call init_emir first");
      }
      g_tcl_session->run();
      return 1;
    } catch (const std::exception& error) {
      setTclError(error.what());
      return 0;
    }
  }
};

class TclDestroyEMIR : public TclCmd
{
 public:
  explicit TclDestroyEMIR(const char* cmd_name) : TclCmd(cmd_name) {}
  unsigned check() override { return 1; }
  unsigned exec() override
  {
    if (!check()) {
      return 0;
    }
    g_tcl_session.reset();
    return 1;
  }
};

}  // namespace

int registerCmdEMIR()
{
  registerTclCmd(TclInitEMIR, "init_emir");
  registerTclCmd(TclRunEMIR, "run_emir");
  registerTclCmd(TclDestroyEMIR, "destroy_emir");
  return EXIT_SUCCESS;
}

}  // namespace tcl
