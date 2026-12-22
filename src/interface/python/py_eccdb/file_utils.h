// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2026 Peng Cheng Laboratory

#pragma once

#include <cerrno>
#include <cstdlib>
#include <filesystem>

namespace python_interface::sdk {

namespace fs = std::filesystem;

class ScratchDirectory
{
 public:
  ScratchDirectory()
  {
    auto pattern = (fs::temp_directory_path() / "eccdb-python-XXXXXX").string();
    if (!mkdtemp(pattern.data())) {
      throw std::system_error(errno, std::generic_category(), "could not create a EccDB scratch directory");
    }
    path = std::move(pattern);
  }

  ScratchDirectory(const ScratchDirectory&) = delete;
  ScratchDirectory& operator=(const ScratchDirectory&) = delete;

  ~ScratchDirectory()
  {
    std::error_code error;
    fs::remove_all(path, error);
  }

  fs::path path;
};

}  // namespace python_interface::sdk
