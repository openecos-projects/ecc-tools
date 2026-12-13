// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#pragma once

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cmath>
#include <limits>
#include <deque>
#include <entt/container/dense_map.hpp>
#include <entt/container/dense_set.hpp>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "lef/detail/LefImport.h"
#include "library/master_term/model/MasterTermComponents.h"

namespace eccdb::lef_detail {

namespace library_import {

using LefNameId = uint32_t;

class LefNamePool
{
 public:
  LefNameId intern(std::string_view value)
  {
    const auto found = _ids.find(value);
    if (found != _ids.end()) {
      return found->second;
    }
    const auto id = static_cast<LefNameId>(_values.size());
    _values.emplace_back(value);
    _ids.emplace(_values.back(), id);
    return id;
  }

  [[nodiscard]] std::string_view get(LefNameId id) const
  {
    if (id >= _values.size()) {
      throw std::out_of_range("invalid staged LEF name id");
    }
    return _values[id];
  }

 private:
  std::deque<std::string> _values;
  entt::dense_map<std::string_view, LefNameId> _ids;
};

inline std::string_view requiredName(const char* value, const char* field)
{
  if (value == nullptr || *value == '\0') {
    throw std::runtime_error(std::string(field) + " is required");
  }
  return value;
}

struct StagedRect
{
  double x1, y1, x2, y2;
};

using MicronPoint = std::pair<double, double>;

struct StagedPath
{
  double width = 0.0;
  std::vector<MicronPoint> points;
};

struct StagedVia
{
  LefNameId name;
  MicronPoint position;
};

struct StagedLayerClause
{
  LefNameId layer;
  uint32_t flags = 0;
  double spacing = 0.0;
  double design_rule_width = 0.0;
  double path_width = 0.0;
  std::vector<std::variant<StagedRect, StagedPath>> rectangles;
  std::vector<std::vector<MicronPoint>> polygons;
};

struct StagedGeometry
{
  LibraryMasterPortClass port_class = LibraryMasterPortClass::kNone;
  std::vector<StagedLayerClause> layers;
  std::vector<StagedVia> vias;
};

struct StagedTerm
{
  LibraryMasterTerm term;
  LibraryMasterTermAntenna antenna;
  std::vector<StagedGeometry> ports;
};

struct StagedSite
{
  LibrarySite site;
  std::optional<MicronPoint> size;
  // ROWPATTERN is an unsupported SITE attribute.
  bool has_row_pattern = false;
};

struct StagedMaster
{
  LibraryCellMaster master;
  std::optional<std::string> site;
  std::optional<MicronPoint> origin;
  std::optional<MicronPoint> size;
  std::vector<std::variant<StagedTerm, StagedGeometry>> children;
};

}  // namespace library_import

struct LibraryImport::State
{
  const TechStore& technology;
  LibraryStore& library;
  LefLibraryImportTiming& timing;
  std::optional<int32_t> units;
  std::optional<int32_t> declared_units;
  library_import::LefNamePool names;
  std::vector<library_import::StagedSite> sites;
  entt::dense_map<std::string, size_t> site_indices;
  entt::dense_set<std::string> file_site_names;
  entt::dense_set<std::string> master_names;
  std::optional<library_import::StagedMaster> current_master;
  std::vector<std::variant<size_t, library_import::StagedMaster>> pending;
  entt::dense_map<std::string, size_t> diagnostics;
  entt::dense_map<std::string_view, TechLayerId> layers;
  entt::dense_map<std::string_view, TechViaMasterId> vias;
  bool committed = false;
};

namespace library_import {

using Staging = lef_detail::LibraryImport::State;
using Clock = std::chrono::steady_clock;

inline std::string upper(std::string value)
{
  std::transform(value.begin(), value.end(), value.begin(),
                 [](unsigned char character) { return static_cast<char>(std::toupper(character)); });
  return value;
}

inline std::string requiredText(const char* value, const char* field)
{
  return std::string(requiredName(value, field));
}

inline int32_t toDbu(double value, int32_t units, const char* field)
{
  const double scaled = value * static_cast<double>(units);
  if (!std::isfinite(value) || !std::isfinite(scaled) || scaled < static_cast<double>(std::numeric_limits<int32_t>::min())
      || scaled > static_cast<double>(std::numeric_limits<int32_t>::max())) {
    throw std::runtime_error(std::string(field) + " is outside int32 DBU range");
  }
  return static_cast<int32_t>(std::llround(scaled));
}

inline void recordDiagnostic(Staging& staging, std::string statement, size_t count = 1)
{
  if (count != 0) {
    staging.diagnostics[std::move(statement)] += count;
  }
}

inline uint64_t elapsedMicroseconds(Clock::time_point start)
{
  return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count());
}

inline StagedMaster& currentMaster(Staging& staging)
{
  if (!staging.current_master) {
    throw std::runtime_error("SI2 MACRO child callback appears outside MACRO");
  }
  return *staging.current_master;
}

template <typename Function>
int timedCallback(lefiUserData user_data, uint64_t LefLibraryImportTiming::*field, Function&& function) noexcept
{
  return lef_detail::guardedCallback(user_data, [&](lef_detail::ParserState& parser) {
    auto& staging = *parser.library;
    const auto start = Clock::now();
    function(staging);
    staging.timing.*field += elapsedMicroseconds(start);
  });
}

int pinCallback(LefDefParser::lefrCallbackType_e type, LefDefParser::lefiPin* source, lefiUserData user_data) noexcept;
int obstructionCallback(LefDefParser::lefrCallbackType_e type, LefDefParser::lefiObstruction* source, lefiUserData user_data) noexcept;
void writeTerm(Staging& staging, LibraryCellMasterId master, StagedTerm& source);
void writeObs(Staging& staging, LibraryCellMasterId master, const StagedGeometry& source);

}  // namespace library_import

}  // namespace eccdb::lef_detail
