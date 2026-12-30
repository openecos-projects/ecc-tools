// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <cstdio>
#include <filesystem>

namespace eccdb::io_detail {

inline FILE* openTextInput(const std::filesystem::path& path)
{
#ifdef _WIN32
  return ::_wfopen(path.c_str(), L"r");
#else
  return std::fopen(path.c_str(), "r");
#endif
}

}  // namespace eccdb::io_detail
