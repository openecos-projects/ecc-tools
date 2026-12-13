// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2026 Peng Cheng Laboratory

#include <zlib.h>

#include <array>
#include <cstdio>
#include <memory>
#include <stdexcept>

#include "def/detail/GzipDef.h"
#include "detail/GzipStreamBuf.h"
#include "detail/PathIO.h"
#include "defrReader.hpp"

namespace eccdb::def_detail {

int readDefFile(const std::filesystem::path& path, void* user_data)
{
  const auto filename = path.string();
  if (!hasGzipExtension(path)) {
    std::unique_ptr<FILE, decltype(&std::fclose)> file(io_detail::openTextInput(path), std::fclose);
    if (!file)
      throw std::runtime_error("cannot open DEF file: " + path.string());
    return defrRead(file.get(), filename.c_str(), user_data, 1);
  }

  std::unique_ptr<gzFile_s, decltype(&gzclose)> file(io_detail::openGzip(path, "rb"), gzclose);
  if (!file)
    throw std::runtime_error("cannot open gzip DEF file: " + path.string());

  int result;
  {
    defrSetReadFunction([](FILE* source, char* buffer, std::size_t size) -> std::size_t {
      const int count = gzread(reinterpret_cast<gzFile>(source), buffer, static_cast<unsigned>(size));
      return count > 0 ? static_cast<std::size_t>(count) : 0;
    });
    struct ReadFunctionGuard
    {
      ~ReadFunctionGuard() { defrUnsetReadFunction(); }
    } guard;
    result = defrRead(reinterpret_cast<FILE*>(file.get()), filename.c_str(), user_data, 1);
  }

  // SI2 can stop at END DESIGN before zlib has checked the gzip trailer.
  if (result == 0) {
    std::array<char, 4096> buffer;
    while (gzread(file.get(), buffer.data(), buffer.size()) > 0) {
    }
  }
  int read_status;
  const char* message = gzerror(file.get(), &read_status);
  if (read_status != Z_OK) {
    throw std::runtime_error("cannot decompress DEF file '" + path.string() + "': " + message);
  }
  const int close_status = gzclose(file.release());
  if (close_status != Z_OK) {
    throw std::runtime_error("cannot close gzip DEF file '" + path.string() + "': " + zError(close_status));
  }
  return result;
}

}  // namespace eccdb::def_detail
