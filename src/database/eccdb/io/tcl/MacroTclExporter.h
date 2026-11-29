// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#pragma once

#include <filesystem>
#include <iosfwd>

namespace eccdb {

class DesignStore;
class LibraryStore;

class MacroTclExporter
{
 public:
  // Uses iFP's macro_location.tcl reader format, with microns and R0/MX/etc.
  static void write(std::ostream& output, const DesignStore& design, const LibraryStore& library);
  static void write(const std::filesystem::path& path, const DesignStore& design, const LibraryStore& library);
};

}  // namespace eccdb
