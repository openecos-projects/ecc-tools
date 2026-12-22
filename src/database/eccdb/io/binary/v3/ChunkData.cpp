// SPDX-License-Identifier: MulanPSL-2.0

#include "binary/v3/ChunkData.h"

namespace eccdb::binary_v3::detail {

ByteRange ChunkBuilder::append(std::span<const char> data)
{
  _data.resize(align8(_data.size()), 0);
  const ByteRange result{_data.size(), data.size()};
  if (!data.empty()) _data.insert(_data.end(), data.begin(), data.end());
  return result;
}

std::span<const char> ChunkView::slice(ByteRange range, std::size_t alignment) const
{
  if (range.offset % alignment != 0 || range.offset > _data.size() || range.size > _data.size() - range.offset) {
    throw std::runtime_error("invalid Binary v3 table range (offset " + std::to_string(range.offset) + ", size "
                             + std::to_string(range.size) + ", chunk size " + std::to_string(_data.size()) + ")");
  }
  return _data.subspan(range.offset, range.size);
}

BinaryV3Chunk encodeSymbols(const SymbolTable& symbols, uint32_t design_symbol_count)
{
  const auto data = symbols.exportBulk();
  std::vector<SymbolRange> ranges;
  ranges.reserve(data.ranges.size());
  for (const auto& range : data.ranges) ranges.push_back({range.offset, range.length, 0});
  ChunkBuilder builder(sizeof(SymbolTableHeader));
  const SymbolTableHeader header{builder.table(ranges), builder.append(data.bytes), design_symbol_count, 0};
  return builder.finish(BinaryV3ChunkType::kSymbolTable, sizeof(SymbolRange), header);
}

void decodeDesignSymbols(const BinaryV3Chunk& chunk, SymbolTable& symbols)
{
  ChunkView view(chunk.bytes);
  const auto header = view.at<SymbolTableHeader>();
  const auto ranges = view.table<SymbolRange>(header.ranges);
  if (header.design_symbol_count == 0 || header.design_symbol_count > ranges.size()) {
    throw std::runtime_error("invalid Binary v3 design symbol count");
  }
  std::vector<SymbolTable::Range> original;
  original.reserve(header.design_symbol_count);
  for (uint32_t i = 0; i < header.design_symbol_count; ++i) {
    original.push_back({ranges[i].offset, ranges[i].length});
  }
  const auto last = original.back();
  const auto arena = view.slice(header.arena);
  if (last.offset > arena.size() || last.length > arena.size() - last.offset) {
    throw std::runtime_error("invalid Binary v3 design symbol range");
  }
  symbols.importBulk(arena.first(last.offset + last.length), original);
}

}  // namespace eccdb::binary_v3::detail
