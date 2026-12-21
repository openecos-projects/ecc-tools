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
#include <unistd.h>

#include <algorithm>
#include <cassert>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "utility/logger/Logger.hpp"

int main()
{
  setenv("ECC_LOGGER_THROW_ON_ERROR", "1", 1);

  ecc::Logger& logger = ecc::Logger::getInst();

  // info/warn must not throw in throw-on-error mode.
  logger.info(ecc::Loc::current(), "info message should not throw");
  logger.warn(ecc::Loc::current(), "warn message should not throw");

  bool threw = false;
  try {
    logger.error(ecc::Loc::current(), "boom", 42);
  } catch (const std::runtime_error& e) {
    threw = true;
    assert(std::strcmp(e.what(), "boom42") == 0);
  }
  assert(threw);

  constexpr int workers = 16;
  constexpr int messages_per_worker = 64;
  std::vector<std::thread> threads;
  for (int worker = 0; worker < workers; ++worker) {
    threads.emplace_back([&, worker] {
      for (int message = 0; message < messages_per_worker; ++message) {
        logger.warn(ecc::Loc::current(), "parallel warning ", worker, '/', message);
      }
    });
  }
  for (auto& thread : threads) {
    thread.join();
  }
  const auto path = std::filesystem::temp_directory_path() / ("ecc-logger-test-" + std::to_string(getpid()) + ".log");
  logger.openLogFileStream(path.string());
  logger.info(ecc::Loc::current(), "flush buffered messages");
  logger.closeLogFileStream();
  std::ifstream stream(path);
  std::vector<bool> seen(workers * messages_per_worker);
  constexpr std::string_view marker = "parallel warning ";
  for (std::string line; std::getline(stream, line);) {
    const auto offset = line.find(marker);
    if (offset == std::string::npos) {
      continue;
    }
    const auto worker_and_message = line.substr(offset + marker.size());
    const auto slash = worker_and_message.find('/');
    const auto worker = std::stoi(worker_and_message.substr(0, slash));
    const auto message = std::stoi(worker_and_message.substr(slash + 1));
    if (worker < 0 || worker >= workers || message < 0 || message >= messages_per_worker || seen[worker * messages_per_worker + message]) {
      return 1;
    }
    seen[worker * messages_per_worker + message] = true;
  }
  stream.close();
  std::filesystem::remove(path);
  return std::ranges::all_of(seen, [](bool found) { return found; }) ? 0 : 1;
}
