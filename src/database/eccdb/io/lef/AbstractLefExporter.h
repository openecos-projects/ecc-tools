// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip


#pragma once

#include <filesystem>
#include <iosfwd>

namespace eccdb {

class DesignStore;
class LibraryStore;
class TechStore;

class AbstractLefExporter
{
 public:
  // Write a block macro in die-local coordinates, using DEF's DBU scale.
  static void write(std::ostream& output, const TechStore& tech, const LibraryStore& library, const DesignStore& design);
  static void write(const std::filesystem::path& path, const TechStore& tech, const LibraryStore& library, const DesignStore& design);
};

}  // namespace eccdb
