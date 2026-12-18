// SPDX-License-Identifier: MulanPSL-2.0
#include "py_register_iemir.h"

#include <pybind11/stl.h>
#include <pybind11/stl/filesystem.h>

#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "EMIRConfig.hpp"
#include "EMIRSession.hpp"
#include "py_path_utils.h"

namespace python_interface {
namespace {

std::unique_ptr<iemir::Session> g_session;

bool init_emir(const std::filesystem::path& power, const std::optional<std::filesystem::path>& temp_directory_path,
               int thread_number, const std::optional<std::filesystem::path>& technology_file_path,
               const std::vector<std::filesystem::path>& ploc_files, bool add_ploc_from_top_def,
               const std::map<std::string, std::string>& supply_ground_pins, bool allow_unmapped_pg_pins,
               double temperature_c, double em_violation_threshold_percent, const std::string& ir_solver,
               double ir_solver_tolerance, int ir_solver_max_iterations)
{
  if (add_ploc_from_top_def && !ploc_files.empty()) {
    throw std::invalid_argument("add_ploc_from_top_def and ploc_files are mutually exclusive");
  }
  if (!add_ploc_from_top_def && ploc_files.empty()) {
    throw std::invalid_argument("No supply inputs: provide ploc_files or explicitly enable add_ploc_from_top_def");
  }

  iemir::Config config;
  config.power = power;
  if (temp_directory_path && !temp_directory_path->empty()) {
    config.output_directory = *temp_directory_path;
  }
  if (technology_file_path) {
    config.technology_file = *technology_file_path;
  }
  if (add_ploc_from_top_def) {
    config.sources = iemir::TopDefSources{};
  } else {
    config.sources = iemir::PlocFiles{ploc_files};
  }
  config.supply_ground_pins = supply_ground_pins;
  config.allow_unmapped_pg_pins = allow_unmapped_pg_pins;
  config.temperature_c = temperature_c;
  config.em_violation_threshold_percent = em_violation_threshold_percent;
  config.thread_number = thread_number;
  config.solver.method = iemir::parseSolverMethod(ir_solver);
  config.solver.relative_tolerance = ir_solver_tolerance;
  config.solver.max_iterations = ir_solver_max_iterations;

  auto next = std::make_unique<iemir::Session>(std::move(config));
  g_session = std::move(next);
  return true;
}

bool run_emir()
{
  if (!g_session) {
    throw std::logic_error("EMIR is not initialized; call init_emir first");
  }
  g_session->run();
  return true;
}

bool destroy_emir()
{
  g_session.reset();
  return true;
}

}  // namespace

void register_iemir(pybind11::module& m)
{
  namespace py = pybind11;
  m.def("init_emir", &init_emir, py::arg("power"), py::kw_only(), py::arg("temp_directory_path") = py::none(),
        py::arg("thread_number") = 128, py::arg("technology_file_path") = py::none(),
        py::arg("ploc_files") = std::vector<std::filesystem::path>{}, py::arg("add_ploc_from_top_def") = false,
        py::arg("supply_ground_pins") = std::map<std::string, std::string>{}, py::arg("allow_unmapped_pg_pins") = false,
        py::arg("temperature_c") = 25.0, py::arg("em_violation_threshold_percent") = 100.0,
        py::arg("ir_solver") = std::string("hierarchical"), py::arg("ir_solver_tolerance") = 1.e-10,
        py::arg("ir_solver_max_iterations") = 2000);
  m.def("run_emir", &run_emir);
  m.def("destroy_emir", &destroy_emir);
}

}  // namespace python_interface
