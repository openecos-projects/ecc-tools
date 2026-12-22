// SPDX-License-Identifier: MulanPSL-2.0


#include "c_internal.h"
#include "def/DefDesignExporter.h"
#include "gds/GdsDesignExporter.h"
#include "lef/AbstractLefExporter.h"
#include "tcl/MacroTclExporter.h"
#include "verilog/VerilogNetlistExporter.h"

using namespace eccdb;
using namespace eccdb::c_api;

namespace {

template <class Write>
eccdb_status_t writeFile(const eccdb_db_t* key, const char* path, Write write)
{
  return withDb(
      key,
      [&](Db& db) {
        require(path && *path, "output path is empty");
        write(db.chip(), std::filesystem::path(path));
      },
      ECCDB_ERR_IO_FAILED);
}

}  // namespace

eccdb_status_t eccdb_write_def(const eccdb_db_t* db, const char* path)
{
  return writeFile(db, path, [](const ChipSession& chip, const auto& file) { DefDesignExporter(chip.design()).write(file); });
}

eccdb_status_t eccdb_write_verilog(const eccdb_db_t* db, const char* path)
{
  return writeFile(db, path,
                   [](const ChipSession& chip, const auto& file) { VerilogNetlistExporter::write(file, chip.design(), chip.library()); });
}

eccdb_status_t eccdb_write_gds(const eccdb_db_t* db, const char* path)
{
  return writeFile(db, path, [](const ChipSession& chip, const auto& file) {
    GdsDesignExporter(chip.technology(), chip.library(), chip.design()).write(file);
  });
}

eccdb_status_t eccdb_write_abstract_lef(const eccdb_db_t* db, const char* path)
{
  return writeFile(db, path, [](const ChipSession& chip, const auto& file) {
    AbstractLefExporter::write(file, chip.technology(), chip.library(), chip.design());
  });
}

eccdb_status_t eccdb_write_macro_tcl(const eccdb_db_t* db, const char* path)
{
  return writeFile(db, path,
                   [](const ChipSession& chip, const auto& file) { MacroTclExporter::write(file, chip.design(), chip.library()); });
}

eccdb_status_t eccdb_write_binary_v3(const eccdb_db_t* db, const char* path, eccdb_binary_domain_t domain, eccdb_binary_codec_t codec)
{
  using namespace binary_v3;
  return writeFile(db, path, [&](const ChipSession& chip, const auto& file) {
    require(domain >= ECCDB_DOMAIN_TECH && domain <= ECCDB_DOMAIN_BUNDLE, "unknown binary domain");
    require(codec <= ECCDB_CODEC_ZLIB, "unknown binary codec");
    BinaryV3Archive::save(file, chip, static_cast<BinaryDomainKind>(domain), {static_cast<BinaryCodec>(codec)});
  });
}
