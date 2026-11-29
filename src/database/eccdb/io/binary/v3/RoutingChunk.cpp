// SPDX-License-Identifier: MulanPSL-2.0

#include "binary/v3/ArchiveSection.h"
#include "binary/v3/Projection.h"

#include <algorithm>
#include <cstddef>
#include <tuple>

#include "design/DesignStore.h"

namespace eccdb::binary_v3::detail {
namespace {

#define ECCDB_ROUTE_FIELD(Native, Pod, Field) static_assert(offsetof(Native, Field) == offsetof(Pod, Field))
ECCDB_ROUTE_FIELD(CompactRouteSegment, RouteSegmentPod, layer);
ECCDB_ROUTE_FIELD(CompactRouteSegment, RouteSegmentPod, x0);
ECCDB_ROUTE_FIELD(CompactRouteSegment, RouteSegmentPod, y0);
ECCDB_ROUTE_FIELD(CompactRouteSegment, RouteSegmentPod, x1);
ECCDB_ROUTE_FIELD(CompactRouteSegment, RouteSegmentPod, y1);
ECCDB_ROUTE_FIELD(CompactRouteSegment, RouteSegmentPod, flags);
ECCDB_ROUTE_FIELD(CompactRouteSegment, RouteSegmentPod, cold_index);
ECCDB_ROUTE_FIELD(CompactRouteVia, RouteViaPod, layer);
ECCDB_ROUTE_FIELD(CompactRouteVia, RouteViaPod, exit_layer);
ECCDB_ROUTE_FIELD(CompactRouteVia, RouteViaPod, x);
ECCDB_ROUTE_FIELD(CompactRouteVia, RouteViaPod, y);
ECCDB_ROUTE_FIELD(CompactRouteVia, RouteViaPod, via_def_packed);
ECCDB_ROUTE_FIELD(CompactRouteVia, RouteViaPod, orient);
ECCDB_ROUTE_FIELD(CompactRouteVia, RouteViaPod, flags);
ECCDB_ROUTE_FIELD(CompactRouteVia, RouteViaPod, cold_index);
ECCDB_ROUTE_FIELD(CompactRoutePatch, RoutePatchPod, layer);
ECCDB_ROUTE_FIELD(CompactRoutePatch, RoutePatchPod, flags);
ECCDB_ROUTE_FIELD(CompactRoutePatch, RoutePatchPod, cold_index);
static_assert(offsetof(CompactRoutePatch, rect) == offsetof(RoutePatchPod, bbox));
static_assert(offsetof(Rect, ll_x) == offsetof(RectPod, xl) && offsetof(Rect, ll_y) == offsetof(RectPod, yl)
              && offsetof(Rect, ur_x) == offsetof(RectPod, xh) && offsetof(Rect, ur_y) == offsetof(RectPod, yh));
static_assert(offsetof(DesignWirePoint, position) + offsetof(Point, x) == offsetof(RoutePointPod, x)
              && offsetof(DesignWirePoint, position) + offsetof(Point, y) == offsetof(RoutePointPod, y));
ECCDB_ROUTE_FIELD(DesignWirePoint, RoutePointPod, flags);
ECCDB_ROUTE_FIELD(DesignWirePoint, RoutePointPod, extension);
#undef ECCDB_ROUTE_FIELD

template <typename Pod, typename Native>
void appendRoutes(std::vector<Pod>& target, const std::vector<Native>& source)
{
  static_assert(sizeof(Native) == sizeof(Pod) && alignof(Native) == alignof(Pod)
                && std::has_unique_object_representations_v<Native> && std::has_unique_object_representations_v<Pod>);
  if (source.empty()) return;
  const auto first = target.size();
  target.resize(first + source.size());
  std::memcpy(static_cast<void*>(target.data() + first), source.data(), source.size() * sizeof(Native));
}

template <typename T>
std::vector<T> wireSlice(const ChunkView& view, PodTable table, uint32_t first, uint32_t count)
{
  if (first > table.count || count > table.count - first || table.offset % 8 != 0
      || (table.count && uint64_t{table.count} * table.stride > UINT64_MAX - table.offset)) {
    throw std::runtime_error("invalid Binary v3 wire table slice");
  }
  return view.table<T>({table.offset + uint64_t{first} * table.stride, count, table.stride}, alignof(T));
}

}  // namespace

BinaryV3Chunk encodeRouting(const DesignStore& design, DesignIndices& indices)
{
  const auto& storage = design.routingStorage();
  auto ordered = storage.wires();
  std::vector<std::tuple<uint32_t, uint32_t, DesignWireId>> order_by_net;
  order_by_net.reserve(ordered.size());
  // EnTT component pool order affects the restored wire traversal order.
  // Store that order independently of the wire table's net grouping.
  for (uint32_t i = 0, count = count32(ordered.size()); i < count; ++i) {
    order_by_net.emplace_back(indexOf(indices.nets, id64(storage.wire(ordered[i]).net)), count - i - 1, ordered[i]);
  }
  std::sort(order_by_net.begin(), order_by_net.end(), [](const auto& a, const auto& b) {
    return std::pair{std::get<0>(a), std::get<1>(a)} < std::pair{std::get<0>(b), std::get<1>(b)};
  });

  std::vector<WirePod> wires;
  std::vector<uint32_t> order;
  std::vector<RouteSegmentPod> segments;
  std::vector<RouteViaPod> vias;
  std::vector<RoutePatchPod> patches;
  std::vector<RoutePointPod> points;
  const auto cold = encodeSection([&](BinaryOutputArchive& archive) {
    for (const auto& [net_index, restore_index, id] : order_by_net) {
      const auto& wire = storage.wire(id);
      indices.wires.emplace(id64(id), count32(wires.size()));
      ByteRange extra{};
      if (wire.cold) {
        extra.offset = archive.byteCount();
        archive(*wire.cold);
        extra.size = archive.byteCount() - extra.offset;
      }
      wires.push_back({id64(id), net_index, static_cast<uint32_t>(wire.shield_net),
                       static_cast<uint32_t>(wire.status), count32(order.size()), count32(wire.order.size()),
                       count32(segments.size()), count32(wire.segments.size()), count32(vias.size()), count32(wire.vias.size()),
                       count32(patches.size()), count32(wire.patches.size()), count32(points.size()), count32(wire.lone_points.size()),
                       wire.next_source_path, wire.last_source_path, restore_index, extra});
      order.insert(order.end(), wire.order.begin(), wire.order.end());
      appendRoutes(segments, wire.segments);
      appendRoutes(vias, wire.vias);
      appendRoutes(patches, wire.patches);
      appendRoutes(points, wire.lone_points);
    }
  });
  ChunkBuilder builder(sizeof(CompactRoutingHeader));
  const CompactRoutingHeader header{builder.table(wires), builder.table(order), builder.table(segments), builder.table(vias),
                                    builder.table(patches), builder.table(points), builder.append(cold)};
  return builder.finish(BinaryV3ChunkType::kDesignCompactRouting, sizeof(WirePod), header);
}

void restoreRouting(const BinaryV3Chunk& routing, const BinaryV3Chunk& netlist, DesignStore& design)
{
  const ChunkView view(routing.bytes);
  const auto header = view.at<CompactRoutingHeader>();
  const auto cold = view.slice(header.archive);
  const auto wires = view.table<WirePod>(header.wires);
  std::vector<const WirePod*> restore_order(wires.size());
  for (const auto& wire : wires) {
    if (wire.restore_index >= wires.size() || restore_order[wire.restore_index] != nullptr) {
      throw std::runtime_error("invalid Binary v3 wire restore index");
    }
    restore_order[wire.restore_index] = &wire;
  }
  const ChunkView connectivity(netlist.bytes);
  const auto nets = connectivity.table<NetPod>(connectivity.at<NetlistCsrHeader>().nets);
  auto& registry = design.designRegistry().registry();
  for (const auto* wire_record : restore_order) {
    const auto& row = *wire_record;
    const auto entity = static_cast<DesignEntity>(row.id);
    if (id64(DesignWireId{entity}) != row.id || !registry.valid(entity)
        || registry.all_of<DesignWire>(entity) || row.net_index >= nets.size()
        || row.status > static_cast<uint32_t>(DesignWireStatus::kNoShield)) {
      throw std::runtime_error("invalid Binary v3 wire identity, status or relation");
    }
    DesignWire wire{.net = DesignNetId{static_cast<DesignEntity>(nets[row.net_index].id)},
                    .status = static_cast<DesignWireStatus>(row.status), .shield_net = static_cast<SymbolId>(row.shield_sym),
                    .order = wireSlice<uint32_t>(view, header.order, row.order_first, row.order_count),
                    .segments = wireSlice<CompactRouteSegment>(view, header.segments, row.segment_first, row.segment_count),
                    .vias = wireSlice<CompactRouteVia>(view, header.vias, row.via_first, row.via_count),
                    .patches = wireSlice<CompactRoutePatch>(view, header.patches, row.patch_first, row.patch_count),
                    .lone_points = wireSlice<DesignWirePoint>(view, header.points, row.point_first, row.point_count),
                    .next_source_path = row.next_source_path, .last_source_path = row.last_source_path};
    if (row.cold.size != 0) {
      if (row.cold.offset > cold.size() || row.cold.size > cold.size() - row.cold.offset) {
        throw std::runtime_error("invalid Binary v3 wire cold data range");
      }
      wire.cold = std::make_unique<CompactWireColdData>();
      ArchiveInput input(cold.subspan(row.cold.offset, row.cold.size));
      input.archive(*wire.cold);
      input.finish();
    }
    registry.emplace<DesignWire>(entity, std::move(wire));
  }
}

}  // namespace eccdb::binary_v3::detail
