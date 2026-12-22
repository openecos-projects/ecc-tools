// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#pragma once

#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "database/DatabaseConfig.h"
#include "import/verilog/VerilogNetlistImportService.h"

namespace eccdb {

class DatabaseContext;
class ChipSession;

struct ImportDiagnostic
{
  std::string source;
  std::string statement;
  std::size_t occurrence_count = 0;
};

// Owns the native technology, library and design stores and their shared
// service context. Read native objects through the stores; coordinate business
// mutations through services. This container does not define another object
// model or delegate per-object CRUD.
class Database
{
 public:
  [[nodiscard]] static Database open(const Config& config);
  [[nodiscard]] static bool supportsLefDef() noexcept;

  ~Database();
  Database(const Database&) = delete;
  Database& operator=(const Database&) = delete;
  Database(Database&&) noexcept;
  Database& operator=(Database&&) noexcept;

  [[nodiscard]] const std::vector<ImportDiagnostic>& diagnostics() const noexcept;
  // Import a structural (post-synthesis) Verilog netlist into the already
  // loaded EccDB library/design.  LEF must be loaded first so cell masters
  // and their terms can materialize instance terminals.
  [[nodiscard]] VerilogNetlistImportResult importVerilog(const std::filesystem::path& file,
                                                         std::string_view top_module = {});
  void writeDef(const std::filesystem::path& file) const;
  void writeBinary(const BinaryFiles& files) const;
  static void writeBinary(const ChipSession& session, const BinaryFiles& files);
  [[nodiscard]] std::unique_ptr<ChipSession> takeSession() &&;
  // Borrowed services follow the owned state through moves. Move assignment
  // destroys the target's previous state and invalidates its previous borrows.
  [[nodiscard]] DatabaseContext& context() const;

 private:
  Database(std::unique_ptr<ChipSession> session, std::vector<ImportDiagnostic> diagnostics) noexcept;
  [[nodiscard]] ChipSession& session() const;

  std::unique_ptr<ChipSession> _session;
  std::vector<ImportDiagnostic> _diagnostics;
};

}  // namespace eccdb
