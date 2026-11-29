// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#pragma once

#include <exception>
#include <memory>
#include <optional>

#include "lef/LefLibraryImporter.h"
#include "lefrReader.hpp"

namespace eccdb::lef_detail {

class TechImport
{
 public:
  struct State;
  explicit TechImport(TechStore& technology);
  ~TechImport();

  [[nodiscard]] State& state() noexcept { return *_state; }
  static void registerCallbacks();
  static void readUnits(State& state, const LefDefParser::lefiUnits& source, std::optional<double> database_units);
  void commit();
  void rollback() noexcept;

 private:
  TechStore& _technology;
  std::unique_ptr<State> _state;
};

class LibraryImport
{
 public:
  struct State;
  LibraryImport(const TechStore& technology, LibraryStore& library, LefLibraryImportTiming& timing, bool technology_ready);
  ~LibraryImport();

  [[nodiscard]] State& state() noexcept { return *_state; }
  static void registerCallbacks();
  static void readUnits(State& state, double database_units);
  void finishFile();
  std::vector<LefLibraryImportDiagnostic> finish();

 private:
  std::unique_ptr<State> _state;
};

struct ParserState
{
  TechImport::State* tech = nullptr;
  LibraryImport::State* library = nullptr;
  std::exception_ptr callback_failure;
};

template <typename Function>
int guardedCallback(lefiUserData user_data, Function&& function) noexcept
{
  auto* parser = static_cast<ParserState*>(user_data);
  if (parser == nullptr || parser->callback_failure) {
    return PARSE_ERROR;
  }
  try {
    function(*parser);
    return PARSE_OK;
  } catch (...) {
    parser->callback_failure = std::current_exception();
    return PARSE_ERROR;
  }
}

void parseLefFiles(std::span<const std::filesystem::path> files, TechImport* tech, LibraryImport* library,
                   LefLibraryImportTiming* timing = nullptr);

}  // namespace eccdb::lef_detail
