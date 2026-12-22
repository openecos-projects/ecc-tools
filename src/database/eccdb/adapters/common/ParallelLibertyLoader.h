// SPDX-License-Identifier: MulanPSL-2.0

#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>
#include <exception>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "Lib.hh"
#include "LibParserCpp.hh"
#include "Logger.hpp"

namespace eccdb::adapters {

inline auto loadLibertyLibrariesParallel(const std::vector<std::string>& paths, std::size_t max_workers = 4)
    -> std::vector<std::unique_ptr<eccdb::LibLibrary>>
{
  std::vector<std::unique_ptr<eccdb::LibLibrary>> libraries(paths.size());
  const auto load = [&](std::size_t index) {
    const auto& path = paths[index];
    if (path.empty()) {
      throw std::invalid_argument("liberty_files contains an empty path");
    }
    // Each worker owns its reader and linked library, as in the legacy loader.
    eccdb::LibertyReader reader(path.c_str());
    if (!reader.readLib() || !reader.linkLib()) {
      throw std::runtime_error("failed to parse or link Liberty file: " + path);
    }
    libraries[index] = reader.takeLib();
    if (!libraries[index]) {
      throw std::runtime_error("Liberty parser returned no library for: " + path);
    }
  };

  const auto worker_count = std::min(paths.size(), std::max<std::size_t>(1, std::min<std::size_t>(max_workers, std::thread::hardware_concurrency())));
  if (worker_count <= 1) {
    for (std::size_t index = 0; index < paths.size(); ++index) {
      load(index);
    }
    return libraries;
  }

  const auto started = std::chrono::steady_clock::now();
  struct SilentOutputScope
  {
    bool previous = eccdb::Lib::isSilentOutput();
    SilentOutputScope() { eccdb::Lib::setSilentOutput(true); }
    ~SilentOutputScope() { eccdb::Lib::setSilentOutput(previous); }
  };
  // The legacy loader also suppresses worker logging because the shared
  // Liberty logger buffers messages when no log file is open.
  static std::mutex load_mutex;
  std::lock_guard lock(load_mutex);
  std::atomic_size_t next = 0;
  std::vector<std::exception_ptr> errors(paths.size());
  {
    const SilentOutputScope silence;
    std::vector<std::jthread> workers;
    workers.reserve(worker_count);
    for (std::size_t worker = 0; worker < worker_count; ++worker) {
      workers.emplace_back([&] {
        for (auto index = next.fetch_add(1, std::memory_order_relaxed); index < paths.size();
             index = next.fetch_add(1, std::memory_order_relaxed)) {
          try {
            load(index);
          } catch (...) {
            errors[index] = std::current_exception();
          }
        }
      });
    }
  }
  for (const auto& error : errors) {
    if (error) {
      std::rethrow_exception(error);
    }
  }
  const auto elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
  ECCLOG.info(ecc::Loc::current(), "Loaded ", paths.size(), " Liberty files with ", worker_count, " workers in ", elapsed, " s");
  return libraries;
}

}  // namespace eccdb::adapters
