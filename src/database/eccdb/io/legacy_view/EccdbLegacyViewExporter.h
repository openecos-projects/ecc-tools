// SPDX-License-Identifier: MulanPSL-2.0

#pragma once

#include <filesystem>

namespace eccdb {

class ChipSession;

struct LegacyViewOptions
{
  bool include_drc = true;
  bool include_clock_tree = true;
  bool render_thumbnail = true;
  // An empty path writes thumbnail.png next to geometry.manifest.
  std::filesystem::path thumbnail_path;
};

class EccdbLegacyViewExporter
{
 public:
  // Returns the published ECGEOM01 manifest path. The design must have a die.
  static std::filesystem::path write(const ChipSession& session, const std::filesystem::path& output_dir,
                                     const LegacyViewOptions& options = {});
};

}  // namespace eccdb
