// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include "lef/LefCombinedImporter.h"

#include <array>
#include <stdexcept>

#include "lef/detail/LefImport.h"

namespace eccdb {

void LefCombinedImporter::import(const std::filesystem::path& file)
{
  const std::array files{file};
  import(std::span<const std::filesystem::path>(files));
}

void LefCombinedImporter::import(std::span<const std::filesystem::path> files)
{
  if (_used) {
    throw std::logic_error("combined LEF importer is one-shot");
  }
  _used = true;
  if (files.empty()) {
    throw std::invalid_argument("combined LEF importer requires at least one file");
  }

  LefLibraryImportTiming timing;
  lef_detail::TechImport technology(_technology);
  bool technology_committed = false;
  try {
    lef_detail::LibraryImport library(_technology, _library, timing, false);
    lef_detail::parseLefFiles(files, &technology, &library, &timing);
    technology.commit();
    technology_committed = true;
    _diagnostics = library.finish();
  } catch (...) {
    if (technology_committed) {
      technology.rollback();
    }
    throw;
  }
}

}  // namespace eccdb
