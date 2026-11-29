// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <eccdb_c/eccdb_db.h>
#include <eccdb_c/eccdb_design.h>
#include <eccdb_c/eccdb_geometry.h>
#include <eccdb_c/eccdb_packs.h>
#include <eccdb_c/eccdb_tech_lib.h>

#include <atomic>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "Error.hpp"
#include "Views.hpp"

namespace eccdb::sdk {

// Complete or destroy a transaction on the thread that began it. The
// database must outlive its transactions, edit sessions and domain views.
class Transaction
{
 public:
  void commit()
  {
    checkStatus(eccdb_tx_commit(_transaction.get()));
    _transaction.release();
  }

  void rollback()
  {
    checkStatus(eccdb_tx_rollback(_transaction.get()));
    _transaction.release();
  }

 private:
  friend class Database;
  explicit Transaction(eccdb_tx_t* transaction) noexcept : _transaction(transaction) {}

  detail::UniqueHandle<eccdb_tx_t, eccdb_tx_rollback> _transaction;
};

class EditSession
{
 public:
  void moveInstance(InstanceId id, std::int32_t dx, std::int32_t dy)
  {
    checkStatus(eccdb_edit_move_instance(_session.get(), id.abi(), dx, dy));
  }

  [[nodiscard]] DeltaEvents commit()
  {
    std::uint32_t count{};
    const eccdb_delta_event_t* events{};
    checkStatus(eccdb_edit_session_commit(_session.get(), &count, &events));
    _session.release();
    return DeltaEvents(events, count);
  }

  void abort()
  {
    checkStatus(eccdb_edit_session_abort(_session.get()));
    _session.release();
  }

 private:
  friend class Database;
  explicit EditSession(eccdb_edit_session_t* session) noexcept : _session(session) {}

  detail::UniqueHandle<eccdb_edit_session_t, eccdb_edit_session_abort> _session;
};

class TechView
{
 public:
  [[nodiscard]] std::uint32_t layerCount() const { return detail::read<std::uint32_t>(eccdb_tech_layer_count, _db); }

  [[nodiscard]] TechLayerInfo layerAt(std::uint32_t index) const
  {
    return layerInfo(detail::read<eccdb_tech_layer_info_t>(eccdb_tech_layer_at, _db, index));
  }

  [[nodiscard]] TechLayerInfo layerByName(std::string_view name) const
  {
    return layerInfo(detail::read<eccdb_tech_layer_info_t>(eccdb_tech_layer_by_name, _db, detail::abiString(name)));
  }

  [[nodiscard]] std::uint32_t viaMasterCount() const { return detail::read<std::uint32_t>(eccdb_tech_via_master_count, _db); }

  struct ViaMasterInfo
  {
    ViaId id;
    std::string_view name;
    Rect bounds;
    double resistance;
    std::uint32_t flags;
    bool generated;
  };

  [[nodiscard]] ViaMasterInfo viaMasterAt(std::uint32_t index) const
  {
    const auto info = detail::read<eccdb_via_master_info_t>(eccdb_tech_via_master_at, _db, index);
    return {ViaId(info.id), detail::stringView(info.name), info.bounds, info.resistance, info.flags, info.generated != 0};
  }

 private:
  friend class Database;
  explicit TechView(const eccdb_db_t* db) noexcept : _db(db) {}

  static TechLayerInfo layerInfo(const eccdb_tech_layer_info_t& info)
  {
    return {LayerId(info.id), detail::stringView(info.name), info.order, info.flags, info.kind, info.direction, info.width, info.pitch_x,
            info.pitch_y};
  }

  const eccdb_db_t* _db;
};

class LibraryView
{
 public:
  [[nodiscard]] std::uint32_t cellMasterCount() const { return detail::read<std::uint32_t>(eccdb_lib_cell_master_count, _db); }

