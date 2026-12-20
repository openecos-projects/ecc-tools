// SPDX-License-Identifier: MulanPSL-2.0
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
#include "py_native_operation.h"
#include "py_register_iemir.h"

namespace python_interface {
namespace {

std::unique_ptr<iemir::Session> g_session;

bool init_emir(const std::filesystem::path& power, const std::optional<std::filesystem::path>& temp_directory_path,
               int thread_number, const std::optional<std::filesystem::path>& technology_file_path,
               const std::vector<std::filesystem::path>& ploc_files,
               const std::vector<std::filesystem::path>& gds_files,
               const std::optional<std::filesystem::path>& gds_layer_map,
               const std::map<std::string, std::string>& supply_ground_nets, bool allow_unmapped_pg_pins,
               double temperature_c, double em_violation_threshold_percent, const std::string& ir_solver,
               double ir_solver_tolerance, int ir_solver_max_iterations)
{
  iemir::Config config;
  config.power = power;
  if (temp_directory_path && !temp_directory_path->empty()) {
    config.output_directory = *temp_directory_path;
  }
  if (technology_file_path) {
    config.technology_file = *technology_file_path;
  }
  config.ploc_files = ploc_files;
  config.gds_files = gds_files;
  if (gds_layer_map) {
    config.gds_layer_map = *gds_layer_map;
  }
  config.supply_ground_nets = supply_ground_nets;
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
  const iemir::Config defaults;
  NativeBindings native(m);
  native.def("init_emir", &init_emir, py::arg("power"), py::kw_only(), py::arg("temp_directory_path") = py::none(),
             py::arg("thread_number") = defaults.thread_number, py::arg("technology_file_path") = py::none(),
             py::arg("ploc_files") = defaults.ploc_files, py::arg("gds_files") = defaults.gds_files,
             py::arg("gds_layer_map") = py::none(), py::arg("supply_ground_nets") = defaults.supply_ground_nets,
             py::arg("allow_unmapped_pg_pins") = defaults.allow_unmapped_pg_pins,
             py::arg("temperature_c") = defaults.temperature_c,
             py::arg("em_violation_threshold_percent") = defaults.em_violation_threshold_percent,
             py::arg("ir_solver") = std::string(iemir::solverMethodName(defaults.solver.method)),
             py::arg("ir_solver_tolerance") = defaults.solver.relative_tolerance,
             py::arg("ir_solver_max_iterations") = defaults.solver.max_iterations);
  native.def("run_emir", &run_emir);
  native.def("destroy_emir", &destroy_emir);
}

}  // namespace python_interface
