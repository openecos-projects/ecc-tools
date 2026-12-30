// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#pragma once

#include <filesystem>
#include <iosfwd>
#include <set>
#include <string>

namespace eccdb {

class DesignStore;
class LibraryStore;

struct VerilogExportOptions
{
  std::set<std::string, std::less<>> exclude_cell_names;
  bool include_pg_nets = false;
};

class VerilogNetlistExporter
{
 public:
  static void write(std::ostream& output, const DesignStore& design, const LibraryStore& library, const VerilogExportOptions& options = {});
  // Paths ending in .gz are written as gzip-compressed Verilog.
  static void write(const std::filesystem::path& path, const DesignStore& design, const LibraryStore& library,
                    const VerilogExportOptions& options = {});
};

}  // namespace eccdb
