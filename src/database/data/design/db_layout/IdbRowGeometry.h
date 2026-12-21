#pragma once

#include <algorithm>
#include <cstdint>

#include "IdbRow.h"

namespace idb {

// DEF STEP describes the pitch between origins, not the extent of the last site.
struct RowGeometry
{
  int64_t width, height;
  int nx, ny;
  int64_t dx, dy;
};

inline RowGeometry rowGeometry(IdbRow& row)
{
  auto* site = row.get_site();
  int64_t width = site->get_width();
  int64_t height = site->get_height();
  const auto orient = row.get_orient();
  using Orient = idb::IdbOrient;
  if (orient == Orient::kW_R90 || orient == Orient::kE_R270 || orient == Orient::kFE_MY90 || orient == Orient::kFW_MX90) {
    std::swap(width, height);
  }
  int nx = std::max(1, row.get_row_num_x());
  int ny = std::max(1, row.get_row_num_y());
  const int64_t dx = row.get_step_x() > 0 ? row.get_step_x() : width;
  const int64_t dy = row.get_step_y() > 0 ? row.get_step_y() : height;
  return {width, height, nx, ny, dx, dy};
}

}  // namespace idb
