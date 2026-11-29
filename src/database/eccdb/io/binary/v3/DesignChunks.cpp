// SPDX-License-Identifier: MulanPSL-2.0

#include "binary/v3/Projection.h"

#include <algorithm>
#include <numeric>

#include "design/DesignStore.h"
#include "design/hierarchy/DesignHierarchyStorage.h"

namespace eccdb::binary_v3::detail {
namespace {

using enum BinaryV3ChunkType;

uint64_t interleave(uint32_t coordinate)
{
  uint64_t bits = coordinate ^ 0x80000000u;
  bits = (bits | bits << 16) & 0x0000ffff0000ffffull;
  bits = (bits | bits << 8) & 0x00ff00ff00ff00ffull;
  bits = (bits | bits << 4) & 0x0f0f0f0f0f0f0f0full;
  bits = (bits | bits << 2) & 0x3333333333333333ull;
  return (bits | bits << 1) & 0x5555555555555555ull;
}

Rect blockPinBounds(const DesignGeometryStorage& geometry, const DesignBlockPin& pin)
{
  std::optional<Rect> bbox;
  for (auto shapes : {std::span<const GeometryShapeId>{pin.rectangles}, std::span<const GeometryShapeId>{pin.polygons},
                      std::span<const GeometryShapeId>{pin.vias}}) {
    for (const auto shape : shapes) {
      const auto b = geometry.boundsUncached(shape);
      bbox = bbox ? bbox->united(b) : b;
    }
  }
  return bbox.value_or(Rect{pin.origin.x, pin.origin.y, pin.origin.x, pin.origin.y});
}

}  // namespace

uint64_t morton(int32_t x, int32_t y)
{
  return interleave(x) | (interleave(y) << 1);
}

BinaryV3Chunk encodeInstances(const DesignStore& design, const LibraryIndices& library, DenseIndices& indices,
                              SymbolTable& symbols, std::span<const char> archive)
{
  const auto& registry = design.designRegistry().registry();
  std::vector<InstancePod> rows;
  const auto instances = registry.view<const DesignInstance>();
  rows.reserve(instances.size_hint());
  for (auto [entity, value] : instances.each()) {
    rows.push_back({id64(DesignInstanceId{entity}), symbol(symbols, value.name), indexOf(library.masters, id64(value.master)),
                    value.origin.x, value.origin.y, {value.halo.left, value.halo.bottom, value.halo.right, value.halo.top},
                    static_cast<uint8_t>(value.orientation), static_cast<uint8_t>(value.placement_status),
                    static_cast<uint16_t>(value.flags), 0});
  }
  std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) {
    return std::pair{morton(a.x, a.y), a.id} < std::pair{morton(b.x, b.y), b.id};
  });
  indices.reserve(rows.size());
  for (uint32_t i = 0, size = count32(rows.size()); i < size; ++i) indices.emplace(rows[i].id, i);
  ChunkBuilder builder(sizeof(InstanceTableHeader));
  const InstanceTableHeader header{builder.table(rows), builder.append(archive)};
  return builder.finish(kDesignInstancesPod, sizeof(InstancePod), header);
}