  [[nodiscard]] CellMasterInfo cellMasterAt(std::uint32_t index) const
  {
    return masterInfo(detail::read<eccdb_cell_master_info_t>(eccdb_lib_cell_master_at, _db, index));
  }

  [[nodiscard]] CellMasterInfo cellMasterByName(std::string_view name) const
  {
    return masterInfo(detail::read<eccdb_cell_master_info_t>(eccdb_lib_cell_master_by_name, _db, detail::abiString(name)));
  }

  [[nodiscard]] std::uint32_t masterTermCount(MasterId id) const
  {
    return detail::read<std::uint32_t>(eccdb_lib_master_term_count, _db, id.abi());
  }

  struct MasterTermInfo
  {
    std::string_view name;
    std::uint32_t portCount;
    std::uint8_t direction, use, shape;
  };

  [[nodiscard]] MasterTermInfo masterTermAt(MasterId id, std::uint32_t index) const
  {
    const auto info = detail::read<eccdb_master_term_info_t>(eccdb_lib_master_term_at, _db, id.abi(), index);
    return {detail::stringView(info.name), info.port_count, info.direction, info.use, info.shape};
  }

  [[nodiscard]] std::uint32_t siteCount() const { return detail::read<std::uint32_t>(eccdb_lib_site_count, _db); }

  struct SiteInfo
  {
    std::string_view name;
    std::int32_t width, height;
    std::uint8_t siteClass;
  };

  [[nodiscard]] SiteInfo siteAt(std::uint32_t index) const
  {
    const auto info = detail::read<eccdb_site_info_t>(eccdb_lib_site_at, _db, index);
    return {detail::stringView(info.name), info.width, info.height, info.site_class};
  }

 private:
  friend class Database;
  explicit LibraryView(const eccdb_db_t* db) noexcept : _db(db) {}

  static CellMasterInfo masterInfo(const eccdb_cell_master_info_t& info)
  {
    return {MasterId(info.id), detail::stringView(info.name), info.width, info.height, info.origin_x, info.origin_y, info.type};
  }

  const eccdb_db_t* _db;
};

class DesignEditor
{
 public:
  [[nodiscard]] Rect dieBounds() const { return detail::read<Rect>(eccdb_die_bounds, _db); }
  [[nodiscard]] Rect coreBounds() const { return detail::read<Rect>(eccdb_core_bounds, _db); }
  [[nodiscard]] std::uint32_t rowCount() const { return detail::read<std::uint32_t>(eccdb_row_count, _db); }

  struct RowInfo
  {
    std::string_view name, siteName;
    Point origin;
    Rect bounds;
    Orientation orient;
  };

  [[nodiscard]] RowInfo rowAt(std::uint32_t index) const
  {
    const auto info = detail::read<eccdb_row_info_t>(eccdb_row_at, _db, index);
    return {detail::stringView(info.name), detail::stringView(info.site_name), info.origin, info.bounds, info.orient};
  }

  [[nodiscard]] std::uint32_t instanceCount() const { return detail::read<std::uint32_t>(eccdb_instance_count, _db); }
  [[nodiscard]] std::uint32_t netCount() const { return detail::read<std::uint32_t>(eccdb_net_count, _db); }
  [[nodiscard]] std::uint32_t blockTermCount() const { return detail::read<std::uint32_t>(eccdb_block_term_count, _db); }
  [[nodiscard]] std::uint64_t wireCount() const { return detail::read<std::uint64_t>(eccdb_wire_count, _db); }

  [[nodiscard]] InstanceId findInstance(std::string_view name) const
  {
    return InstanceId(detail::read<eccdb_instance_id_t>(eccdb_find_instance, _db, detail::abiString(name)));
  }

  [[nodiscard]] InstanceInfo getInstance(InstanceId id) const
  {
    const auto info = detail::read<eccdb_instance_info_t>(eccdb_get_instance, _db, id.abi());
    return {InstanceId(info.id), MasterId(info.master), detail::stringView(info.name), info.origin, info.orient, info.status};
  }

