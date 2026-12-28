#pragma once

#include <zlib.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <functional>
#include <limits>
#include <stdexcept>
#include <utility>

namespace ecc::geometry {

// One level-1 zlib stream, even for composite tables and record-by-record displays.
class GeometryDeflater
{
 public:
  using Sink = std::function<void(const Bytef*, size_t)>;

  explicit GeometryDeflater(Sink sink) : _sink(std::move(sink))
  {
    if (deflateInit(&_stream, Z_BEST_SPEED) != Z_OK)
      throw std::runtime_error("Cannot initialize geometry compression");
    reset_output();
  }
  GeometryDeflater(const GeometryDeflater&) = delete;
  GeometryDeflater& operator=(const GeometryDeflater&) = delete;
  ~GeometryDeflater() { deflateEnd(&_stream); }

  void append(const void* data, size_t size)
  {
    _stream.next_in = const_cast<Bytef*>(static_cast<const Bytef*>(data));
    while (size) {
      _stream.avail_in = static_cast<uInt>(std::min<size_t>(size, std::numeric_limits<uInt>::max()));
      size -= _stream.avail_in;
      while (_stream.avail_in)
        pump(Z_NO_FLUSH);
    }
  }

  void finish()
  {
    while (pump(Z_FINISH) != Z_STREAM_END) {
    }
  }

 private:
  void reset_output()
  {
    _stream.next_out = _buffer.data();
    _stream.avail_out = _buffer.size();
  }

  int pump(int flush)
  {
    const int status = deflate(&_stream, flush);
    if (status != Z_OK && status != Z_STREAM_END)
      throw std::runtime_error("Geometry compression failed");
    if (!_stream.avail_out || status == Z_STREAM_END) {
      _sink(_buffer.data(), _buffer.size() - _stream.avail_out);
      reset_output();
    }
    return status;
  }

  Sink _sink;
  z_stream _stream{};
  std::array<Bytef, 64 * 1024> _buffer;
};

}  // namespace ecc::geometry
