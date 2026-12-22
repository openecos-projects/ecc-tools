// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#pragma once

#include <cstddef>
#include <filesystem>
#include <string>
#include <vector>

#include "design/DesignStore.h"

namespace eccdb {

struct DefDesignImportDiagnostic
{
  std::string statement;
  std::size_t occurrence_count = 0;
  // Legacy fill diagnostics also identify forms stored in DEF extensions,
  // outside the rectangle-only fill API and binary archive.
  bool stored_in_def_extensions = false;
};

// One-shot importer from SI2 DEF callbacks into one empty DesignStore.
// Callbacks create EnTT objects immediately. Only unresolved cross-section
// references are retained until the referenced object is available.
class DefDesignImporter
{
 public:
  explicit DefDesignImporter(DesignStore& design) : _design(design) {}

  void import(const std::filesystem::path& file);

  [[nodiscard]] const std::vector<DefDesignImportDiagnostic>& diagnostics() const noexcept { return _diagnostics; }

 private:
  DesignStore& _design;
  std::vector<DefDesignImportDiagnostic> _diagnostics;
  bool _used = false;
};

}  // namespace eccdb
