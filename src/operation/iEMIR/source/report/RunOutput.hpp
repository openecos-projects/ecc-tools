// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <chrono>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <string_view>

namespace iemir {

class RunOutput
{
 public:
  explicit RunOutput(std::filesystem::path root_directory);
  ~RunOutput();

  RunOutput(const RunOutput&) = delete;
  RunOutput& operator=(const RunOutput&) = delete;

  void prepare();
  void cleanStaleOwnedArtifacts() const;

  const std::filesystem::path& rootDir() const { return _root_dir; }
  std::filesystem::path reporterDir() const { return _root_dir / "emir_reporter"; }
  std::filesystem::path diagnosticsDir() const { return _root_dir / "diagnostics"; }
  std::filesystem::path logPath() const { return _root_dir / "emir.log"; }

  template <typename... Args>
  void info(const Args&... args)
  {
    logLine("INFO", args...);
  }

  template <typename... Args>
  void warn(const Args&... args)
  {
    logLine("WARN", args...);
  }

  static void removeStaleDisplays(const std::filesystem::path& directory, std::string_view prefix,
                                  const std::set<std::filesystem::path>& published);

 private:
  template <typename... Args>
  void logLine(std::string_view level, const Args&... args)
  {
    std::ostringstream oss;
    (oss << ... << args);
    writeLog(level, oss.str());
  }

  void writeLog(std::string_view level, const std::string& message);

  std::filesystem::path _root_dir;
  std::ofstream _log_stream;
};

class ScopedTimer
{
 public:
  ScopedTimer() : _start(std::chrono::steady_clock::now()) {}
  double elapsedSeconds() const
  {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - _start).count();
  }

 private:
  std::chrono::steady_clock::time_point _start;
};

}  // namespace iemir
