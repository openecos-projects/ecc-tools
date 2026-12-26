#pragma once

#include <unistd.h>

#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <vector>

#include "GeometryDeflater.h"
#include "json.hpp"

namespace ecc::geometry {

// ECOSDSP1: portable LE header, bounded metadata, then fixed cells or indexed
// MessagePack records. Writers consume native values; no report parser is used.
class GeometryDisplayWriter
{
 public:
  enum class Encoding : uint32_t
  {
    kCells = 1,
    kRecords = 2,
    kRecordsZlib = 3
  };

  GeometryDisplayWriter(const std::filesystem::path& path, nlohmann::json metadata, Encoding encoding)
      : _path(path), _temporary(temporaryPath(path)), _encoding(encoding)
  {
    for (const auto* field : {"kind", "key", "label"}) {
      if (!metadata.contains(field) || !metadata[field].is_string() || metadata[field].get<std::string>().empty())
        throw std::runtime_error("Missing geometry display identity");
    }
    const std::string text = metadata.dump();
    if (text.size() > 1024 * 1024)
      throw std::runtime_error("Geometry display metadata exceeds 1 MiB");
    _metadata_size = static_cast<uint32_t>(text.size());
    if (!path.parent_path().empty())
      std::filesystem::create_directories(path.parent_path());
    if (encoding == Encoding::kRecordsZlib)
      _deflater = std::make_unique<GeometryDeflater>(
          [this](const Bytef* data, size_t size) { _output.write(reinterpret_cast<const char*>(data), size); });
    _output.exceptions(std::ios::badbit | std::ios::failbit);
    try {
      _output.open(_temporary, std::ios::binary | std::ios::trunc);
      header(0);
      _output.write(text.data(), text.size());
      _data_offset = static_cast<uint64_t>(_output.tellp());
    } catch (...) {
      _output.exceptions(std::ios::goodbit);
      _output.close();
      std::error_code error;
      std::filesystem::remove(_temporary, error);
      throw;
    }
  }

  GeometryDisplayWriter(const GeometryDisplayWriter&) = delete;
  GeometryDisplayWriter& operator=(const GeometryDisplayWriter&) = delete;

  ~GeometryDisplayWriter()
  {
    if (!_finished) {
      _output.exceptions(std::ios::goodbit);
      _output.close();
      std::error_code error;
      std::filesystem::remove(_temporary, error);
    }
  }

  void cell(uint32_t row, uint32_t col, const std::array<int32_t, 4>& bounds, double value)
  {
    if (_encoding != Encoding::kCells || !std::isfinite(value) || bounds[0] > bounds[2] || bounds[1] > bounds[3])
      throw std::runtime_error("Invalid geometry display cell");
    integer(row, 4);
    integer(col, 4);
    for (int32_t coordinate : bounds)
      integer(static_cast<uint32_t>(coordinate), 4);
    uint64_t bits;
    static_assert(sizeof(bits) == sizeof(value));
    std::memcpy(&bits, &value, sizeof(bits));
    integer(bits, 8);
    ++_count;
  }

  static nlohmann::json finiteOrNull(double value) { return std::isfinite(value) ? nlohmann::json(value) : nlohmann::json(nullptr); }

  void record(nlohmann::json value)
  {
    if (_encoding == Encoding::kCells)
      throw std::runtime_error("Geometry display encoding mismatch");
    sanitize(value);
    auto bytes = nlohmann::json::to_msgpack(value);
    if (bytes.size() > 64 * 1024 * 1024)
      throw std::runtime_error("Geometry display record exceeds 64 MiB");
    append_offset();
    payload(bytes.data(), bytes.size());
    _blob_size += bytes.size();
    ++_count;
  }

  void finish()
  {
    if (_finished)
      throw std::runtime_error("Geometry display already published");
    uint64_t index = 0;
    if (_encoding != Encoding::kCells) {
      // Raw indexes are file-relative; compressed indexes are decoded-stream-relative.
      index = _deflater ? _blob_size : _data_offset + _blob_size;
      append_offset();
      payload(_offsets.data(), _offsets.size());
      if (_deflater)
        _deflater->finish();
    }
    _output.seekp(0);
    header(index);
    _output.close();
    std::filesystem::rename(_temporary, _path);
    _finished = true;
  }

 private:
  static std::filesystem::path temporaryPath(const std::filesystem::path& path)
  {
    static std::atomic<uint64_t> sequence{0};
    return path.string() + ".tmp." + std::to_string(getpid()) + "." + std::to_string(sequence.fetch_add(1, std::memory_order_relaxed));
  }

  static void sanitize(nlohmann::json& value)
  {
    if (value.is_number_float() && !std::isfinite(value.get<double>())) {
      value = nullptr;
    } else if (value.is_structured()) {
      for (auto& child : value)
        sanitize(child);
    }
  }

  void payload(const uint8_t* data, size_t size)
  {
    if (_deflater)
      _deflater->append(data, size);
    else
      _output.write(reinterpret_cast<const char*>(data), size);
  }

  void append_offset()
  {
    for (unsigned i = 0; i < 8; ++i)
      _offsets.push_back(static_cast<uint8_t>(_blob_size >> (8 * i)));
  }

  void integer(uint64_t value, unsigned bytes)
  {
    for (unsigned i = 0; i < bytes; ++i)
      _output.put(static_cast<char>((value >> (8 * i)) & 0xff));
  }
  void header(uint64_t index)
  {
    _output.write("ECOSDSP1", 8);
    integer(1, 4);
    integer(static_cast<uint32_t>(_encoding), 4);
    integer(_metadata_size, 4);
    integer(_encoding == Encoding::kCells ? 32 : 0, 4);
    integer(_count, 8);
    integer(index, 8);
  }

  std::filesystem::path _path;
  std::filesystem::path _temporary;
  Encoding _encoding;
  std::ofstream _output;
  uint32_t _metadata_size = 0;
  uint64_t _data_offset = 0;
  uint64_t _blob_size = 0;
  std::unique_ptr<GeometryDeflater> _deflater;
  uint64_t _count = 0;
  std::vector<uint8_t> _offsets;
  bool _finished = false;
};

}  // namespace ecc::geometry
