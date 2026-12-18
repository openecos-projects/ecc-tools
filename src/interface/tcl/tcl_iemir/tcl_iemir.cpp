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
    addOption(new TclStringOption("-add_ploc_from_top_def", 0, nullptr));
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

      bool has_ploc_files = false;
      std::vector<std::filesystem::path> ploc_files;
      if (auto* opt = getOptionOrArg("-ploc_files"); opt && opt->is_set_val()) {
        has_ploc_files = true;
        for (const auto& entry : opt->getStringList()) {
          ploc_files.emplace_back(entry);
        }
        if (ploc_files.empty()) {
          throw std::invalid_argument("ploc_files must contain at least one supply input file");
        }
      }

      bool add_ploc_from_top_def = false;
      if (auto* opt = getOptionOrArg("-add_ploc_from_top_def"); opt && opt->is_set_val()) {
        add_ploc_from_top_def = parseStrictBool01(opt->getStringVal(), "add_ploc_from_top_def");
      }

      if (add_ploc_from_top_def && has_ploc_files) {
        throw std::invalid_argument("add_ploc_from_top_def and ploc_files are mutually exclusive");
      }
      if (!add_ploc_from_top_def && !has_ploc_files) {
        throw std::invalid_argument("No supply inputs: provide -ploc_files or explicitly enable -add_ploc_from_top_def 1");
      }
      if (add_ploc_from_top_def) {
        config.sources = iemir::TopDefSources{};
      } else {
        config.sources = iemir::PlocFiles{std::move(ploc_files)};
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
