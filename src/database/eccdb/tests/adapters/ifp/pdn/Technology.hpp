// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <cstdint>
#include <string>

#include "context/DatabaseContext.h"
#include "design/DesignStore.h"
#include "library/LibraryStore.h"
#include "tech/TechStore.h"

namespace ifp {

// The generator fixtures own the work model; only the technology queries
// (cut stacks, enclosures and spacing tables) use the native design source.
class Technology
{
 public:
  explicit Technology(int32_t grid);
  ~Technology();
  void addVia(const std::string& bottom, const std::string& cut, const std::string& top, int32_t half = 45, int32_t pitch = 200,
              int32_t bx = 40, int32_t by = 35, int32_t tx = 40, int32_t ty = 35);
  void setWideSpacing(const std::string& layer);

 private:
  eccdb::TechStore _technology;
  eccdb::LibraryStore _library{_technology.techRegistry()};
  eccdb::DesignStore _design{_technology.techRegistry(), _library.libraryRegistry()};
  eccdb::DatabaseContext _context{_technology, _library, _design};
};

}  // namespace ifp
