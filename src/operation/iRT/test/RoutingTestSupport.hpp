// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <cstdlib>
#include <filesystem>
#include <stdexcept>
#include <string>

#include "RTInterface.hpp"
#include "adapters/irt/RTInterfaceEccdb.h"

namespace irt::test {

class FixtureDirectory
{
 public:
  FixtureDirectory()
  {
    auto pattern = (std::filesystem::temp_directory_path() / "irt-routing-XXXXXX").string();
    if (!mkdtemp(pattern.data())) {
      throw std::runtime_error("Cannot create a fixture directory");
    }
    path = pattern;
  }

  FixtureDirectory(const FixtureDirectory&) = delete;
  FixtureDirectory& operator=(const FixtureDirectory&) = delete;

  ~FixtureDirectory()
  {
    std::error_code error;
    std::filesystem::remove_all(path, error);
  }

  std::filesystem::path path;
};

// The singleton must release its borrowed database even on rejected checkpoints.
class ScopedRoutingSource
{
 public:
  explicit ScopedRoutingSource(eccdb::DatabaseContext& context) { eccdb::adapters::bindRtSource(RTI, &context); }
  ScopedRoutingSource(const ScopedRoutingSource&) = delete;
  ScopedRoutingSource& operator=(const ScopedRoutingSource&) = delete;

  ~ScopedRoutingSource()
  {
    RTI.abortRT();
    eccdb::adapters::bindRtSource(RTI, nullptr);
  }
};

}  // namespace irt::test
