// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <cstdint>
#include <stdexcept>

#include "common/GeometryTypes.h"

namespace eccdb {

// A generated Via's local cut grid. Callers handle layer IDs and cut patterns.
class ViaArrayGeometry
{
 public:
  ViaArrayGeometry(Point origin, uint32_t rows, uint32_t columns, Point size, Point spacing)
      : _size(size), _rows(rows), _columns(columns), _step_x(int64_t{size.x} + spacing.x), _step_y(int64_t{size.y} + spacing.y)
  {
    if (!rows || !columns || size.x <= 0 || size.y <= 0 || spacing.x < 0 || spacing.y < 0) {
      throw std::invalid_argument("generated VIA cut size, spacing or array dimensions are invalid");
    }
    const auto width = uint64_t{columns - 1} * _step_x + size.x;
    const auto height = uint64_t{rows - 1} * _step_y + size.y;
    if (width > UINT32_MAX || height > UINT32_MAX) {
      throw std::overflow_error("generated VIA exceeds the DBU coordinate range");
    }
    _left = int64_t{origin.x} - static_cast<int64_t>(width / 2);
    _bottom = int64_t{origin.y} - static_cast<int64_t>(height / 2);
    _right = _left + static_cast<int64_t>(width);
    _top = _bottom + static_cast<int64_t>(height);
  }

  [[nodiscard]] Rect cut(uint32_t row, uint32_t column) const
  {
    if (row >= _rows || column >= _columns) {
      throw std::out_of_range("generated VIA cut index is outside ROWCOL");
    }
    const auto x = _left + int64_t{column} * _step_x;
    const auto y = _bottom + int64_t{row} * _step_y;
    return {checkedDbu(x), checkedDbu(y), checkedDbu(x + _size.x), checkedDbu(y + _size.y)};
  }

  [[nodiscard]] Rect enclosure(Point margin = {}, Point offset = {}) const
  {
    return {checkedDbu(_left - margin.x + offset.x), checkedDbu(_bottom - margin.y + offset.y),
            checkedDbu(_right + margin.x + offset.x), checkedDbu(_top + margin.y + offset.y)};
  }

 private:
  Point _size;
  uint32_t _rows;
  uint32_t _columns;
  int64_t _step_x;
  int64_t _step_y;
  int64_t _left;
  int64_t _bottom;
  int64_t _right;
  int64_t _top;
};

}  // namespace eccdb
