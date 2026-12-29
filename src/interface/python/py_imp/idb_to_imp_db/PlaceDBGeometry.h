/**
 * @file   PlaceDBGeometry.h
 * @brief  Geometry helpers shared by PlaceDB and PyPlaceDB (moved from PyPlaceDB.h)
 */

#pragma once

#include <cstdint>
#include <string>

#include "IdbEnum.h"
#include "IdbInstance.h"
#include "IdbNet.h"

namespace python_interface {
typedef int coordinate_type;
typedef int index_type;

struct Box
{
  coordinate_type xl, yl, xh, yh;
  Box(coordinate_type xl, coordinate_type yl, coordinate_type xh, coordinate_type yh) : xl(xl), yl(yl), xh(xh), yh(yh) {}
  coordinate_type width() const { return xh - xl; }
  coordinate_type height() const { return yh - yl; }
  int64_t area() const { return 1LL * width() * height(); }
};

double intersectDistance(Box const& i1, Box const& i2, bool is_x);

/// \return the intersection area of two boxes
double intersectArea(Box const& b1, Box const& b2);

bool isInvailidNet(idb::IdbNet* net, bool with_sta = false);

std::string IdbOrientToString(idb::IdbOrient orient);
std::string IdbDirectionToString(idb::IdbConnectDirection direction);

inline bool isPlacementFixed(idb::IdbInstance* node)
{
  const auto status = node->get_status();
  if (status == idb::IdbPlacementStatus::kFixed) {
    return true;
  }

  auto* cell_master = node->get_cell_master();
  // Preplaced IO pads are fixed physical terminals even though PAD is not BLOCK.
  return cell_master != nullptr && (cell_master->is_block() || cell_master->is_io_cell())
         && (status == idb::IdbPlacementStatus::kPlaced || status == idb::IdbPlacementStatus::kCover);
}

}  // namespace python_interface
