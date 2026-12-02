// SPDX-License-Identifier: MulanPSL-2.0

#include "binary/v3/ChunkData.h"
#include "binary/v3/Projection.h"
#include "c_internal.h"

using namespace eccdb;
using namespace eccdb::c_api;
using namespace eccdb::binary_v3;
using namespace eccdb::binary_v3::detail;

namespace {

const BinaryV3Chunk* findChunk(const std::vector<BinaryV3Chunk>& chunks, BinaryV3ChunkType type)
{
  const auto it = std::ranges::find_if(chunks, [&](const auto& chunk) { return chunk.entry.chunk_type == static_cast<uint32_t>(type); });
  return it == chunks.end() ? nullptr : &*it;
}

const BinaryV3Chunk& chunkAt(const std::vector<BinaryV3Chunk>& chunks, BinaryV3ChunkType type)
{
  if (const auto* chunk = findChunk(chunks, type))
    return *chunk;
  throw SchemaError("missing required Binary v3 projection chunk");
}

class Strings
{
 public:
  explicit Strings(const BinaryV3Chunk& symbols)
  {
    const ChunkView table(symbols.bytes);
    const auto header = table.at<SymbolTableHeader>();
    ranges = table.table<SymbolRange>(header.ranges);
    arena = table.slice(header.arena);
  }

  std::string_view at(uint32_t index) const
  {
    if (index == kNoIndex)
      return {};
    if (index >= ranges.size())
      throw SchemaError("invalid symbol index in Binary v3 projection");
    const auto range = ranges[index];
    if (range.offset > arena.size() || range.length > arena.size() - range.offset) {
      throw SchemaError("invalid symbol range in Binary v3 projection");
    }
    return {arena.data() + range.offset, range.length};
  }

 private:
  std::vector<SymbolRange> ranges;
  std::span<const char> arena;
};

Names loadNames(const std::vector<BinaryV3Chunk>& chunks, const Strings& strings)
{
  using enum BinaryV3ChunkType;
  Names names;
  const ChunkView instances(chunkAt(chunks, kDesignInstancesPod).bytes);
  const ChunkView nets(chunkAt(chunks, kDesignNetlistCsrPod).bytes);
  const auto header = nets.at<NetlistCsrHeader>();
  names.block_terms = header.block_terms.count;
  names.instances.reserve(instances.at<InstanceTableHeader>().records.count);
  names.nets.reserve(header.nets.count);
  for (const auto& row : instances.table<InstancePod>(instances.at<InstanceTableHeader>().records)) {
    names.instances.emplace(strings.at(row.name_sym), row.id);
  }
  for (const auto& row : nets.table<NetPod>(header.nets)) {
    std::string name(strings.at(row.name_sym));
    if (row.special)
      names.nets.try_emplace(std::move(name), row.id);
    else
      names.nets.insert_or_assign(std::move(name), row.id);
  }
  return names;
}

FirstFrame loadFirstFrame(const std::vector<BinaryV3Chunk>& chunks, const Strings& strings, const BinaryV3Chunk& symbols)
{
  using enum BinaryV3ChunkType;
  FirstFrame frame;
  const auto& layers = chunkAt(chunks, kTechLayersPod);
  const auto stride = layers.entry.record_stride;
  if (stride < sizeof(TechLayerPod) || layers.bytes.size() % stride)
    throw SchemaError("invalid Binary v3 layer table");
  const auto count = eccdb::c_api::count32(layers.bytes.size() / stride);
  frame.layers.reserve(count);
  for (const auto& row : ChunkView(layers.bytes).table<TechLayerPod>({0, count, stride})) {
    frame.layers.push_back({row, std::string(strings.at(row.name_sym))});
  }

  if (const auto* overview = findChunk(chunks, kOverviewTilesPod)) {
    const ChunkView tiles(overview->bytes);
    const auto header = tiles.at<OverviewHeader>();
    if (header.base_tile_size <= 0)
      throw SchemaError("invalid Binary v3 overview tile size");
    frame.base_tile_size = header.base_tile_size;
    frame.tiles = tiles.table<OverviewTilePod>(header.records);
  }
  frame.packs = std::make_unique<ChipSession>();
  decodeDesignSymbols(symbols, frame.packs->symbols());
  for (const auto& chunk : chunks)
    restorePack(chunk, *frame.packs);
  return frame;
}

}  // namespace

uint64_t Names::instance(std::string_view name) const
{
  const auto it = instances.find(std::string(name));
  found(it != instances.end(), "instance not found");
  return it->second;
}

uint64_t Names::net(std::string_view name) const
{
  const auto it = nets.find(std::string(name));
  found(it != nets.end(), "net not found");
  return it->second;
}

PartialLoad eccdb::c_api::loadPartial(std::unique_ptr<BinaryV3Reader> reader, BinaryDependencies dependencies, BinaryLoadMask mask)
{
  using enum BinaryV3ChunkType;
  PartialLoad partial;
  const auto chunks = reader->load(mask);
  const auto& symbols = chunkAt(chunks, kSymbolTable);
  const Strings strings(symbols);
  partial.global = ChunkView(chunkAt(chunks, kDesignGlobalPod).bytes).at<DesignGlobalPod>();
  partial.name = strings.at(partial.global.design_name_sym);
  if (mask == BinaryLoadMask::kNetlistOnly)
    partial.netlist = loadNames(chunks, strings);
  if (mask == BinaryLoadMask::kViewerFirstFrame)
    partial.viewer = loadFirstFrame(chunks, strings, symbols);
  partial.reader = std::move(reader);
  partial.dependencies = std::move(dependencies);
  return partial;
}
