// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <eccdb_c/eccdb_batch.h>
#include <eccdb_c/eccdb_geometry.h>
#include <eccdb_c/eccdb_packs.h>

#include <cstdint>
#include <memory>
#include <span>
#include <string_view>

#include "Ids.hpp"

namespace eccdb::sdk {

using Point = eccdb_point_t;
using Rect = eccdb_rect_t;
using Orientation = eccdb_orient_t;
using PlacementStatus = eccdb_placement_status_t;
using ClockTreeSummary = eccdb_clock_tree_summary_t;

// Strings and spans in these metadata views borrow database storage until the
// next call on that database. Batch spans below are tied to their batch owner.
struct DesignInfo
{
  std::string_view name;
  std::int32_t dbuPerMicron;
  std::uint64_t instanceCount, netCount, wireCount;
};

struct TechLayerInfo
{
  LayerId id;
  std::string_view name;
  std::uint32_t order, flags;
  std::uint8_t kind, direction;
  std::int32_t width, pitchX, pitchY;
};

struct CellMasterInfo
{
  MasterId id;
  std::string_view name;
  std::uint32_t width, height;
  std::int64_t originX, originY;
  std::uint8_t type;
};

struct DrcViolation
{
  Rect bounds;
  std::string_view type, layer;
  std::span<const std::int32_t> netIndices;
  std::int32_t requiredSize;
  bool isRouting;
};

struct InstanceInfo
{
  InstanceId id;
  MasterId master;
  std::string_view name;
  Point origin;
  Orientation orient;
  PlacementStatus status;
};

namespace detail {

template <auto Release>
struct HandleDeleter
{
  template <class Handle>
  void operator()(Handle* handle) const noexcept
  {
    Release(handle);
  }
};

template <class Handle, auto Release>
using UniqueHandle = std::unique_ptr<Handle, HandleDeleter<Release>>;

template <class Handle, class View, auto Release>
class Batch
{
 public:
  Batch() noexcept = default;
  Batch(Handle* handle, View view) noexcept : _handle(handle), _view(view) {}

  void release() noexcept { _handle.reset(); }

 protected:
  [[nodiscard]] const View& view() const noexcept { return _handle ? _view : _empty; }
  [[nodiscard]] Handle* handle() const noexcept { return _handle.get(); }

 private:
  inline static constexpr View _empty{};
  UniqueHandle<Handle, Release> _handle;
  View _view{};
};

}  // namespace detail

// The C ABI stores raw tokens separately from the shared database cookie.
class PlacementView
{
 public:
  [[nodiscard]] std::span<const std::uint64_t> instanceIds() const noexcept { return {_view.instance_ids, size()}; }
  [[nodiscard]] std::span<const std::int32_t> x() const noexcept { return {_view.x, size()}; }
  [[nodiscard]] std::span<const std::int32_t> y() const noexcept { return {_view.y, size()}; }
  [[nodiscard]] std::span<const std::int32_t> width() const noexcept { return {_view.width, size()}; }
  [[nodiscard]] std::span<const std::int32_t> height() const noexcept { return {_view.height, size()}; }
  [[nodiscard]] std::span<const Orientation> orient() const noexcept { return {_view.orient, size()}; }
  [[nodiscard]] std::span<const PlacementStatus> status() const noexcept { return {_view.status, size()}; }
  [[nodiscard]] std::uint32_t size() const noexcept { return _view.count; }
  [[nodiscard]] std::uint64_t revision() const noexcept { return _view.revision; }

  // index must be in [0, size()).
  [[nodiscard]] InstanceId instanceId(std::uint32_t index) const noexcept
  {
    return InstanceId({_view.instance_ids[index], _view.db_cookie});
  }

  explicit PlacementView(eccdb_placement_arrays_view_t view) noexcept : _view(view) {}

 private:
  eccdb_placement_arrays_view_t _view;
};

class PlacementBatch : private detail::Batch<eccdb_placement_batch_t, eccdb_placement_arrays_view_t, eccdb_placement_batch_release>
{
 public:
  using Batch::release;
  PlacementBatch() noexcept = default;

