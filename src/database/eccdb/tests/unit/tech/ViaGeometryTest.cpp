#include <gtest/gtest.h>

#include <cstdint>
#include <stdexcept>
#include <string_view>
#include <vector>

#include "tech/via_master/ViaCutPattern.h"

namespace eccdb {
namespace {

TEST(ViaArrayGeometryTest, CentersOddSpansAndChecksRowAndColumnBounds)
{
  const ViaArrayGeometry array{{10, -5}, 2, 3, {3, 5}, {1, 2}};
  EXPECT_EQ(array.cut(0, 0), (Rect{5, -11, 8, -6}));
  EXPECT_EQ(array.cut(1, 2), (Rect{13, -4, 16, 1}));
  EXPECT_EQ(array.enclosure(), (Rect{5, -11, 16, 1}));
  EXPECT_EQ(array.enclosure({2, 1}, {-1, 3}), (Rect{2, -9, 17, 5}));
  EXPECT_THROW((void) array.cut(2, 0), std::out_of_range);
  EXPECT_THROW((void) array.cut(0, 3), std::out_of_range);
}

TEST(ViaArrayGeometryTest, RejectsInvalidDimensionsAndChecksBothDbuExtremes)
{
  EXPECT_THROW(ViaArrayGeometry({}, 0, 1, {1, 1}, {}), std::invalid_argument);
  EXPECT_THROW(ViaArrayGeometry({}, 1, 0, {1, 1}, {}), std::invalid_argument);
  EXPECT_THROW(ViaArrayGeometry({}, 1, 1, {0, 1}, {}), std::invalid_argument);
  EXPECT_THROW(ViaArrayGeometry({}, 1, 1, {1, 0}, {}), std::invalid_argument);
  EXPECT_THROW(ViaArrayGeometry({}, 1, 1, {1, 1}, {-1, 0}), std::invalid_argument);
  EXPECT_THROW(ViaArrayGeometry({}, 1, 1, {1, 1}, {0, -1}), std::invalid_argument);
  EXPECT_THROW(ViaArrayGeometry({}, 1, UINT32_MAX, {2, 1}, {}), std::overflow_error);
  EXPECT_THROW(ViaArrayGeometry({}, UINT32_MAX, 1, {1, 2}, {}), std::overflow_error);
  const ViaArrayGeometry full{{-1, -1}, UINT32_MAX, UINT32_MAX, {1, 1}, {}};
  EXPECT_EQ(full.enclosure(), (Rect{INT32_MIN, INT32_MIN, INT32_MAX, INT32_MAX}));
  EXPECT_EQ(full.cut(UINT32_MAX - 1, UINT32_MAX - 1), (Rect{INT32_MAX - 1, INT32_MAX - 1, INT32_MAX, INT32_MAX}));
  EXPECT_THROW((void) full.enclosure({1, 0}), std::overflow_error);
  EXPECT_THROW((void) full.enclosure({}, {0, 1}), std::overflow_error);
  const ViaArrayGeometry shifted{{INT32_MAX, 0}, 1, 1, {1, 1}, {}};
  EXPECT_THROW((void) shifted.cut(0, 0), std::overflow_error);
}

TEST(ViaCutPatternTest, ReadsHexadecimalRepeatsAndBitOrderAcrossGroupsAndSuffixes)
{
  for (const auto pattern : {"2_R2a_1_A5", "2_R2a_1_A5_MR", "2_R2a_1_A5_MC"}) {
    SCOPED_TRACE(pattern);
    const auto decoded = detail::decodeViaCutPattern(pattern, 3, 8);
    ASSERT_TRUE(decoded);
    ASSERT_EQ(decoded->size(), 2u);
    EXPECT_EQ(decoded->front().count, 2u);
    EXPECT_EQ(decoded->front().columns, (std::vector<uint32_t>{0, 2, 4, 6}));
    EXPECT_EQ(decoded->back().count, 1u);
    EXPECT_EQ(decoded->back().columns, (std::vector<uint32_t>{0, 2, 5, 7}));
  }
  const auto clipped = detail::decodeViaCutPattern("a_RAF", 10, 5);
  ASSERT_TRUE(clipped);
  ASSERT_EQ(clipped->size(), 1u);
  EXPECT_EQ(clipped->front().count, 10u);
  EXPECT_EQ(clipped->front().columns, (std::vector<uint32_t>{0, 1, 2, 3, 4}));
}

TEST(ViaCutPatternTest, RejectsMalformedCountsRowsAndRepeatCommands)
{
  for (auto pattern : {"", "_MC", "vendor", "z_ff", "1z_ff", "100000000_ff", "0_ff", "3_ff", "2_", "2_ff_", "2_Ra", "2_R0f",
                       "2_Rxf", "2_!f", "2_gg", "2_GG", "2_z0", "2_f", "1_ff", "1_ff_1_", "1_ff_2_00"}) {
    SCOPED_TRACE(pattern);
    EXPECT_FALSE(detail::decodeViaCutPattern(pattern, 2, 8));
  }
}

TEST(ViaCutPatternTest, VisitsOnlySelectedCellsAndBoundsAndFallsBackForVendorNames)
{
  const ViaArrayGeometry array{{}, 3, 4, {2, 2}, {1, 1}};
  const auto collect = [&](std::string_view pattern, bool envelope) {
    std::vector<Rect> result;
    detail::visitViaCuts(array, 3, 4, pattern, envelope, [&](Rect rect) { result.push_back(rect); });
    return result;
  };
  EXPECT_EQ(collect("1_4_1_0_1_2", false), (std::vector{array.cut(0, 1), array.cut(2, 2)}));
  EXPECT_EQ(collect("1_4_1_0_1_2", true), std::vector{array.cut(0, 1).united(array.cut(2, 2))});
  EXPECT_EQ(collect("3_6", true), std::vector{array.cut(0, 1).united(array.cut(2, 2))});
  EXPECT_TRUE(collect("3_0", true).empty());
  EXPECT_TRUE(collect("3_0", false).empty());
  EXPECT_EQ(collect("vendor", true), std::vector{array.enclosure()});
  const auto fallback = collect("vendor", false);
  ASSERT_EQ(fallback.size(), 12u);
  EXPECT_EQ(fallback.front(), array.cut(0, 0));
  EXPECT_EQ(fallback[4], array.cut(1, 0));
  EXPECT_EQ(fallback.back(), array.cut(2, 3));
}

}
}
