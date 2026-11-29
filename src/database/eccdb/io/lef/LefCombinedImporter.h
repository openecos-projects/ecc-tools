// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#pragma once

#include "lef/LefLibraryImporter.h"

namespace eccdb {

// One-shot import into empty stores. Construct the library against the supplied
// technology registry. SI2 reads each file once, then library references are
// resolved using the collected technology definitions.
class LefCombinedImporter
{
 public:
  LefCombinedImporter(TechStore& technology, LibraryStore& library) : _technology(technology), _library(library) {}

  void import(const std::filesystem::path& file);
  void import(std::span<const std::filesystem::path> files);

  [[nodiscard]] const std::vector<LefLibraryImportDiagnostic>& diagnostics() const noexcept { return _diagnostics; }

 private:
  TechStore& _technology;
  LibraryStore& _library;
  std::vector<LefLibraryImportDiagnostic> _diagnostics;
  bool _used = false;
};

}  // namespace eccdb