BinaryV3Chunk encodeNetlist(const DesignStore& design, const DesignHierarchyStorage& hierarchy,
                            const LibraryIndices& library, DesignIndices& indices, SymbolTable& symbols,
                            std::span<const char> archive)
{
  const auto& registry = design.designRegistry().registry();
  std::vector<NetPod> nets;
  for (auto [entity, net] : registry.view<const DesignNet>().each()) {
    const auto id = id64(DesignNetId{entity});
    indices.nets.emplace(id, count32(nets.size()));
    nets.push_back({id, symbol(symbols, net.name), static_cast<uint16_t>(net.flags), static_cast<uint8_t>(net.use),
                    static_cast<uint8_t>(registry.all_of<DesignSpecialNet>(entity))});
  }
  std::vector<NetPinPod> pins;
  const auto instance_terms = registry.view<const DesignInstanceTerm>();
  pins.reserve(instance_terms.size_hint());
  const auto netIndex = [&](DesignNetId net) { return indexOf(indices.nets, id64(net)); };
  for (auto [entity, term] : instance_terms.each()) {
    pins.push_back({id64(DesignInstanceTermId{entity}), indexOf(indices.instances, id64(term.instance)),
                    indexOf(library.terms, id64(term.master_term)), netIndex(term.net), netIndex(term.special_net), term.flags, 0});
  }

  DenseIndices term_indices;
  std::vector<BlockTermPod> terms;
  for (auto [entity, term] : registry.view<const DesignBlockTerm>().each()) {
    const auto id = id64(DesignBlockTermId{entity});
    const auto index = count32(terms.size());
    const auto net = netIndex(term.net);
    term_indices.emplace(id, index);
    terms.push_back({id, symbol(symbols, term.name), net, static_cast<uint8_t>(term.direction), static_cast<uint8_t>(term.use),
                     static_cast<uint16_t>(term.flags), 0});
    pins.push_back({id, kNoIndex, index, net, netIndex(term.special_net), term.flags, 0});
  }
  std::vector<BlockPinPod> block_pins;
  for (auto [entity, pin] : registry.view<const DesignBlockPin>().each()) {
    const auto id = id64(DesignBlockPinId{entity});
    indices.block_pins.emplace(id, count32(block_pins.size()));
    block_pins.push_back({id, indexOf(term_indices, id64(pin.term)), static_cast<uint8_t>(pin.orientation),
                          static_cast<uint8_t>(pin.placement_status), static_cast<uint16_t>(pin.flags),
                          rect(blockPinBounds(design.geometryStorage(), pin)), pin.origin.x, pin.origin.y});
  }

  std::vector<uint32_t> offsets(nets.size() + 1);
  const auto forEachNet = [](const NetPinPod& pin, auto&& visit) {
    if (pin.net_index != kNoIndex) visit(pin.net_index);
    if (pin.special_net_index != kNoIndex && pin.special_net_index != pin.net_index) visit(pin.special_net_index);
  };
  uint64_t total = 0;
  for (const auto& pin : pins) {
    forEachNet(pin, [&](uint32_t net) { ++offsets[net + 1]; ++total; });
  }
  std::vector<uint32_t> pin_indices(count32(total));
  std::partial_sum(offsets.begin(), offsets.end(), offsets.begin());
  auto cursor = offsets;
  for (uint32_t i = 0, size = count32(pins.size()); i < size; ++i) {
    forEachNet(pins[i], [&](uint32_t net) { pin_indices[cursor[net]++] = i; });
  }

  std::vector<BusPod> buses;
  std::vector<uint32_t> bus_bits;
  for (std::size_t i = 0; i < hierarchy.moduleCount(); ++i) {
    for (const auto& bus : hierarchy.module(i).buses) {
      buses.push_back({symbol(symbols, bus.name), bus.left, bus.right, count32(bus_bits.size()),
                       count32(bus.bits.size()), count32(i)});
      for (const auto bit : bus.bits) bus_bits.push_back(count32(bit));
    }
  }

  ChunkBuilder builder(sizeof(NetlistCsrHeader));
  const NetlistCsrHeader header{builder.table(nets), builder.table(terms), builder.table(block_pins), builder.table(pins),
                                builder.table(offsets), builder.table(pin_indices), builder.table(buses),
                                builder.table(bus_bits), builder.append(archive)};
  return builder.finish(kDesignNetlistCsrPod, sizeof(NetPod), header);
}

void restoreInstanceTermFlags(const BinaryV3Chunk& netlist, DesignStore& design)
{
  const ChunkView view(netlist.bytes);
  const auto table = view.at<NetlistCsrHeader>().pins;
  auto& registry = design.designRegistry().registry();
  for (const auto& pin : view.table<NetPinPod>(table)) {
    if (pin.instance_index == kNoIndex || pin.flags == 0) continue;
    const auto entity = static_cast<DesignEntity>(pin.id);
    auto* term = registry.try_get<DesignInstanceTerm>(entity);
    if (!term || id64(DesignInstanceTermId{entity}) != pin.id || pin.flags > UINT16_MAX) {
      throw std::runtime_error("invalid Binary v3 instance terminal flags or identity");
    }
    term->flags = static_cast<uint16_t>(pin.flags);
  }
}

}  // namespace eccdb::binary_v3::detail
