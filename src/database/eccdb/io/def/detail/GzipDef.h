// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2026 Peng Cheng Laboratory

#pragma once

#include <filesystem>

namespace eccdb {

class DefDesignExporter;

namespace def_detail {

inline bool hasGzipExtension(const std::filesystem::path& path)
{
  const auto extension = path.extension().string();
  return extension.size() == 3 && extension[0] == '.' && (extension[1] == 'g' || extension[1] == 'G')
         && (extension[2] == 'z' || extension[2] == 'Z');
}

// Call with the SI2 DEF parser initialized and its mutex held.
int readDefFile(const std::filesystem::path& path, void* user_data);
void writeGzipDef(const DefDesignExporter& exporter, const std::filesystem::path& path);

}  // namespace def_detail
}  // namespace eccdb
