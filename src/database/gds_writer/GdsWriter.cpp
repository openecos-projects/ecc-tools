// SPDX-License-Identifier: MulanPSL-2.0
#include "GdsWriter.h"

#include <array>
#include <cmath>
#include <ostream>
#include <stdexcept>

namespace ecc::gds {
namespace {

constexpr uint16_t kEndElement = 0x1100;
constexpr size_t kMaxPoints = 8191;  // Largest XY payload fitting an even record length.

template <class UInt>
void writeBigEndian(std::ostream& output, UInt value)
{
  std::array<char, sizeof(UInt)> bytes;
  for (auto it = bytes.rbegin(); it != bytes.rend(); ++it) {
    *it = static_cast<char>(value & 0xff);
    value >>= 8;
  }
  output.write(bytes.data(), bytes.size());
}

}  // namespace

uint64_t encodeReal8(double value)
{
  if (value == 0) {
    return 0;
  }
  const double magnitude = std::abs(value);
  if (!std::isfinite(magnitude) || magnitude < 0x1p-260 || magnitude >= 0x1p252) {
    throw std::out_of_range("GDSII real8 out of range");
  }
  int binary_exponent = 0;
  std::frexp(magnitude, &binary_exponent);
  // Round the binary exponent up to the next multiple of four.
  const int exponent = (binary_exponent + (binary_exponent > 0 ? 3 : 0)) / 4;
  const auto mantissa = static_cast<uint64_t>(std::ldexp(magnitude, 56 - 4 * exponent));
  const auto sign_and_exponent = static_cast<uint64_t>((value < 0 ? 0x80 : 0) | (exponent + 64));
  return (sign_and_exponent << 56) | mantissa;
}

GdsWriter::GdsWriter(std::ostream& output, std::string_view name, double user_units_per_dbu, double meters_per_dbu, const std::tm& date)
    : _output(output), _timestamp(date)
{
  integers(0x0002, {600});                                                        // HEADER
  timestamp(0x0102);                                                              // BGNLIB
  string(0x0206, name);                                                           // LIBNAME
  reals(0x0305, {encodeReal8(user_units_per_dbu), encodeReal8(meters_per_dbu)});  // UNITS
}

void GdsWriter::beginStructure(std::string_view name)
{
  timestamp(0x0502);     // BGNSTR
  string(0x0606, name);  // STRNAME
}

void GdsWriter::endStructure()
{
  record(0x0700);
}

void GdsWriter::boundary(uint16_t layer, uint16_t datatype, std::span<const Point> points)
{
  const bool close = points.size() >= 3 && points.front() != points.back();
  if (points.size() < 3 || (!close && points.size() < 4) || points.size() > kMaxPoints - close) {
    throw std::invalid_argument("Invalid GDSII boundary point count");
  }
  record(0x0800);
  integers(0x0d02, {layer});
  integers(0x0e02, {datatype});
  xy(points, close);
  record(kEndElement);
}

void GdsWriter::path(uint16_t layer, uint16_t datatype, int32_t width, std::span<const Point> points)
{
  if (points.size() < 2 || points.size() > kMaxPoints) {
    throw std::invalid_argument("Invalid GDSII path point count");
  }
  record(0x0900);
  integers(0x0d02, {layer});
  integers(0x0e02, {datatype});
  record(0x0f03, 4);  // WIDTH
  writeBigEndian(_output, static_cast<uint32_t>(width));
  xy(points);
  record(kEndElement);
}

void GdsWriter::sref(std::string_view name, Point origin, Transform transform)
{
  record(0x0a00);
  string(0x1206, name);  // SNAME
  transformRecords(transform);
  xy(std::span(&origin, 1));
  record(kEndElement);
}

void GdsWriter::aref(std::string_view name, Point origin, Point column_end, Point row_end, uint16_t columns, uint16_t rows)
{
  if (columns == 0 || rows == 0) {
    throw std::invalid_argument("Invalid GDSII array dimensions");
  }
  record(0x0b00);
  string(0x1206, name);
  integers(0x1302, {columns, rows});  // COLROW
  xy(std::array{origin, column_end, row_end});
  record(kEndElement);
}

void GdsWriter::text(uint16_t layer, uint16_t text_type, Point origin, std::string_view value)
{
  record(0x0c00);
  integers(0x0d02, {layer});
  integers(0x1602, {text_type});
  xy(std::span(&origin, 1));
  string(0x1906, value);
  record(kEndElement);
}

void GdsWriter::finish()
{
  record(0x0400);
}

void GdsWriter::record(uint16_t type, uint16_t payload_size)
{
  writeBigEndian(_output, static_cast<uint16_t>(payload_size + 4));
  writeBigEndian(_output, type);
}

void GdsWriter::integers(uint16_t type, std::initializer_list<uint16_t> values)
{
  record(type, values.size() * 2);
  for (auto value : values) {
    writeBigEndian(_output, value);
  }
}

void GdsWriter::string(uint16_t type, std::string_view value)
{
  if (value.size() > 65530) {
    throw std::invalid_argument("GDSII string is too long");
  }
  const bool pad = value.size() % 2 != 0;
  record(type, value.size() + pad);
  _output.write(value.data(), value.size());
  if (pad) {
    _output.put('\0');
  }
}

void GdsWriter::reals(uint16_t type, std::initializer_list<uint64_t> values)
{
  record(type, values.size() * 8);
  for (auto value : values) {
    writeBigEndian(_output, value);
  }
}

void GdsWriter::timestamp(uint16_t type)
{
  // Preserve the legacy calendar fields, including the tm_year offset.
  const auto year = static_cast<uint16_t>(_timestamp.tm_year);
  const auto month = static_cast<uint16_t>(_timestamp.tm_mon + 1);
  const auto day = static_cast<uint16_t>(_timestamp.tm_mday);
  const auto hour = static_cast<uint16_t>(_timestamp.tm_hour);
  const auto minute = static_cast<uint16_t>(_timestamp.tm_min);
  const auto second = static_cast<uint16_t>(_timestamp.tm_sec);
  integers(type, {year, month, day, hour, minute, second, year, month, day, hour, minute, second});
}

void GdsWriter::xy(std::span<const Point> points, bool close)
{
  record(0x1003, (points.size() + close) * 8);
  const auto write_point = [this](Point point) {
    writeBigEndian(_output, static_cast<uint32_t>(point.x));
    writeBigEndian(_output, static_cast<uint32_t>(point.y));
  };
  for (Point point : points) {
    write_point(point);
  }
  if (close) {
    write_point(points.front());
  }
}

void GdsWriter::transformRecords(Transform transform)
{
  if (!transform.reflect_x && transform.magnification == 1 && transform.angle_degrees == 0) {
    return;
  }
  integers(0x1a01, {static_cast<uint16_t>(transform.reflect_x ? 0x8000 : 0)});
  if (transform.magnification != 1) {
    reals(0x1b05, {encodeReal8(transform.magnification)});
  }
  if (transform.angle_degrees != 0) {
    reals(0x1c05, {encodeReal8(transform.angle_degrees)});
  }
}

}  // namespace ecc::gds
