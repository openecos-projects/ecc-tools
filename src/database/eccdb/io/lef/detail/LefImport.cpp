// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include "lef/detail/LefImport.h"

#include <chrono>
#include <cstdio>
#include <stdexcept>

#include "detail/PathIO.h"
#include "lef/detail/LefParserMutex.h"

namespace eccdb::lef_detail {
namespace {

using namespace LefDefParser;

int unitsCallback(lefrCallbackType_e type, lefiUnits* source, lefiUserData user_data) noexcept
{
  return guardedCallback(user_data, [&](ParserState& parser) {
    if (type != lefrUnitsCbkType || source == nullptr) {
      throw std::runtime_error("invalid SI2 UNITS callback");
    }

    std::optional<double> database_units;
    if (source->hasDatabase()) {
      database_units = source->databaseNumber();
    }
    if (parser.tech != nullptr) {
      TechImport::readUnits(*parser.tech, *source, database_units);
    }
    if (parser.library != nullptr && database_units) {
      LibraryImport::readUnits(*parser.library, *database_units);
    }
  });
}

class ParserSession
{
 public:
  ParserSession(bool tech, bool library)
  {
    if (lefrInit() != 0) {
      throw std::runtime_error("failed to initialize SI2 LEF parser session");
    }
    lefrSetUnitsCbk(unitsCallback);
    if (tech) {
      TechImport::registerCallbacks();
    }
    if (library) {
      LibraryImport::registerCallbacks();
    }
  }

  ~ParserSession() { static_cast<void>(lefrClear()); }
  ParserSession(const ParserSession&) = delete;
  ParserSession& operator=(const ParserSession&) = delete;
};

}  // namespace

void parseLefFiles(std::span<const std::filesystem::path> files, TechImport* tech, LibraryImport* library, LefLibraryImportTiming* timing)
{
  const std::scoped_lock lock(parserMutex());
  ParserState parser{.tech = tech == nullptr ? nullptr : &tech->state(), .library = library == nullptr ? nullptr : &library->state()};
  for (const auto& path : files) {
    if (path.empty()) {
      throw std::invalid_argument("LEF path must not be empty");
    }

    const auto filename = path.string();
    ParserSession session(tech != nullptr, library != nullptr);
    std::unique_ptr<FILE, decltype(&std::fclose)> file(io_detail::openTextInput(path), &std::fclose);
    if (!file) {
      throw std::runtime_error("cannot open LEF file: " + path.string());
    }

    const auto start = std::chrono::steady_clock::now();
    const auto result = lefrRead(file.get(), filename.c_str(), &parser);
    if (timing != nullptr) {
      timing->parser_microseconds
          += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count());
    }
    if (parser.callback_failure) {
      std::rethrow_exception(parser.callback_failure);
    }
    if (result != 0) {
      throw std::runtime_error("SI2 failed to parse LEF file: " + path.string());
    }
    if (library != nullptr) {
      library->finishFile();
    }
  }
}

}  // namespace eccdb::lef_detail