  [[nodiscard]] std::span<const std::uint64_t> instanceIds() const noexcept { return columns().instanceIds(); }
  [[nodiscard]] std::span<const std::int32_t> x() const noexcept { return columns().x(); }
  [[nodiscard]] std::span<const std::int32_t> y() const noexcept { return columns().y(); }
  [[nodiscard]] std::span<const std::int32_t> width() const noexcept { return columns().width(); }
  [[nodiscard]] std::span<const std::int32_t> height() const noexcept { return columns().height(); }
  [[nodiscard]] std::span<const Orientation> orient() const noexcept { return columns().orient(); }
  [[nodiscard]] std::span<const PlacementStatus> status() const noexcept { return columns().status(); }
  [[nodiscard]] std::uint32_t size() const noexcept { return view().count; }
  [[nodiscard]] std::uint64_t revision() const noexcept { return view().revision; }
  [[nodiscard]] InstanceId instanceId(std::uint32_t index) const noexcept { return columns().instanceId(index); }

 private:
  friend class Database;
  using Batch::Batch;
  [[nodiscard]] PlacementView columns() const noexcept { return PlacementView(view()); }
};

class InstanceViewBatch : private detail::Batch<eccdb_instance_view_batch_t, eccdb_instance_view_t, eccdb_instance_view_batch_release>
{
 public:
  using Batch::release;
  InstanceViewBatch() noexcept = default;

  [[nodiscard]] PlacementView placement() const noexcept { return PlacementView(view().placement); }
  [[nodiscard]] std::uint32_t size() const noexcept { return view().placement.count; }
  [[nodiscard]] std::span<const std::uint64_t> masterIds() const noexcept { return {view().master_ids, size()}; }
  [[nodiscard]] std::span<const std::int32_t> nameOffsets() const noexcept
  {
    const auto data = view();
    if (!data.name_offsets) {
      return {};
    }
    return {data.name_offsets, std::size_t(data.placement.count) + 1};
  }
  [[nodiscard]] std::span<const char> names() const noexcept
  {
    const auto offsets = nameOffsets();
    return {view().names, offsets.empty() ? 0 : std::size_t(offsets.back())};
  }

 private:
  friend class Database;
  using Batch::Batch;
};

class GeometryPayloadBatch : private detail::Batch<eccdb_geom_payload_batch_t, eccdb_geom_payload_view_t, eccdb_geom_payload_batch_release>
{
 public:
  using Batch::release;
  GeometryPayloadBatch() noexcept = default;

  [[nodiscard]] std::span<const eccdb_geom_header_t> headers() const noexcept { return {view().headers, view().header_count}; }
  [[nodiscard]] std::span<const eccdb_geom_segment_t> segments() const noexcept { return {view().segments, view().segment_count}; }
  [[nodiscard]] std::span<const eccdb_geom_rectangle_t> rectangles() const noexcept { return {view().rectangles, view().rectangle_count}; }
  [[nodiscard]] std::span<const eccdb_geom_polygon_t> polygons() const noexcept { return {view().polygons, view().polygon_count}; }
  [[nodiscard]] std::span<const Point> polygonPoints() const noexcept { return {view().polygon_points, view().polygon_point_count}; }
  [[nodiscard]] std::span<const eccdb_geom_point_t> points() const noexcept { return {view().points, view().point_count}; }
  [[nodiscard]] std::span<const eccdb_geom_via_t> vias() const noexcept { return {view().vias, view().via_count}; }
  [[nodiscard]] std::uint64_t geometryEpoch() const noexcept { return view().geometry_epoch; }

 private:
  friend class GeometryView;
  using Batch::Batch;
};

class OverviewBatch : private detail::Batch<eccdb_overview_batch_t, eccdb_overview_view_t, eccdb_overview_batch_release>
{
 public:
  using Batch::release;
  OverviewBatch() noexcept = default;

  [[nodiscard]] std::span<const eccdb_overview_tile_t> tiles() const noexcept { return {view().tiles, view().count}; }
  [[nodiscard]] std::uint8_t lod() const noexcept { return view().lod; }
  [[nodiscard]] std::int64_t baseTileSize() const noexcept { return view().base_tile_size; }
  [[nodiscard]] std::uint64_t geometryEpoch() const noexcept { return view().geometry_epoch; }

 private:
  friend class GeometryView;
  using Batch::Batch;
};

class DeltaEvents : private detail::Batch<const eccdb_delta_event_t, std::uint32_t, eccdb_delta_events_release>
{
 public:
  using Batch::release;
  DeltaEvents() noexcept = default;

  [[nodiscard]] std::span<const eccdb_delta_event_t> deltas() const noexcept { return {handle(), view()}; }

 private:
  friend class EditSession;
  using Batch::Batch;
};

}  // namespace eccdb::sdk
