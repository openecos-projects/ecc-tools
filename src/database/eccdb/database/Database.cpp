// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include "database/Database.h"

#include <stdexcept>
#include <string_view>
#include <utility>

#include "binary/BinaryDatabaseExporter.h"
#include "binary/BinaryDatabaseImporter.h"
#include "context/DatabaseContext.h"
#include "def/DefDesignExporter.h"
#include "session/ChipSession.h"

#if ECCDB_HAS_VERILOG
#include "import/verilog/VerilogNetlistImportService.h"
#endif

#if ECCDB_HAS_LEF_DEF
#include "def/DefDesignImporter.h"
#include "lef/LefCombinedImporter.h"
#endif

namespace eccdb {
namespace {

void requirePath(const std::filesystem::path& path, std::string_view field)
{
  if (path.empty()) {
    throw std::invalid_argument(std::string(field) + " path must not be empty");
  }
}

void validateBinaryFiles(const BinaryFiles& files)
{
  requirePath(files.technology, "technology binary");
  requirePath(files.library, "library binary");
  requirePath(files.design, "design binary");

  const auto technology = files.technology.lexically_normal();
  const auto library = files.library.lexically_normal();
  const auto design = files.design.lexically_normal();
  if (technology == library || technology == design || library == design) {
    throw std::invalid_argument("technology, library and design binaries must use distinct paths");
  }
}

}  // namespace

Database::Database(std::unique_ptr<ChipSession> session, std::vector<ImportDiagnostic> diagnostics) noexcept
    : _session(std::move(session)), _diagnostics(std::move(diagnostics))
{
}

Database::~Database() = default;
Database::Database(Database&&) noexcept = default;
Database& Database::operator=(Database&&) noexcept = default;

Database Database::open(const Config& config)
{
  auto session = std::make_unique<ChipSession>();
  std::vector<ImportDiagnostic> diagnostics;

#if ECCDB_HAS_LEF_DEF
  const auto load_lefs = [&](const auto& paths) {
    LefCombinedImporter import(session->technology(), session->library());
    import.import(paths);
    for (const auto& diagnostic : import.diagnostics()) {
      diagnostics.push_back({.source = "LEF", .statement = diagnostic.statement,
                             .occurrence_count = diagnostic.occurrence_count});
    }
  };
#endif

  if (const auto* binary = std::get_if<BinaryInput>(&config.input)) {
    if (config.binary_cache) {
      throw std::invalid_argument("binary_cache is only valid with LEF/DEF input");
    }
    validateBinaryFiles(binary->files);
    BinaryDatabaseImporter::restore(binary->files, *session);
  } else if (const auto* lef_verilog = std::get_if<LefVerilogInput>(&config.input)) {
    if (lef_verilog->lef_files.empty()) {
      throw std::invalid_argument("LEF/Verilog input requires at least one LEF file");
    }
    for (const auto& lef : lef_verilog->lef_files) {
      requirePath(lef, "LEF");
    }
    requirePath(lef_verilog->verilog_file, "Verilog");

#if ECCDB_HAS_LEF_DEF
    load_lefs(lef_verilog->lef_files);
#else
    throw std::runtime_error(
        "this EccDB build has no LEF parser support; configure with ECCDB_STANDALONE_LEF_DEF=ON");
#endif
  } else {
    const auto& lef_def = std::get<LefDefInput>(config.input);
    if (lef_def.lef_files.empty()) {
      throw std::invalid_argument("LEF/DEF input requires at least one LEF file");
    }
    for (const auto& lef : lef_def.lef_files) {
      requirePath(lef, "LEF");
    }
    requirePath(lef_def.def_file, "DEF");

#if ECCDB_HAS_LEF_DEF
    load_lefs(lef_def.lef_files);
    DefDesignImporter design_importer(session->design());
    design_importer.import(lef_def.def_file);
    for (const auto& diagnostic : design_importer.diagnostics()) {
      if (diagnostic.stored_in_def_extensions) continue;
      diagnostics.push_back(ImportDiagnostic{.source = "DEF",
                                            .statement = diagnostic.statement,
                                            .occurrence_count = diagnostic.occurrence_count});
    }
#else
    throw std::runtime_error(
        "this EccDB build has no LEF/DEF parser support; configure with ECCDB_STANDALONE_LEF_DEF=ON");
#endif
  }

  Database database{std::move(session), std::move(diagnostics)};
  if (const auto* lef_verilog = std::get_if<LefVerilogInput>(&config.input)) {
    static_cast<void>(database.importVerilog(lef_verilog->verilog_file, lef_verilog->top_module));
  }
  if (config.binary_cache) {
    database.writeBinary(*config.binary_cache);
  }
  return database;
}

bool Database::supportsLefDef() noexcept
{
#if ECCDB_HAS_LEF_DEF
  return true;
#else
  return false;
#endif
}

ChipSession& Database::session() const
{
  if (!_session) {
    throw std::logic_error("operation on a moved-from EccDB Database");
  }
  return *_session;
}

std::unique_ptr<ChipSession> Database::takeSession() &&
{
  static_cast<void>(session());
  return std::move(_session);
}

DatabaseContext& Database::context() const
{
  return session().context();
}

const std::vector<ImportDiagnostic>& Database::diagnostics() const noexcept
{
  static const std::vector<ImportDiagnostic> empty;
  return _session ? _diagnostics : empty;
}

VerilogNetlistImportResult Database::importVerilog(const std::filesystem::path& file,
                                                   std::string_view top_module)
{
#if ECCDB_HAS_VERILOG
  auto result = VerilogNetlistImportService(context()).import(file, top_module);
  if (result.hierarchy) session().hierarchy() = *result.hierarchy;
  return result;
#else
  static_cast<void>(file);
  static_cast<void>(top_module);
  throw std::runtime_error("this EccDB build has no Verilog parser support");
#endif
}

void Database::writeDef(const std::filesystem::path& file) const
{
  requirePath(file, "DEF output");
  DefDesignExporter(session().design()).write(file);
}

void Database::writeBinary(const BinaryFiles& files) const
{
  writeBinary(session(), files);
}

void Database::writeBinary(const ChipSession& session, const BinaryFiles& files)
{
  validateBinaryFiles(files);
  BinaryDatabaseExporter::saveTech(files.technology, session.technology());
  BinaryDatabaseExporter::saveLibrary(files.library, session.library());
  BinaryDatabaseExporter::saveDesign(files.design, session.design());
}

}  // namespace eccdb
