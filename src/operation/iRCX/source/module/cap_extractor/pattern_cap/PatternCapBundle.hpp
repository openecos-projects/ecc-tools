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
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#pragma once

#include <cstdint>
#include <fstream>
#include <istream>
#include <memory>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>

#include "FinitePatternTable.hpp"
#include "PatternCapacitanceTable.hpp"
#include "RetentionAndXLayer.hpp"
#include "StudyPatternGrid.hpp"

namespace ircx::pattern_cap {

struct PatternCapBundle
{
  std::shared_ptr<const PatternCapLibrary> base_lib;
  std::shared_ptr<const FinitePatternLibrary> finite_lib;
  std::shared_ptr<const FallbackPatternGrid> fallback_grid;
  std::shared_ptr<const CrossLayerTable> xlayer_table;
  std::shared_ptr<const RetentionCurve> retention_curve;
};

// Loads a single-file IRCX_CAP_TABLE_V2 table.
// Trailing framed sections (SECTION FINITE|GRID|XLAYER|RETENTION <byte_len> ... END_SECTION)
// are optional, so both standalone base tables and unified single-file V2 bundles are supported.
inline PatternCapBundle loadPatternCapBundleFromStream(std::istream& in, bool use_green_coords,
                                                       std::string_view finite_interpolation)
{
  PatternCapBundle bundle;
  bundle.base_lib = std::make_shared<const PatternCapLibrary>(in, use_green_coords, /*allow_trailing_sections=*/true);

  std::set<std::string> seen_sections;
  constexpr std::size_t kMaxSectionBytes = 512ULL * 1024ULL * 1024ULL;
  while (true) {
    in >> std::ws;
    if (in.eof()) {
      break;
    }
    std::string tag, name;
    std::size_t byte_len = 0;
    if (!(in >> tag >> name >> byte_len) || tag != "SECTION") {
      throw std::runtime_error("unexpected trailing data in IRCX_CAP_TABLE_V2 file (expected SECTION)");
    }
    if (byte_len > kMaxSectionBytes) {
      throw std::runtime_error("IRCX_CAP_TABLE_V2 section exceeds size limit: " + name);
    }
    if (!seen_sections.insert(name).second) {
      throw std::runtime_error("duplicate IRCX_CAP_TABLE_V2 section: " + name);
    }
    // Consume the exact single line ending after <byte_len>
    int ch = in.get();
    if (ch == '\r') {
      ch = in.get();
    }
    if (ch != '\n') {
      throw std::runtime_error("IRCX_CAP_TABLE_V2 section header must end with newline: " + name);
    }

    std::string payload(byte_len, '\0');
    if (byte_len > 0) {
      in.read(payload.data(), static_cast<std::streamsize>(byte_len));
      if (static_cast<std::size_t>(in.gcount()) != byte_len) {
        throw std::runtime_error("truncated IRCX_CAP_TABLE_V2 section payload: " + name);
      }
    }

    std::string end_tok;
    if (!(in >> end_tok) || end_tok != "END_SECTION") {
      throw std::runtime_error("missing END_SECTION terminator for IRCX_CAP_TABLE_V2 section: " + name);
    }

    if (name == "FINITE") {
      std::istringstream ss(payload);
      bundle.finite_lib = std::make_shared<const FinitePatternLibrary>(ss, finite_interpolation);
    } else if (name == "GRID") {
      std::istringstream ss(payload);
      auto grid = std::make_shared<FallbackPatternGrid>();
      grid->read(ss);
      bundle.fallback_grid = std::move(grid);
    } else if (name == "XLAYER") {
      std::istringstream ss(payload);
      bundle.xlayer_table = std::make_shared<const CrossLayerTable>(ss);
    } else if (name == "RETENTION") {
      auto curve = std::make_shared<RetentionCurve>();
      if (!curve->loadFromJsonText(payload)) {
        throw std::runtime_error("invalid or empty RETENTION section in IRCX_CAP_TABLE_V2");
      }
      bundle.retention_curve = std::move(curve);
    } else {
      throw std::runtime_error("unknown IRCX_CAP_TABLE_V2 section: " + name);
    }
  }
  return bundle;
}

inline PatternCapBundle loadPatternCapBundleFile(const std::string& path, bool use_green_coords,
                                                 std::string_view finite_interpolation)
{
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    throw std::runtime_error("cannot read capacitance table: " + path);
  }
  return loadPatternCapBundleFromStream(in, use_green_coords, finite_interpolation);
}

inline void writePatternCapSection(std::ostream& out, std::string_view name, std::string_view payload)
{
  out << "SECTION " << name << " " << payload.size() << "\n";
  if (!payload.empty()) {
    out.write(payload.data(), static_cast<std::streamsize>(payload.size()));
    if (payload.back() != '\n') {
      out << "\n";
    }
  }
  out << "END_SECTION\n";
}

}  // namespace ircx::pattern_cap
