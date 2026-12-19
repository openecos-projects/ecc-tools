// SPDX-License-Identifier: MulanPSL-2.0
#include "RunOutput.hpp"

#include <ctime>
#include <iomanip>
#include <iostream>
#include <stdexcept>

namespace iemir {
namespace {

std::string currentTimestamp()
{
  const std::time_t now = std::time(nullptr);
  std::tm local_tm{};
  localtime_r(&now, &local_tm);
  std::ostringstream oss;
  oss << std::put_time(&local_tm, "%Y-%m-%d %H:%M:%S");
  return oss.str();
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
  std::error_code ec;
  std::filesystem::create_directories(_root_dir, ec);
  if (ec) {
    throw std::runtime_error("Failed to create output directory '" + _root_dir.string() + "': " + ec.message());
  }
  std::filesystem::create_directories(reporterDir(), ec);
  if (ec) {
    throw std::runtime_error("Failed to create reporter directory '" + reporterDir().string() + "': " + ec.message());
  }
  std::filesystem::create_directories(diagnosticsDir(), ec);
  if (ec) {
    throw std::runtime_error("Failed to create diagnostics directory '" + diagnosticsDir().string() + "': " + ec.message());
  }
  if (_log_stream.is_open()) {
    _log_stream.close();
  }
  _log_stream.open(logPath(), std::ios::out | std::ios::trunc);
  if (!_log_stream) {
    throw std::runtime_error("Cannot open EMIR log file: " + logPath().string());
  }
}

void RunOutput::cleanStaleOwnedArtifacts() const
{
  std::error_code ec;
  const auto rep_dir = reporterDir();
  for (const char* name : {"ir.rpt", "em.rpt", "em_summary.csv", "supply_coverage.rpt", "ir_windows.tsv"}) {
    std::filesystem::remove(rep_dir / name, ec);
  }
  removeStaleDisplays(rep_dir, "ir-", {});
  removeStaleDisplays(rep_dir, "em-", {});
  if (std::filesystem::is_directory(rep_dir, ec)) {
    for (const auto& entry : std::filesystem::directory_iterator(rep_dir, ec)) {
      if (entry.path().extension() == ".tmp") {
        std::filesystem::remove(entry.path(), ec);
      }
    }
  }
  const auto diag_dir = diagnosticsDir();
  for (const char* name : {"source_connections.csv", "solver_diagnostics.csv", "supply_gaps.tsv"}) {
    std::filesystem::remove(diag_dir / name, ec);
  }
  if (std::filesystem::is_directory(diag_dir, ec)) {
    for (const auto& entry : std::filesystem::directory_iterator(diag_dir, ec)) {
      if (entry.path().extension() == ".tmp") {
        std::filesystem::remove(entry.path(), ec);
      }
    }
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
    const auto text = name.string();
    if (text.starts_with(prefix) && entry.path().extension() == ".gdisplay" && !published.contains(name)) {
      std::filesystem::remove(entry.path(), ec);
    }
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

}  // namespace iemir
