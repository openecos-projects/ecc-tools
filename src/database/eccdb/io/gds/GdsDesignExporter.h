// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <filesystem>
#include <iosfwd>
#include <vector>

namespace eccdb {

class TechStore;
class LibraryStore;
class DesignStore;

struct GdsDesignExportOptions
{
  // Empty selects zero-based LEF layer order and datatype zero.
  std::filesystem::path layer_map;
  // Library structures named after LEF masters replace their abstract geometry.
  std::vector<std::filesystem::path> lib_gds_paths;
};

class GdsDesignExporter
{
 public:
  GdsDesignExporter(const TechStore& technology, const LibraryStore& library, const DesignStore& design)
      : _technology(technology), _library(library), _design(design)
  {
  }

  void write(std::ostream& stream, const GdsDesignExportOptions& options = {}) const;
  void write(const std::filesystem::path& path, const GdsDesignExportOptions& options = {}) const;

 private:
  const TechStore& _technology;
  const LibraryStore& _library;
  const DesignStore& _design;
};

}  // namespace eccdb
