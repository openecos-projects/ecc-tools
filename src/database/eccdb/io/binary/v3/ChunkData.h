// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <cstring>
#include <stdexcept>
#include <string_view>

#include "binary/v3/BinaryV3Writer.h"
#include "binary/v3/ContainerDetail.h"
#include "common/GeometryTypes.h"
#include "common/SymbolTable.h"

namespace eccdb::binary_v3::detail {

inline uint32_t count32(std::size_t count)
{
  if (count > UINT32_MAX) throw std::length_error("Binary v3 table exceeds 32-bit count");
  return static_cast<uint32_t>(count);
}

inline RectPod rect(Rect value) { return {value.ll_x, value.ll_y, value.ur_x, value.ur_y}; }
inline Rect rect(RectPod value) { return {value.xl, value.yl, value.xh, value.yh}; }

template <typename Id> uint64_t id64(Id id) { return id ? id.packed() : UINT64_MAX; }
template <typename Id> uint32_t id32(Id id) { return id ? id.packed() : UINT32_MAX; }

class ChunkBuilder
{
 public:
  explicit ChunkBuilder(std::size_t header_size = 0) : _data(header_size) {}

  ByteRange append(std::span<const char> data);
  template <typename T> PodTable table(std::span<const T> rows)
  {
    return {append(bytes(rows)).offset, count32(rows.size()), sizeof(T)};
  }
  template <typename T> PodTable table(const std::vector<T>& rows) { return table(std::span<const T>{rows}); }

  template <typename T>
  BinaryV3Chunk finish(BinaryV3ChunkType type, uint16_t stride, const T& header, uint8_t flags = 0)
  {
    std::memcpy(_data.data(), &header, sizeof(T));
    return finish(type, stride, flags);
  }
  BinaryV3Chunk finish(BinaryV3ChunkType type, uint16_t stride = 0, uint8_t flags = 0)
  {
    return {{.chunk_type = static_cast<uint32_t>(type), .schema_major = 1, .schema_minor = 0,
             .codec = 0, .flags = flags, .record_stride = stride, .crc32 = 0,
             .file_offset = 0, .stored_bytes = 0, .raw_bytes = 0}, std::move(_data)};
  }

 private:
  std::vector<char> _data;
};

class ChunkView
{
 public:
  explicit ChunkView(std::span<const char> data) : _data(data) {}
  [[nodiscard]] std::span<const char> slice(ByteRange range, std::size_t alignment = 8) const;
  template <typename T> T at(uint64_t offset = 0) const
  {
    T value;
    std::memcpy(&value, slice({offset, sizeof(T)}).data(), sizeof(T));
    return value;
  }

  template <typename T> std::vector<T> table(PodTable table, std::size_t alignment = 8) const
  {
    if (table.stride < sizeof(T) || table.stride % alignof(T) != 0) {
      throw std::runtime_error("invalid Binary v3 table stride");
    }
    const auto data = slice({table.offset, uint64_t{table.count} * table.stride}, alignment);
    std::vector<T> values(table.count);
    if (data.empty()) return values;
    if (table.stride == sizeof(T)) std::memcpy(values.data(), data.data(), data.size());
    else for (uint32_t i = 0; i < table.count; ++i) std::memcpy(&values[i], data.data() + uint64_t{i} * table.stride, sizeof(T));
    return values;
  }

 private:
  std::span<const char> _data;
};

[[nodiscard]] BinaryV3Chunk encodeSymbols(const SymbolTable& symbols, uint32_t design_symbol_count);
void decodeDesignSymbols(const BinaryV3Chunk& chunk, SymbolTable& symbols);

}  // namespace eccdb::binary_v3::detail
