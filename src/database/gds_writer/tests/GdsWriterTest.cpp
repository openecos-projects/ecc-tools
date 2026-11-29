// SPDX-License-Identifier: MulanPSL-2.0
#include <gtest/gtest.h>

#include <array>
#include <bit>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>
#include <string>
#include <vector>

#include "GdsLayerMap.h"
#include "GdsWriter.h"

namespace ecc::gds {
namespace {

TEST(GdsWriterTest, EncodesReal8)
{
  EXPECT_EQ(encodeReal8(0), 0x0000000000000000);
  EXPECT_EQ(encodeReal8(1), 0x4110000000000000);
  EXPECT_EQ(encodeReal8(-0.5), 0xc080000000000000);
  EXPECT_EQ(encodeReal8(16), 0x4210000000000000);
  EXPECT_EQ(encodeReal8(0.0625), 0x4010000000000000);
  EXPECT_EQ(encodeReal8(0.001), 0x3e4189374bc6a7f0);
  EXPECT_EQ(encodeReal8(0x1p-260), 0x0010000000000000);
  EXPECT_THROW(encodeReal8(0x1p252), std::out_of_range);
  EXPECT_THROW(encodeReal8(std::numeric_limits<double>::infinity()), std::out_of_range);
}

TEST(GdsWriterTest, WritesAndDecodesCompleteLibrary)
{
  std::ostringstream output(std::ios::binary);
  std::tm timestamp{};
  timestamp.tm_year = 126;
  timestamp.tm_mon = 10;
  timestamp.tm_mday = 29;
  GdsWriter writer(output, "ecc", 0.001, 1e-9, timestamp);
  writer.beginStructure("child");
  writer.boundary(7, 12, std::array{Point{-20, -10}, Point{30, -10}, Point{30, 20}, Point{-20, 20}});
  writer.path(7, 13, 8, std::array{Point{-5, 0}, Point{-5, 15}, Point{5, 15}});
  writer.text(7, 14, Point{0, 0}, "label");
  writer.endStructure();
  writer.beginStructure("top");
  writer.sref("child", Point{-50, 80}, {.reflect_x = true, .angle_degrees = -90});
  writer.aref("child", Point{0, 0}, Point{40, 0}, Point{0, 60}, 2, 3);
  writer.endStructure();
  writer.finish();

  const std::string bytes = output.str();
  const auto integer = [&](size_t offset, size_t size) {
    uint64_t value = 0;
    for (size_t i = 0; i < size; ++i) {
      value = (value << 8) | static_cast<unsigned char>(bytes.at(offset + i));
    }
    return value;
  };
  std::vector<uint16_t> types;
  std::vector<std::vector<Point>> coordinates;
  for (size_t pos = 0; pos < bytes.size();) {
    ASSERT_GE(bytes.size() - pos, 4u);
    const size_t length = integer(pos, 2);
    ASSERT_GE(length, 4u);
    ASSERT_EQ(length % 2, 0u);
    ASSERT_LE(length, bytes.size() - pos);
    const auto type = static_cast<uint16_t>(integer(pos + 2, 2));
    types.push_back(type);
    const size_t payload = pos + 4;
    switch (type) {
      case 0x0002:
        EXPECT_EQ(integer(payload, 2), 600u);
        break;
      case 0x0102:
        EXPECT_EQ(integer(payload, 6), 0x007e000b001d);
        break;
      case 0x0206:
        EXPECT_EQ(bytes.substr(payload, length - 4), std::string("ecc\0", 4));
        break;
      case 0x0305:
        EXPECT_EQ(integer(payload, 8), 0x3e4189374bc6a7f0);
        EXPECT_EQ(integer(payload + 8, 8), 0x3944b82fa09b5a54);
        break;
      case 0x0d02:
        EXPECT_EQ(integer(payload, 2), 7u);
        break;
      case 0x0f03:
        EXPECT_EQ(integer(payload, 4), 8u);
        break;
      case 0x1003: {
        ASSERT_EQ((length - 4) % 8, 0u);
        auto& points = coordinates.emplace_back();
        for (size_t point = payload; point < pos + length; point += 8) {
          points.push_back({std::bit_cast<int32_t>(static_cast<uint32_t>(integer(point, 4))),
                            std::bit_cast<int32_t>(static_cast<uint32_t>(integer(point + 4, 4)))});
        }
        break;
      }
      case 0x1206:
        EXPECT_EQ(bytes.substr(payload, length - 4), std::string("child\0", 6));
        break;
      case 0x1302:
        EXPECT_EQ(integer(payload, 4), 0x00020003u);
        break;
      case 0x1906:
        EXPECT_EQ(bytes.substr(payload, length - 4), std::string("label\0", 6));
        break;
      case 0x1a01:
        EXPECT_EQ(integer(payload, 2), 0x8000u);
        break;
      case 0x1c05:
        EXPECT_EQ(integer(payload, 8), 0xc25a000000000000);
        break;
    }
    pos += length;
  }

  EXPECT_EQ(types, (std::vector<uint16_t>{0x0002, 0x0102, 0x0206, 0x0305, 0x0502, 0x0606, 0x0800, 0x0d02, 0x0e02, 0x1003,
                                          0x1100, 0x0900, 0x0d02, 0x0e02, 0x0f03, 0x1003, 0x1100, 0x0c00, 0x0d02, 0x1602,
                                          0x1003, 0x1906, 0x1100, 0x0700, 0x0502, 0x0606, 0x0a00, 0x1206, 0x1a01, 0x1c05,
                                          0x1003, 0x1100, 0x0b00, 0x1206, 0x1302, 0x1003, 0x1100, 0x0700, 0x0400}));
  EXPECT_EQ(coordinates, (std::vector<std::vector<Point>>{{{-20, -10}, {30, -10}, {30, 20}, {-20, 20}, {-20, -10}},
                                                          {{-5, 0}, {-5, 15}, {5, 15}},
                                                          {{0, 0}},
                                                          {{-50, 80}},
                                                          {{0, 0}, {40, 0}, {0, 60}}}));
}

TEST(GdsWriterTest, LoadsLayerMapAndResolvesPurposes)
{
  const auto path = std::filesystem::current_path() / "GdsWriterTest.layers.map";
  {
    std::ofstream out(path);
    out << "# technology map\nM1 drawing 10 2\nM1 PIN,VIA 11 3 # exact\nM2 ALL 65535 65535\n";
  }
  GdsLayerMap map;
  const bool loaded = map.load(path.string());
  std::filesystem::remove(path);
  ASSERT_TRUE(loaded) << map.error();
  GdsLayerMapValue entry;
  ASSERT_TRUE(map.resolve(" m1 ", "pin", entry));
  EXPECT_EQ(entry.layer, 11u);
  EXPECT_EQ(entry.datatype, 3u);
  ASSERT_TRUE(map.resolve("M1", "net", entry));
  EXPECT_EQ(entry.layer, 10u);
  EXPECT_EQ(entry.datatype, 2u);
  ASSERT_TRUE(map.resolve("M2", "net", entry));
  EXPECT_EQ(entry.layer, 65535u);
  EXPECT_EQ(entry.datatype, 65535u);
  EXPECT_FALSE(map.resolve("M3", "drawing", entry));
}

}  // namespace
}  // namespace ecc::gds
