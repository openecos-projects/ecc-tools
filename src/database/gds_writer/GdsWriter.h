// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <cstdint>
#include <ctime>
#include <initializer_list>
#include <iosfwd>
#include <span>
#include <string_view>

namespace ecc::gds {

struct Point
{
  int32_t x;
  int32_t y;

  bool operator==(const Point&) const = default;
};

struct Transform
{
  bool reflect_x = false;
  double magnification = 1;
  double angle_degrees = 0;
};

// Returns the real8 bit pattern, most significant byte first on disk.
// Throws std::out_of_range for non-finite or unrepresentable values.
uint64_t encodeReal8(double value);

// Writes GDSII version 600 records. Coordinates and widths are in database
// units. Call endStructure() after each structure and finish() after the last.
class GdsWriter
{
 public:
  GdsWriter(std::ostream& output, std::string_view name, double user_units_per_dbu, double meters_per_dbu, const std::tm& timestamp);

  void beginStructure(std::string_view name);
  void endStructure();
  void boundary(uint16_t layer, uint16_t datatype, std::span<const Point> points);
  void path(uint16_t layer, uint16_t datatype, int32_t width, std::span<const Point> points);
  void sref(std::string_view name, Point origin, Transform transform = {});
  // The two endpoints are one full array extent from the origin in each direction.
  void aref(std::string_view name, Point origin, Point column_end, Point row_end, uint16_t columns, uint16_t rows);
  void text(uint16_t layer, uint16_t text_type, Point origin, std::string_view value);
  void finish();

 private:
  void record(uint16_t type, uint16_t payload_size = 0);
  void integers(uint16_t type, std::initializer_list<uint16_t> values);
  void string(uint16_t type, std::string_view value);
  void reals(uint16_t type, std::initializer_list<uint64_t> values);
  void timestamp(uint16_t type);
  void xy(std::span<const Point> points, bool close = false);
  void transformRecords(Transform transform);

  std::ostream& _output;
  std::tm _timestamp;
};

}  // namespace ecc::gds
