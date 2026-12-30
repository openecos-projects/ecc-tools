// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2026 Peng Cheng Laboratory

#pragma once

#include <zlib.h>

#include <algorithm>
#include <filesystem>
#include <limits>
#include <streambuf>
#include <utility>

namespace eccdb::io_detail {

inline gzFile openGzip(const std::filesystem::path& path, const char* mode)
{
#ifdef _WIN32
  return gzopen_w(path.c_str(), mode);
#else
  return gzopen(path.c_str(), mode);
#endif
}

class GzipOutputBuffer : public std::streambuf
{
 public:
  explicit GzipOutputBuffer(gzFile file) : _file(file) { setp(_buffer, _buffer + sizeof(_buffer)); }

  ~GzipOutputBuffer() override
  {
    if (_file) {
      gzclose(_file);
    }
  }

  GzipOutputBuffer(const GzipOutputBuffer&) = delete;
  GzipOutputBuffer& operator=(const GzipOutputBuffer&) = delete;

  [[nodiscard]] bool finish()
  {
    if (!_file) {
      return false;
    }
    const int flush = sync();
    setp(nullptr, nullptr);
    const int result = gzclose(std::exchange(_file, nullptr));
    return flush == 0 && result == Z_OK;
  }

 private:
  int sync() override
  {
    if (!pbase()) {
      return -1;
    }
    const auto size = pptr() - pbase();
    if (writeBytes(_buffer, size) != size) {
      return -1;
    }
    setp(_buffer, _buffer + sizeof(_buffer));
    return 0;
  }

  int_type overflow(int_type ch) override
  {
    if (sync() != 0) {
      return traits_type::eof();
    }
    if (!traits_type::eq_int_type(ch, traits_type::eof())) {
      *pptr() = traits_type::to_char_type(ch);
      pbump(1);
    }
    return traits_type::not_eof(ch);
  }

  std::streamsize xsputn(const char* data, std::streamsize size) override
  {
    if (size <= 0 || !pbase()) {
      return 0;
    }
    const bool direct = size >= static_cast<std::streamsize>(sizeof(_buffer));
    if ((direct || size > epptr() - pptr()) && sync() != 0) {
      return 0;
    }
    if (direct) {
      return writeBytes(data, size);
    }
    traits_type::copy(pptr(), data, size);
    pbump(static_cast<int>(size));
    return size;
  }

  std::streamsize writeBytes(const char* data, std::streamsize size)
  {
    std::streamsize written = 0;
    while (written < size) {
      const auto chunk = static_cast<unsigned>(std::min<std::streamsize>(size - written, std::numeric_limits<int>::max()));
      if (gzwrite(_file, data + written, chunk) != static_cast<int>(chunk)) {
        // Disable the put area so subsequent flushes report the write failure.
        setp(nullptr, nullptr);
        break;
      }
      written += chunk;
    }
    return written;
  }

  gzFile _file;
  char _buffer[32768];
};

}  // namespace eccdb::io_detail
