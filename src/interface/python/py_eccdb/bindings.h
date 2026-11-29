// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2026 Peng Cheng Laboratory

#pragma once

#include <pybind11/pybind11.h>

#include <thread>

#include "binary/v3/BinaryV3Archive.h"
#include "database/Database.h"
#include "geometry/GeometryEditService.h"

namespace python_interface::sdk {

namespace py = pybind11;
namespace v3 = eccdb::binary_v3;

struct PartialDesign
{
  std::unique_ptr<v3::BinaryV3Reader> reader;
  v3::BinaryDependencies dependencies;
  std::vector<v3::BinaryV3Chunk> chunks;
};

class Database : public std::enable_shared_from_this<Database>
{
 public:
  Database() = default;
  explicit Database(std::unique_ptr<eccdb::ChipSession> session) : _session(std::move(session)) {}

  eccdb::ChipSession& session();
  std::shared_ptr<eccdb::ChipSession> sessionHandle()
  {
    session();
    return _session;
  }
  eccdb::DatabaseContext& context() { return session().context(); }
  eccdb::GeometryEditService& editor();
  uint64_t revision() const;
  void changed() { ++_revision; }
  void replace(std::unique_ptr<eccdb::ChipSession> session);
  void begin();
  void finish(bool rollback);
  void abandon() noexcept;
  void checkAccess() const;

  std::optional<PartialDesign> partial;
  std::vector<eccdb::ImportDiagnostic> diagnostics;

 private:
  std::shared_ptr<eccdb::ChipSession> _session;
  std::unique_ptr<eccdb::GeometryEditService> _editor;
  std::shared_ptr<eccdb::ChipSession> _rollback;
  std::thread::id _transaction_owner;
  uint64_t _revision = 0;
};

using DatabaseClass = py::class_<Database, std::shared_ptr<Database>>;

// Resolve the current context on every call so existing Python views follow
// the database after replacement or rollback.
template <typename Service>
struct ServiceView
{
  std::shared_ptr<Database> database;
  Service native() const { return Service(database->context()); }
};

template <typename Service, typename Result, typename... Args>
auto serviceMethod(Result (Service::*member)(Args...) const)
{
  return [member](const ServiceView<Service>& view, Args... args) { return (view.native().*member)(std::forward<Args>(args)...); };
}

template <typename Id, typename Store>
Id checkedId(const Store& store, uint64_t value)
{
  using Entity = decltype(Id{}.entity());
  const Id id{static_cast<Entity>(value)};
  if (id.packed() != value || !store.contains(id)) {
    throw py::key_error("unknown object ID");
  }
  return id;
}

void bindCoreTypes(py::module_& module, DatabaseClass& db);
void bindTechLib(py::module_& module, DatabaseClass& db);
void bindDesignApi(py::module_& module, DatabaseClass& db);
void bindDesignViews(py::module_& module, DatabaseClass& db);
void bindGeometryView(py::module_& module, DatabaseClass& db);
void bindColumnar(py::module_& module, DatabaseClass& db);
void bindPlaceSession(py::module_& module);
void bindTools(py::module_& module, DatabaseClass& db);

eccdb::BinaryFiles legacyFiles(const std::filesystem::path& directory);
void writeLegacy(const eccdb::ChipSession& session, const eccdb::BinaryFiles& files);
std::unique_ptr<eccdb::ChipSession> adoptLegacy(eccdb::Database& db);
const v3::BinaryV3Chunk* findChunk(const Database& db, v3::BinaryV3ChunkType type);
std::string_view archiveSymbol(const Database& db, uint32_t index);
py::dict databaseInfo(Database& db);

}  // namespace python_interface::sdk