  InstanceId createInstance(std::string_view name, MasterId master)
  {
    return InstanceId(detail::read<eccdb_instance_id_t>(eccdb_create_instance, _db, detail::abiString(name), master.abi()));
  }

  void placeInstance(InstanceId id, Point origin, Orientation orient, PlacementStatus status)
  {
    checkStatus(eccdb_place_instance(_db, id.abi(), origin, orient, status));
  }

  void destroyInstance(InstanceId id) { checkStatus(eccdb_destroy_instance(_db, id.abi())); }

  [[nodiscard]] NetId findNet(std::string_view name) const
  {
    return NetId(detail::read<eccdb_net_id_t>(eccdb_find_net, _db, detail::abiString(name)));
  }

  NetId createNet(std::string_view name, bool special = false)
  {
    return NetId(detail::read<eccdb_net_id_t>(eccdb_create_net, _db, detail::abiString(name), static_cast<std::uint8_t>(special)));
  }

  void destroyNet(NetId id) { checkStatus(eccdb_destroy_net(_db, id.abi())); }

  void connectPin(InstanceId instance, std::string_view pin, NetId net)
  {
    checkStatus(eccdb_connect_pin(_db, instance.abi(), detail::abiString(pin), net.abi()));
  }

  void disconnectPin(InstanceId instance, std::string_view pin)
  {
    checkStatus(eccdb_disconnect_pin(_db, instance.abi(), detail::abiString(pin)));
  }

 private:
  friend class Database;
  explicit DesignEditor(eccdb_db_t* db) noexcept : _db(db) {}

  eccdb_db_t* _db;
};

template <class Id>
struct QueryResult
{
  std::vector<Id> ids;
  bool truncated;
};

class GeometryView
{
 public:
  [[nodiscard]] QueryResult<ShapeId> queryLayerShapes(LayerId layer, Rect bounds, std::uint32_t capacity) const
  {
    return query<ShapeId, eccdb_shape_id_t>(capacity, [&](auto* ids, auto* count, auto* truncated) {
      return eccdb_query_layer_shapes(_db, layer.abi(), bounds, capacity, ids, count, truncated);
    });
  }

  [[nodiscard]] std::vector<ShapeId> queryLayerSample(LayerId layer, Rect bounds, std::uint32_t maxCandidates, std::uint32_t capacity) const
  {
    return query<ShapeId, eccdb_shape_id_t>(
               capacity, [&](auto* ids, auto* count,
                             auto*) { return eccdb_query_layer_sample(_db, layer.abi(), bounds, maxCandidates, capacity, ids, count); })
        .ids;
  }

  [[nodiscard]] QueryResult<ShapeId> queryLayerPrefix(LayerId layer, Rect bounds, std::uint32_t budget,
                                                      const std::atomic<std::int32_t>& cancel) const
  {
    return queryLayerPrefix(layer, bounds, budget, cancel, budget);
  }

  [[nodiscard]] QueryResult<ShapeId> queryLayerPrefix(LayerId layer, Rect bounds, std::uint32_t budget,
                                                      const std::atomic<std::int32_t>& cancel, std::uint32_t capacity) const
  {
    // The C ABI polls a lock-free int32_t with the compiler's atomic load.
    // Interop requires an atomic<int32_t> backed by one aligned int32_t at
    // offset zero, as on the supported GNU toolchain.
    static_assert(std::atomic<std::int32_t>::is_always_lock_free);
    static_assert(sizeof(cancel) == sizeof(eccdb_cancel_flag_t));
    static_assert(alignof(std::atomic<std::int32_t>) == alignof(eccdb_cancel_flag_t));
    const auto* flag = reinterpret_cast<const eccdb_cancel_flag_t*>(&cancel);
    return query<ShapeId, eccdb_shape_id_t>(capacity, [&](auto* ids, auto* count, auto* truncated) {
      return eccdb_query_layer_prefix(_db, layer.abi(), bounds, budget, flag, capacity, ids, count, truncated);
    });
  }

