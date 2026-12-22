// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <charconv>
#include <optional>
#include <string_view>
#include <vector>

#include "tech/via_master/ViaArrayGeometry.h"

namespace eccdb::detail {

struct ViaCutPatternRows
{
  uint32_t count;
  std::vector<uint32_t> columns;
};

// LEF and DEF encode successive row groups from bottom to top. Each row
// encodes the leftmost cut in the most significant bit of its first digit.
[[nodiscard]] inline std::optional<std::vector<ViaCutPatternRows>> decodeViaCutPattern(
    std::string_view pattern, uint32_t rows, uint32_t columns)
{
  if (pattern.ends_with("_MR") || pattern.ends_with("_MC")) pattern.remove_suffix(3);
  if (pattern.empty()) return std::nullopt;

  const auto hex_digit = [](char digit) -> int {
    if (digit >= '0' && digit <= '9') return digit - '0';
    if (digit >= 'a' && digit <= 'f') return digit - 'a' + 10;
    if (digit >= 'A' && digit <= 'F') return digit - 'A' + 10;
    return -1;
  };
  std::vector<ViaCutPatternRows> groups;
  uint32_t remaining_rows = rows;
  while (!pattern.empty()) {
    const auto separator = pattern.find('_');
    if (separator == std::string_view::npos) return std::nullopt;
    const auto end_count = pattern.data() + separator;
    uint32_t count = 0;
    const auto parsed = std::from_chars(pattern.data(), end_count, count, 16);
    if (parsed.ec != std::errc{} || parsed.ptr != end_count || !count || count > remaining_rows) return std::nullopt;
    pattern.remove_prefix(separator + 1);
    const auto row_end = pattern.find('_');
    auto row = pattern.substr(0, row_end);
    if (row.empty()) return std::nullopt;

    auto& group = groups.emplace_back(ViaCutPatternRows{count, {}});
    uint32_t column = 0;
    while (!row.empty()) {
      int repeat = 1;
      if (row.front() == 'R') {
        if (row.size() < 3) return std::nullopt;
        repeat = hex_digit(row[1]);
        if (repeat <= 0) return std::nullopt;
        row.remove_prefix(2);
      }
      const auto digit = hex_digit(row.front());
      if (digit < 0) return std::nullopt;
      row.remove_prefix(1);
      for (int copy = 0; copy < repeat && column < columns; ++copy) {
        for (int bit = 3; bit >= 0 && column < columns; --bit, ++column) {
          if (digit & (1 << bit)) group.columns.push_back(column);
        }
      }
    }
    if (column < columns) return std::nullopt;
    remaining_rows -= count;
    if (row_end == std::string_view::npos) break;
    pattern.remove_prefix(row_end + 1);
    if (pattern.empty()) return std::nullopt;
  }
  if (remaining_rows != 0) return std::nullopt;
  return groups;
}

template <typename Visitor>
void visitViaCuts(const ViaArrayGeometry& array, uint32_t rows, uint32_t columns, std::string_view encoded,
                  bool envelope, Visitor&& visit)
{
  const auto groups = decodeViaCutPattern(encoded, rows, columns);
  if (!groups) {
    // Existing files may carry a vendor pattern name. Preserve the previous
    // full-array projection when the source cannot be decoded as a bit pattern.
    if (envelope) {
      visit(array.enclosure());
    } else {
      for (uint32_t row = 0; row < rows; ++row) {
        for (uint32_t column = 0; column < columns; ++column) visit(array.cut(row, column));
      }
    }
    return;
  }

  uint32_t first_row = 0;
  std::optional<Rect> bounds;
  for (const auto& group : *groups) {
    const auto end = first_row + group.count;
    if (envelope && !group.columns.empty()) {
      const auto group_bounds = array.cut(first_row, group.columns.front()).united(array.cut(end - 1, group.columns.back()));
      bounds = bounds ? bounds->united(group_bounds) : group_bounds;
    } else if (!group.columns.empty()) {
      for (auto row = first_row; row < end; ++row) {
        for (const auto column : group.columns) visit(array.cut(row, column));
      }
    }
    first_row = end;
  }
  if (bounds) visit(*bounds);
}

}  // namespace eccdb::detail
