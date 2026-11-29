// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <array>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>

#include "binary/v3/BinaryV3Archive.h"
#include "eccdb_db.h"

namespace eccdb::c_api {

struct Error
{
  eccdb_status_t status;
  const char* message;
};

struct SchemaError : std::runtime_error
{
  using std::runtime_error::runtime_error;
};

inline void require(bool condition, const char* message, eccdb_status_t status = ECCDB_ERR_INVALID_ARGUMENT)
{
  if (!condition)
    throw Error{status, message};
}

inline void found(bool condition, const char* message)
{
  require(condition, message, ECCDB_ERR_NOT_FOUND);
}

void setError(const char* message) noexcept;
uint64_t nextToken();

template <typename Action>
eccdb_status_t guarded(Action action, eccdb_status_t failure = ECCDB_ERR_INTERNAL) noexcept
{
  setError("");
  try {
    action();
    return ECCDB_OK;
  } catch (const Error& error) {
    setError(error.message);
    return error.status;
  } catch (const SchemaError& error) {
    setError(error.what());
    return ECCDB_ERR_SCHEMA_MISMATCH;
  } catch (const std::invalid_argument& error) {
    setError(error.what());
    return ECCDB_ERR_INVALID_ARGUMENT;
  } catch (const std::out_of_range& error) {
    setError(error.what());
    return ECCDB_ERR_NOT_FOUND;
  } catch (const std::bad_alloc&) {
    setError("allocation failed");
    return ECCDB_ERR_INTERNAL;
  } catch (const std::exception& error) {
    setError(error.what());
    return failure;
  } catch (...) {
    setError("unknown native exception");
    return ECCDB_ERR_INTERNAL;
  }
}

template <class Handle, class State>
class Handles
{
 public:
  static Handle* insert(std::shared_ptr<State> state)
  {
    auto* key = reinterpret_cast<Handle*>(static_cast<uintptr_t>(nextToken()));
    std::lock_guard lock(mutex);
    entries.emplace(key, std::move(state));
    return key;
  }

  static std::shared_ptr<State> get(const Handle* key)
  {
    std::lock_guard lock(mutex);
    const auto it = entries.find(key);
    require(it != entries.end(), "invalid or closed handle", ECCDB_ERR_INVALID_DB_HANDLE);
    return it->second;
  }

  static void erase(const Handle* key)
  {
    std::lock_guard lock(mutex);
    entries.erase(key);
  }

 private:
  static inline std::mutex mutex;
  static inline std::unordered_map<const Handle*, std::shared_ptr<State>> entries;
};

class IdCatalog
{
 public:
  uint64_t publish(uint64_t native_id);
  uint64_t resolve(uint64_t token) const;
  void erase(uint64_t token);

 private:
  std::unordered_map<uint64_t, uint64_t> by_native;
  std::unordered_map<uint64_t, uint64_t> by_token;
};

struct Names
{
  std::unordered_map<std::string, uint64_t> instances, nets;
  uint32_t block_terms = 0;

  uint64_t instance(std::string_view name) const;
  uint64_t net(std::string_view name) const;
};

struct FirstFrame
{
  struct Layer
  {
    binary_v3::TechLayerPod record;
    std::string name;
  };

  std::vector<Layer> layers;
  std::vector<binary_v3::OverviewTilePod> tiles;
  int64_t base_tile_size = 0;
  std::unique_ptr<ChipSession> packs;
};

struct PartialLoad
{
  std::unique_ptr<binary_v3::BinaryV3Reader> reader;
  binary_v3::BinaryDependencies dependencies;
  binary_v3::DesignGlobalPod global{};
  std::string name;
  std::optional<Names> netlist;
  std::optional<FirstFrame> viewer;
};

PartialLoad loadPartial(std::unique_ptr<binary_v3::BinaryV3Reader> reader, binary_v3::BinaryDependencies dependencies,
                        binary_v3::BinaryLoadMask mask);

struct Snapshot
{
  std::unique_ptr<ChipSession> chip;
  IdCatalog instances, nets;
};

struct Db
{
  std::mutex mutex;
  uint64_t cookie = nextToken();
  uint64_t revision = 1;
  std::unique_ptr<ChipSession> session;
  std::optional<PartialLoad> partial;
  IdCatalog instances, nets;
  const eccdb_tx_t* transaction = nullptr;
  std::thread::id owner;
  std::optional<Snapshot> rollback;
  std::vector<eccdb_edit_session_t*> edits;

  ChipSession& chip();
  const ChipSession& readPacks();
  const Names* partialNetlist() const;
  const FirstFrame* firstFrame() const;
  Snapshot snapshot();
  void restore(Snapshot&& snapshot);
  void checkAccess() const;
};

using Databases = Handles<eccdb_db_t, Db>;
using Transactions = Handles<eccdb_tx_t, Db>;

template <typename Action>
eccdb_status_t withDb(const eccdb_db_t* key, Action action, eccdb_status_t failure = ECCDB_ERR_INTERNAL) noexcept
{
  return guarded(
      [&] {
        auto db = Databases::get(key);
        std::lock_guard lock(db->mutex);
        db->checkAccess();
        action(*db);
      },
      failure);
}

template <typename T>
T& output(T* value)
{
  require(value != nullptr, "output pointer is null");
  return *value;
}

template <typename T>
uint32_t count32(T value)
{
  require(std::in_range<uint32_t>(value), "result exceeds 32-bit count", ECCDB_ERR_INTERNAL);
  return static_cast<uint32_t>(value);
}

inline eccdb_str_view_t view(std::string_view s)
{
  return {s.data(), count32(s.size())};
}

inline std::string_view text(eccdb_str_view_t s)
{
  require(s.data || s.len == 0, "string data is null");
  return {s.data ? s.data : "", s.len};
}

inline std::string_view name(eccdb_str_view_t s)
{
  const auto result = text(s);
  require(!result.empty() && result.find('\0') == std::string_view::npos, "invalid name");
  return result;
}

inline uint64_t checkedCookie(const Db& db, auto id)
{
  require(id.db_cookie == db.cookie, "ID belongs to another database", ECCDB_ERR_INVALID_DB_HANDLE);
  return id.raw;
}

template <typename Id>
Id nativeId(uint64_t raw)
{
  using Packed = decltype(Id{}.packed());
  found(std::in_range<Packed>(raw), "ID is out of range");
  return Id{static_cast<decltype(Id{}.entity())>(raw)};
}

inline Rect rect(eccdb_rect_t r)
{
  const Rect result{r.ll_x, r.ll_y, r.ur_x, r.ur_y};
  require(result.isValid(), "invalid rectangle");
  return result;
}

inline eccdb_rect_t rect(Rect r)
{
  return {r.ll_x, r.ll_y, r.ur_x, r.ur_y};
}
inline eccdb_point_t point(Point p)
{
  return {p.x, p.y};
}
inline Point point(eccdb_point_t p)
{
  return {p.x, p.y};
}

DesignInstanceId instanceId(Db& db, uint64_t token);
DesignNetId netId(Db& db, uint64_t token);
LibraryCellMasterId masterId(Db& db, eccdb_master_id_t id);
void validateLayer(Db& db, eccdb_layer_id_t id);
void closeEdits(Db& db);

}  // namespace eccdb::c_api
