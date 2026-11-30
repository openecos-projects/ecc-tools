// SPDX-License-Identifier: MulanPSL-2.0

#include "binary/v3/Projection.h"

#include <bit>

#include "session/ChipSession.h"
#include "session/ClockTreePack.h"
#include "session/OpaqueDomainPack.h"
#include "session/SignoffDrcPack.h"

namespace eccdb::binary_v3::detail {
namespace {

using enum BinaryV3ChunkType;

BinaryV3Chunk encodeClock(const ClockTreePack& clock)
{
  auto meta = std::bit_cast<ClockTreeMetaRecord>(clock.meta);
  if (meta.schema_version != 1) throw std::runtime_error("unsupported ClockTreePack schema");
  meta.clock_count = count32(clock.clocks.size());
  meta.root_count = count32(clock.roots.size());
  meta.node_count = clock.nodes.size();
  meta.edge_count = clock.edges.size();
  meta.timing_count = clock.timing.size();
  meta.string_size = clock.strings.size();

  ChunkBuilder builder(sizeof(ClockTreeMetaRecord));
  builder.table(clock.clocks);
  builder.table(clock.roots);
  builder.table(clock.nodes);
  builder.table(clock.edges);
  builder.table(clock.timing);
  builder.append(std::span<const char>{clock.strings.data(), clock.strings.size()});
  return builder.finish(kPackClockTreePod, sizeof(ClockTreeMetaRecord), meta, kOptional);
}

std::unique_ptr<ClockTreePack> decodeClock(const BinaryV3Chunk& chunk)
{
  const ChunkView view(chunk.bytes);
  const auto meta = view.at<ClockTreeMetaRecord>();
  if (meta.schema_version != 1) throw std::runtime_error("unsupported Binary v3 clock tree schema");
  auto pack = std::make_unique<ClockTreePack>();
  pack->meta = std::bit_cast<eccdb::ClockTreeMetaRecord>(meta);
  uint64_t offset = sizeof(meta);
  const auto decode = [&]<typename T>(std::vector<T>& rows, uint64_t count) {
    if (count > UINT32_MAX) throw std::runtime_error("invalid Binary v3 clock tree count");
    rows = view.table<T>({offset, static_cast<uint32_t>(count), sizeof(T)});
    offset = align8(offset + count * sizeof(T));
  };
  decode(pack->clocks, meta.clock_count);
  decode(pack->roots, meta.root_count);
  decode(pack->nodes, meta.node_count);
  decode(pack->edges, meta.edge_count);
  decode(pack->timing, meta.timing_count);
  const auto arena = view.slice({offset, meta.string_size});
  if (!arena.empty()) pack->strings.assign(arena.data(), arena.size());
  const auto validate_range = [](uint32_t first, uint32_t count, std::size_t size) {
    if (first > size || count > size - first) {
      throw std::runtime_error("invalid Binary v3 clock tree range");
    }
  };
  const auto validate_string = [&](uint32_t first, uint32_t count) {
    validate_range(first, count, pack->strings.size());
  };
  const auto validate_node = [&](uint32_t node) {
    if (node >= pack->nodes.size()) {
      throw std::runtime_error("invalid Binary v3 clock tree node index");
    }
  };
  validate_string(meta.rc_corner_offset, meta.rc_corner_size);
  validate_string(meta.liberty_corner_offset, meta.liberty_corner_size);
  validate_string(meta.diagnostics_offset, meta.diagnostics_size);
  for (const auto& clock : pack->clocks) {
    validate_string(clock.name_offset, clock.name_size);
    validate_string(clock.diagnostics_offset, clock.diagnostics_size);
    validate_range(clock.node_first, clock.node_count, pack->nodes.size());
    validate_range(clock.edge_first, clock.edge_count, pack->edges.size());
    validate_range(clock.root_node_first, clock.root_node_count, pack->roots.size());
  }
  for (const auto root : pack->roots) {
    validate_node(root);
  }
  for (const auto& node : pack->nodes) {
    validate_string(node.instance_offset, node.instance_size);
    validate_string(node.pin_offset, node.pin_size);
    validate_string(node.master_offset, node.master_size);
  }
  for (const auto& edge : pack->edges) {
    validate_node(edge.from_node);
    validate_node(edge.to_node);
    validate_string(edge.net_offset, edge.net_size);
    validate_string(edge.cell_offset, edge.cell_size);
  }
  for (const auto& timing : pack->timing) {
    validate_node(timing.node_id);
    if (timing.flags & kClockTimingPredecessorValid) {
      validate_node(timing.predecessor_node);
    }
    validate_string(timing.scenario_offset, timing.scenario_size);
  }
  return pack;
}

BinaryV3Chunk encodeDrc(const SignoffDrcPack& pack)
{
  std::vector<DrcViolationPod> violations;
  std::vector<int32_t> indices;
  violations.reserve(pack.violations.size());
  for (const auto& row : pack.violations) {
    violations.push_back({rect(row.bounds), static_cast<uint32_t>(row.type), static_cast<uint32_t>(row.layer),
                          count32(indices.size()), count32(row.net_indices.size()), row.required_size,
                          static_cast<uint32_t>(row.is_routing)});
    indices.insert(indices.end(), row.net_indices.begin(), row.net_indices.end());
  }
  ChunkBuilder builder(sizeof(DrcHeader));
  const DrcHeader header{builder.table(violations), builder.table(indices)};
  return builder.finish(kPackDrcPod, sizeof(DrcViolationPod), header, kOptional);
}

std::unique_ptr<SignoffDrcPack> decodeDrc(const BinaryV3Chunk& chunk, const SymbolTable& symbols)
{
  const ChunkView view(chunk.bytes);
  const auto header = view.at<DrcHeader>();
  const auto indices = view.table<int32_t>(header.net_indices);
  auto pack = std::make_unique<SignoffDrcPack>();
  for (const auto& row : view.table<DrcViolationPod>(header.violations)) {
    const auto type = static_cast<SymbolId>(row.type_sym);
    const auto layer = static_cast<SymbolId>(row.layer_sym);
    if (row.net_first > indices.size() || row.net_count > indices.size() - row.net_first
        || (row.type_sym != 0 && !symbols.valid(type)) || (row.layer_sym != 0 && !symbols.valid(layer))) {
      throw std::runtime_error("invalid Binary v3 DRC index or symbol");
    }
    const auto start = indices.begin() + row.net_first;
    pack->violations.push_back({rect(row.bbox), type, layer, {start, start + row.net_count}, row.required_size,
                                bool(row.flags & 1)});
  }
  return pack;
}

template <typename Pack>
void appendOpaque(std::vector<BinaryV3Chunk>& chunks, const ChipSession& session, BinaryV3ChunkType type)
{
  if (const auto* pack = session.findPack<Pack>()) {
    ChunkBuilder builder;
    builder.append(pack->payload);
    chunks.push_back(builder.finish(type, 0, kOptional));
  } else if (session.hasPack(Pack::kKind)) {
    throw std::runtime_error("unsupported C++ DomainPack implementation");
  }
}

template <typename Pack>
void restoreOpaque(const BinaryV3Chunk& chunk, ChipSession& session)
{
  auto pack = std::make_unique<Pack>();
  pack->payload = chunk.bytes;
  session.attachPack(std::move(pack));
}

}  // namespace

void encodePacks(std::vector<BinaryV3Chunk>& chunks, const ChipSession& session)
{
  if (const auto* pack = session.findPack<SignoffDrcPack>()) chunks.push_back(encodeDrc(*pack));
  else if (session.hasPack(DomainPackKind::kSignoff)) throw std::runtime_error("unsupported C++ signoff pack");
  if (const auto* pack = session.findPack<ClockTreePack>()) chunks.push_back(encodeClock(*pack));
  else if (session.hasPack(DomainPackKind::kClockTree)) throw std::runtime_error("unsupported C++ clock tree pack");
  appendOpaque<TimingPack>(chunks, session, kPackTimingOpaque);
  appendOpaque<ParasiticPack>(chunks, session, kPackParasiticOpaque);
  appendOpaque<PowerPack>(chunks, session, kPackPowerOpaque);
}

void restorePack(const BinaryV3Chunk& chunk, ChipSession& session)
{
  switch (static_cast<BinaryV3ChunkType>(chunk.entry.chunk_type)) {
    case kPackClockTreePod: session.attachPack(decodeClock(chunk)); break;
    case kPackDrcPod: session.attachPack(decodeDrc(chunk, session.symbols())); break;
    case kPackTimingOpaque: restoreOpaque<TimingPack>(chunk, session); break;
    case kPackParasiticOpaque: restoreOpaque<ParasiticPack>(chunk, session); break;
    case kPackPowerOpaque: restoreOpaque<PowerPack>(chunk, session); break;
    default: break;
  }
}

}  // namespace eccdb::binary_v3::detail