  [[nodiscard]] QueryResult<InstanceId> queryInstancesInRect(Rect bounds, std::uint32_t capacity) const
  {
    return query<InstanceId, eccdb_instance_id_t>(capacity, [&](auto* ids, auto* count, auto* truncated) {
      return eccdb_query_instances_in_rect(_db, bounds, capacity, ids, count, truncated);
    });
  }

  [[nodiscard]] std::optional<ShapeId> hitTestPoint(Point point, std::int32_t radius) const
  {
    eccdb_shape_id_t id{};
    const auto status = eccdb_hit_test_point(_db, point, radius, &id);
    if (status == ECCDB_ERR_NOT_FOUND) {
      return std::nullopt;
    }
    checkStatus(status);
    return ShapeId(id);
  }

  [[nodiscard]] GeometryPayloadBatch exportGeometryPayloadBatch(LayerId layer, Rect bounds) const
  {
    eccdb_geom_payload_batch_t* handle{};
    eccdb_geom_payload_view_t view{};
    checkStatus(eccdb_export_geom_payload_batch(_db, layer.abi(), bounds, &handle, &view));
    return GeometryPayloadBatch(handle, view);
  }

  [[nodiscard]] OverviewBatch exportOverviewBatch(std::uint8_t lod, LayerId layer, Rect bounds) const
  {
    eccdb_overview_batch_t* handle{};
    eccdb_overview_view_t view{};
    checkStatus(eccdb_export_overview_batch(_db, lod, layer.abi(), bounds, &handle, &view));
    return OverviewBatch(handle, view);
  }

 private:
  friend class Database;
  explicit GeometryView(const eccdb_db_t* db) noexcept : _db(db) {}

  template <class Id, class AbiId, class Query>
  static QueryResult<Id> query(std::uint32_t capacity, Query run)
  {
    std::vector<AbiId> buffer(capacity);
    std::uint32_t count{};
    std::uint8_t truncated{};
    checkStatus(run(buffer.data(), &count, &truncated));
    QueryResult<Id> result{{}, truncated != 0};
    result.ids.reserve(count);
    for (auto id : std::span(buffer).first(count)) {
      result.ids.emplace_back(id);
    }
    return result;
  }

  const eccdb_db_t* _db;
};

class PacksEditor
{
 public:
  [[nodiscard]] std::uint32_t drcCount() const { return detail::read<std::uint32_t>(eccdb_drc_pack_count, _db); }

  [[nodiscard]] DrcViolation drcViolation(std::uint32_t index) const
  {
    const auto row = detail::read<eccdb_drc_violation_t>(eccdb_drc_pack_get, _db, index);
    return {row.bounds,        detail::stringView(row.type), detail::stringView(row.layer), {row.net_indices, row.net_count},
            row.required_size, row.is_routing != 0};
  }

  void addDrcViolation(const DrcViolation& violation)
  {
    const eccdb_drc_violation_t row{violation.bounds,
                                    detail::abiString(violation.type),
                                    detail::abiString(violation.layer),
                                    violation.netIndices.data(),
                                    detail::abiCount(violation.netIndices.size()),
                                    violation.requiredSize,
                                    static_cast<std::uint8_t>(violation.isRouting)};
    checkStatus(eccdb_drc_pack_add_violation(_db, &row));
  }

  void clearDrc() { checkStatus(eccdb_drc_pack_clear(_db)); }

  [[nodiscard]] ClockTreeSummary clockTreeSummary() const { return detail::read<ClockTreeSummary>(eccdb_clock_tree_pack_summary, _db); }

  void clearClockTree() { checkStatus(eccdb_clock_tree_pack_clear(_db)); }

 private:
  friend class Database;
  explicit PacksEditor(eccdb_db_t* db) noexcept : _db(db) {}

  eccdb_db_t* _db;
};

}  // namespace eccdb::sdk
