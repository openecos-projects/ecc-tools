// SPDX-License-Identifier: MulanPSL-2.0
#include "Reports.hpp"

#include <fstream>
#include <iomanip>
#include <stdexcept>
#include <string>

namespace iemir {
namespace {

std::string csvField(const std::string& value)
{
  if (value.find_first_of(",\"\r\n") == std::string::npos) {
    return value;
  }
  std::string escaped = "\"";
  for (char ch : value) {
    if (ch == '"') {
      escaped += '"';
    }
    escaped += ch;
  }
  escaped += '"';
  return escaped;
}

}  // namespace

void writeSourceConnectionsDiagnostic(const std::filesystem::path& path, const std::vector<SourceContactRecord>& contacts)
{
  std::ofstream out(path);
  if (!out) {
    throw std::runtime_error("Cannot create supply connection diagnostics: " + path.string());
  }
  out.exceptions(std::ios::failbit | std::ios::badbit);
  out << "source_name,net,layer,requested_x_dbu,requested_y_dbu,node_id,node_x_dbu,node_y_dbu,displacement_dbu,"
         "contact_kind,element_index\n"
      << std::setprecision(17);
  for (const auto& c : contacts) {
    out << csvField(c.source_name) << ',' << csvField(c.net_name) << ',' << csvField(c.layer_name) << ',' << c.requested.x
        << ',' << c.requested.y << ',' << c.node_id << ',' << c.snapped.x << ',' << c.snapped.y << ','
        << c.displacement_dbu << ',' << c.contact_kind << ',' << c.element_index << '\n';
  }
  out.close();
}

void writeSolverDiagnostics(const std::filesystem::path& path, const std::vector<NetSolverDiagnostic>& diagnostics)
{
  std::ofstream out(path);
  if (!out) {
    throw std::runtime_error("Cannot create IR solver diagnostics: " + path.string());
  }
  out.exceptions(std::ios::failbit | std::ios::badbit);
  out << "window_index,net,net_type,node_count,edge_count,source_count,pin_mapped_current_a,generic_current_a,"
         "pin_current_coverage_pct,load_current_a,source_current_a,current_balance_error_a,"
         "current_balance_relative,max_abs_residual_a,l2_residual_a,relative_l2_residual,"
         "source_node_load_current_a,total_load_current_a,solver,prepare_seconds,solve_seconds,iterations,"
         "matrix_reused,symbolic_reused,fallback,partition_count,partition_depth,"
         "symbolic_preparations,numeric_preparations,solve_count\n"
      << std::setprecision(12);
  for (const auto& d : diagnostics) {
    out << d.window_index << ',' << csvField(d.net_name) << ',' << (d.net_type == NetType::kPower ? "POWER" : "GROUND")
        << ',' << d.node_count << ',' << d.edge_count << ',' << d.source_count << ',' << d.pin_mapped_current_a << ','
        << d.generic_current_a << ',' << d.pin_current_coverage_pct << ',' << d.load_current_a << ',' << d.source_current_a
        << ',' << d.current_balance_error_a << ',' << d.current_balance_relative << ',' << d.max_abs_residual_a << ','
        << d.l2_residual_a << ',' << d.relative_l2_residual << ',' << d.source_node_load_current_a << ','
        << d.total_load_current_a << ',' << d.solver.method << ',' << d.solver.prepare_seconds << ','
        << d.solver.solve_seconds << ',' << d.solver.iterations << ',' << d.solver.reused_matrix << ','
        << d.solver.reused_symbolic << ',' << d.solver.fallback << ',' << d.solver.partition_count << ','
        << d.solver.partition_depth << ',' << d.solver.symbolic_preparations << ',' << d.solver.numeric_preparations
        << ',' << d.solver.solves << '\n';
  }
  out.close();
}

void writeSupplyGapsDiagnostic(const std::filesystem::path& path, const SupplyCoverage& coverage)
{
  if (coverage.gaps.empty()) {
    std::error_code ec;
    std::filesystem::remove(path, ec);
    return;
  }
  std::ofstream out(path);
  if (!out) {
    throw std::runtime_error("Cannot create supply gaps diagnostic: " + path.string());
  }
  out.exceptions(std::ios::failbit | std::ios::badbit);
  out << "window_index\tinstance_id\tinstance_name\tpower_pin\tground_pin\tvoltage_v\tcurrent_a\tpower_net\tground_net\t"
         "power_analyzed\tground_analyzed\n"
      << std::setprecision(17);
  for (const auto& g : coverage.gaps) {
    out << g.window_index << '\t' << g.instance_id << '\t' << g.instance_name << '\t' << g.power_pin << '\t'
        << g.ground_pin << '\t' << g.voltage_v << '\t' << g.current_a << '\t' << g.power_net << '\t' << g.ground_net
        << '\t' << g.power_analyzed << '\t' << g.ground_analyzed << '\n';
  }
  out.close();
}

}  // namespace iemir
