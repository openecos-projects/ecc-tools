// SPDX-License-Identifier: MulanPSL-2.0

#include <fstream>

#include "c_internal.h"
#include "geometry/GeometryQueryService.h"

#if ECCDB_C_HAS_LEF_DEF
#include "def/DefDesignImporter.h"
#include "lef/LefCombinedImporter.h"
#endif
#if ECCDB_C_HAS_VERILOG
#include "import/verilog/VerilogNetlistImportService.h"
#endif

using namespace eccdb;
using namespace eccdb::c_api;

namespace {

void readable(const char* path)
{
  require(path && *path, "input path is empty");
  require(bool(std::ifstream(path)), "cannot open input file", ECCDB_ERR_IO_FAILED);
}

std::unique_ptr<ChipSession> openText(uint32_t count, const char* const* lefs, const char* path, bool verilog, const char* top)
{
  require(count && lefs, "at least one LEF file is required");
  readable(path);
  std::vector<std::filesystem::path> files;
  files.reserve(count);
  for (uint32_t i = 0; i < count; ++i) {
    readable(lefs[i]);
    files.emplace_back(lefs[i]);
  }
#if ECCDB_C_HAS_LEF_DEF
  auto chip = std::make_unique<ChipSession>();
  LefCombinedImporter(chip->technology(), chip->library()).import(files);
  if (!verilog) {
    DefDesignImporter(chip->design()).import(path);
    return chip;
  }
#if ECCDB_C_HAS_VERILOG
  static_cast<void>(VerilogNetlistImportService(chip->context()).import(path, top ? top : ""));
  return chip;
#endif
#endif
  static_cast<void>(verilog);
  static_cast<void>(top);
  throw Error{ECCDB_ERR_IO_FAILED, "requested importer is unavailable in this build"};
}

template <class Open>
eccdb_status_t openDb(eccdb_db_t** out, Open open, eccdb_status_t failure = ECCDB_ERR_IO_FAILED)
{
  if (out)
    *out = nullptr;
  return guarded(
      [&] {
        output(out);
        auto db = std::make_shared<Db>();
        open(*db);
        *out = Databases::insert(std::move(db));
      },
      failure);
}

}  // namespace

ChipSession& Db::chip()
{
  if (!session) {
    try {
      session = binary_v3::BinaryV3Archive::load(*partial->reader, partial->dependencies);
    } catch (const std::runtime_error& error) {
      throw SchemaError(error.what());
    }
    partial.reset();
  }
  return *session;
}

const Names* Db::partialNetlist() const
{
  return partial && partial->netlist ? &*partial->netlist : nullptr;
}

const FirstFrame* Db::firstFrame() const
{
  return partial && partial->viewer ? &*partial->viewer : nullptr;
}

const ChipSession& Db::readPacks()
{
  if (const auto* frame = firstFrame())
    return *frame->packs;
  return chip();
}

void Db::checkAccess() const
{
  require(cookie != 0, "database is closed", ECCDB_ERR_INVALID_DB_HANDLE);
  require(!transaction || owner == std::this_thread::get_id(), "transaction is active on another thread", ECCDB_ERR_CONFLICT);
}

eccdb_status_t eccdb_create_empty(eccdb_db_t** out)
{
  return openDb(
      out, [](Db& db) { db.session = std::make_unique<ChipSession>(); }, ECCDB_ERR_INTERNAL);
}

eccdb_status_t eccdb_open_lef_def(uint32_t count, const char* const* lefs, const char* path, eccdb_db_t** out)
{
  return openDb(out, [&](Db& db) { db.session = openText(count, lefs, path, false, nullptr); });
}

eccdb_status_t eccdb_open_lef_verilog(uint32_t count, const char* const* lefs, const char* path, const char* top, eccdb_db_t** out)
{
  return openDb(out, [&](Db& db) { db.session = openText(count, lefs, path, true, top); });
}

eccdb_status_t eccdb_open_binary_v3(const char* path, eccdb_load_mask_t mask, const char* tech, const char* lib, eccdb_db_t** out)
{
  using namespace binary_v3;
  return openDb(
      out,
      [&](Db& db) {
        require(mask <= ECCDB_LOAD_FULL, "unknown load mask");
        readable(path);
        auto reader = std::make_unique<BinaryV3Reader>(path);
        const auto domain = static_cast<BinaryDomainKind>(reader->header().domain_kind);
        if (domain == BinaryDomainKind::kLib || domain == BinaryDomainKind::kDesign)
          readable(tech);
        if (domain == BinaryDomainKind::kDesign)
          readable(lib);
        BinaryDependencies dependencies{tech ? tech : "", lib ? lib : ""};
        if (mask == ECCDB_LOAD_FULL || domain != BinaryDomainKind::kBundle) {
          db.session = BinaryV3Archive::load(*reader, dependencies);
          return;
        }

        db.partial = loadPartial(std::move(reader), std::move(dependencies), static_cast<BinaryLoadMask>(mask));
      },
      ECCDB_ERR_SCHEMA_MISMATCH);
}

eccdb_status_t eccdb_close(eccdb_db_t* key)
{
  return guarded([&] {
    auto db = Databases::get(key);
    std::lock_guard lock(db->mutex);
    require(db->cookie != 0, "database is closed", ECCDB_ERR_INVALID_DB_HANDLE);
    db->cookie = 0;
    if (db->transaction)
      Transactions::erase(db->transaction);
    closeEdits(*db);
    Databases::erase(key);
  });
}

uint64_t eccdb_revision(const eccdb_db_t* key)
{
  uint64_t revision = 0;
  withDb(key, [&](Db& db) { revision = db.revision; });
  return revision;
}

eccdb_status_t eccdb_prepare_read_views(const eccdb_db_t* key)
{
  return withDb(key, [](Db& db) {
    GeometryQueryService query(db.chip().context());
    query.prepareLayerQueries();
    query.warmupIndex();
    db.chip().design().instanceIndex().prepare();
  });
}

eccdb_status_t eccdb_design_info(const eccdb_db_t* key, eccdb_design_info_t* out)
{
  return withDb(key, [&](Db& db) {
    auto& info = output(out);
    if (db.partial) {
      const auto& global = db.partial->global;
      info = {view(db.partial->name), global.dbu_per_micron, global.instance_count, global.net_count, global.wire_count};
      return;
    }
    const auto& design = db.chip().design();
    const auto& global = design.globalStorage();
    info = {{}, 0, design.netlistStorage().instanceCount(), design.netlistStorage().netCount(), design.routingStorage().wireCount()};
    if (global.hasInfo()) {
      info.name = view(global.info().name);
      info.dbu_per_micron = global.info().database_units_per_micron;
    }
  });
}
