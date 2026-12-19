// SPDX-License-Identifier: MulanPSL-2.0
#include "RunOutput.hpp"

#include <array>
#include <ctime>
#include <iomanip>
#include <iostream>
#include <stdexcept>

#include "Reports.hpp"

namespace iemir {
namespace {

constexpr std::array<const char*, 5> kOwnedReportFiles = {
    "ir.rpt", "em.rpt", "em_summary.csv", "supply_coverage.rpt", "ir_windows.tsv",
};
constexpr std::array<const char*, 3> kOwnedDiagnosticFiles = {
    "source_connections.csv", "solver_diagnostics.csv", "supply_gaps.tsv",
};

std::string currentTimestamp()
{
  const std::time_t now = std::time(nullptr);
  std::tm local_tm{};
  localtime_r(&now, &local_tm);
  std::ostringstream oss;
  oss << std::put_time(&local_tm, "%Y-%m-%d %H:%M:%S");
  return oss.str();
}

void removeOwnedFile(const std::filesystem::path& path)
{
  rejectSymlinkPath(path);
  std::error_code ec;
  const bool removed = std::filesystem::remove(path, ec);
  if (ec) {
    throw std::runtime_error("Failed to remove stale EMIR artifact '" + path.string() + "': " + ec.message());
  }
  (void) removed;
}

void ensureOwnedDirectory(const std::filesystem::path& dir, const char* label)
{
  rejectSymlinkPath(dir);
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  if (ec) {
    throw std::runtime_error(std::string("Failed to create ") + label + " directory '" + dir.string() + "': " + ec.message());
  }
  rejectSymlinkPath(dir);
}

bool isOwnedDisplayFile(const std::filesystem::path& path, std::string_view prefix)
{
  const std::string name = path.filename().string();
  if (!name.starts_with(prefix)) {
    return false;
  }
  return name.ends_with(".gdisplay") || name.ends_with(".gdisplay.tmp");
}

}  // namespace

RunOutput::RunOutput(std::filesystem::path root_directory)
    : _root_dir(std::filesystem::absolute(std::move(root_directory)).lexically_normal())
{
}

RunOutput::~RunOutput()
{
  if (_log_stream.is_open()) {
    _log_stream.flush();
    _log_stream.close();
  }
}

void RunOutput::prepare()
{
  ensureOwnedDirectory(_root_dir, "output");
  ensureOwnedDirectory(reporterDir(), "reporter");
  ensureOwnedDirectory(diagnosticsDir(), "diagnostics");
  if (_log_stream.is_open()) {
    _log_stream.close();
  }
  rejectSymlinkPath(logPath());
  _log_stream.open(logPath(), std::ios::out | std::ios::trunc);
  if (!_log_stream) {
    throw std::runtime_error("Cannot open EMIR log file: " + logPath().string());
  }
}

void RunOutput::cleanStaleOwnedArtifacts() const
{
  const auto rep_dir = reporterDir();
  rejectSymlinkPath(rep_dir);
  for (const char* name : kOwnedReportFiles) {
    removeOwnedFile(rep_dir / name);
    removeOwnedFile(rep_dir / (std::string(name) + ".tmp"));
  }
  removeStaleDisplays(rep_dir, "ir-", {});
  removeStaleDisplays(rep_dir, "em-", {});

  const auto diag_dir = diagnosticsDir();
  rejectSymlinkPath(diag_dir);
  for (const char* name : kOwnedDiagnosticFiles) {
    removeOwnedFile(diag_dir / name);
    removeOwnedFile(diag_dir / (std::string(name) + ".tmp"));
  }
}

void RunOutput::removeStaleDisplays(const std::filesystem::path& directory, std::string_view prefix,
                                    const std::set<std::filesystem::path>& published)
{
  std::error_code ec;
  if (!std::filesystem::is_directory(directory, ec)) {
    return;
  }
  for (const auto& entry : std::filesystem::directory_iterator(directory, ec)) {
    const auto name = entry.path().filename();
    if (isOwnedDisplayFile(entry.path(), prefix) && !published.contains(name)) {
      removeOwnedFile(entry.path());
    }
  }
  if (ec) {
    throw std::runtime_error("Failed to enumerate display directory '" + directory.string() + "': " + ec.message());
  }
}

void RunOutput::writeLog(std::string_view level, const std::string& message)
{
  const std::string line = "[EMIR " + currentTimestamp() + " " + std::string(level) + "] " + message + "\n";
  if (_log_stream.is_open()) {
    _log_stream << line;
    _log_stream.flush();
  }
  std::cout << line;
}

void publishAllOutputs(const RunOutput& output, const Design& design, const PowerGrid& grid,
                       const WindowAnalysisResult& ir_result, const EMResult& em_result)
{
  const auto rep_dir = output.reporterDir();
  const auto diag_dir = output.diagnosticsDir();

  writeIRReport(rep_dir / "ir.rpt", design, grid, ir_result.selected_snapshot);
  writeEMReport(rep_dir / "em.rpt", design, grid, ir_result.selected_snapshot, em_result);
  writeEMSummary(rep_dir / "em_summary.csv", em_result);
  writeSupplyCoverageReport(rep_dir / "supply_coverage.rpt", ir_result.selected_snapshot.coverage);
  writeWindowHistoryReport(rep_dir / "ir_windows.tsv", ir_result.window_history);

  writeIRDisplays(rep_dir, design, grid, ir_result.selected_snapshot);
  writeEMDisplays(rep_dir, design, grid, em_result);

  writeSourceConnectionsDiagnostic(diag_dir / "source_connections.csv", grid.source_contacts);
  writeSolverDiagnostics(diag_dir / "solver_diagnostics.csv", ir_result.all_diagnostics);
  writeSupplyGapsDiagnostic(diag_dir / "supply_gaps.tsv", ir_result.selected_snapshot.coverage);
}

}  // namespace iemir
