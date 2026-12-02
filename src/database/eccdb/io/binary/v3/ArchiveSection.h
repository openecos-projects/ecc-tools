// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <sstream>

#include "binary/BinaryArchive.h"

namespace eccdb::binary_v3::detail {

using binary_detail::BinaryInputArchive;
using binary_detail::BinaryOutputArchive;

class ArchiveInput
{
  class Buffer : public std::streambuf
  {
   public:
    explicit Buffer(std::span<const char> data)
    {
      auto* start = const_cast<char*>(data.data());
      if (!data.empty()) setg(start, start, start + data.size());
    }
  };
  Buffer _buffer;
  std::istream _input{&_buffer};
  std::size_t _size;

 public:
  explicit ArchiveInput(std::span<const char> data) : _buffer(data), _size(data.size()), archive(_input, data.size()) {}
  [[nodiscard]] std::size_t remaining() const noexcept { return _size - archive.byteCount(); }
  void finish() const
  {
    if (remaining() != 0) throw std::runtime_error("unexpected trailing bytes in Binary v3 archive section");
  }
  BinaryInputArchive archive;
};

inline std::string encode(auto&& write)
{
  std::ostringstream output;
  write(output);
  return std::move(output).str();
}

inline std::string encodeSection(auto&& write)
{
  return encode([&](std::ostream& output) {
    BinaryOutputArchive archive(output);
    write(archive);
    archive.flush();
  });
}

}  // namespace eccdb::binary_v3::detail
