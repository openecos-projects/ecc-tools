// SPDX-License-Identifier: MulanPSL-2.0

#include <gtest/gtest.h>

#include <cstdint>
#include <limits>
#include <string>
#include <vector>

#include "common/SymbolTable.h"

namespace eccdb {
namespace {

TEST(SymbolTableTest, InternsExactBytesAndReservesZeroForInvalid)
{
  SymbolTable table;
  EXPECT_EQ(table.intern(""), SymbolId::kInvalid);
  EXPECT_EQ(table.find(""), SymbolId::kInvalid);
  EXPECT_EQ(table.count(), 0u);
  EXPECT_FALSE(table.valid(SymbolId::kInvalid));
  EXPECT_FALSE(table.valid(static_cast<SymbolId>(1)));
  EXPECT_TRUE(table.view(static_cast<SymbolId>(1)).empty());

  const auto id = table.intern("VDD");
  const auto with_null = table.intern(std::string_view{"VD\0D", 4});
  EXPECT_EQ(table.count(), 2u);
  EXPECT_EQ(table.intern(std::string{"VDD"}), id);
  EXPECT_EQ(table.find("VDD"), id);
  EXPECT_EQ(table.find("vdd"), SymbolId::kInvalid);
  EXPECT_NE(with_null, id);
  EXPECT_EQ(table.view(with_null), (std::string_view{"VD\0D", 4}));
  EXPECT_TRUE(table.valid(id));
}

TEST(SymbolTableTest, RejectsMalformedBulkDataWithoutPublishingPartialSymbols)
{
  SymbolTable table;
  const std::string bytes = "ABAB";
  const auto reject = [&](const std::vector<SymbolTable::Range>& ranges) {
    EXPECT_THROW(table.importBulk(bytes, ranges), std::invalid_argument);
    EXPECT_EQ(table.count(), 0u);
    EXPECT_EQ(table.find("AB"), SymbolId::kInvalid);
  };
  reject({});
  reject({{1, 0}, {0, 4}});
  reject({{0, 1}, {0, 4}});
  reject({{0, 0}, {0, 2}, {2, 0}});
  reject({{0, 0}, {0, 2}, {2, 3}});
  reject({{0, 0}, {0, 2}, {2, 2}});
  reject({{0, 0}, {0, 2}});

  const std::vector<SymbolTable::Range> valid{{0, 0}, {0, 2}, {2, 1}, {3, 1}};
  table.importBulk(bytes, valid);
  const auto first = table.find("AB");
  ASSERT_TRUE(table.valid(first));
  EXPECT_THROW(table.importBulk(bytes, valid), std::invalid_argument);
  EXPECT_EQ(table.count(), 3u);
  EXPECT_EQ(table.view(first), "AB");
}

TEST(SymbolTableTest, MaintainsAddressesAcrossNormalAndOversizeBlockGrowth)
{
  SymbolTable table;
  const auto first = table.intern("first");
  const auto first_data = table.view(first).data();
  const std::string full_block(SymbolTable::kBlockBytes, 'a');
  const std::string oversize(SymbolTable::kBlockBytes + 123, 'b');
  const auto full_block_id = table.intern(full_block);
  const auto oversize_id = table.intern(oversize);
  const auto oversize_data = table.view(oversize_id).data();
  table.reserve(1024, 32 * SymbolTable::kBlockBytes);
  for (unsigned i = 0; i < 1024; ++i) {
    const auto name = std::to_string(i) + std::string(2048, 'x');
    EXPECT_EQ(table.view(table.intern(name)), name);
  }
  EXPECT_EQ(table.view(first).data(), first_data);
  EXPECT_EQ(table.view(first), "first");
  EXPECT_EQ(table.view(full_block_id), full_block);
  EXPECT_EQ(table.find(oversize), oversize_id);
  EXPECT_EQ(table.view(oversize_id).data(), oversize_data);
  EXPECT_EQ(table.view(oversize_id), oversize);
}

TEST(SymbolTableTest, ExportsAndImportsAContiguousArenaInIdOrder)
{
  SymbolTable table;
  table.reserve(32, 512);
  EXPECT_EQ(table.count(), 0u);
  const auto ground = table.intern("VSS");
  const auto power = table.intern("VDD");
  const std::string long_name(70000, 'L');
  const auto large = table.intern(long_name);
  const auto bulk = table.exportBulk();
  ASSERT_EQ(bulk.ranges.size(), 4u);
  EXPECT_EQ(bulk.ranges[0].length, 0u);
  EXPECT_EQ(bulk.ranges[1].offset, 0u);
  EXPECT_EQ(bulk.ranges[2].offset, 3u);
  EXPECT_EQ(bulk.ranges[3].offset, 6u);
  EXPECT_EQ((std::string_view{bulk.bytes.data(), 6}), "VSSVDD");

  SymbolTable restored;
  auto invalid = bulk.ranges;
  ++invalid[1].offset;
  EXPECT_THROW(restored.importBulk(bulk.bytes, invalid), std::invalid_argument);
  EXPECT_EQ(restored.count(), 0u);
  restored.importBulk(bulk.bytes, bulk.ranges);
  EXPECT_EQ(restored.count(), 3u);
  EXPECT_EQ(restored.find("VSS"), ground);
  EXPECT_EQ(restored.find("VDD"), power);
  EXPECT_EQ(restored.view(large), long_name);
  EXPECT_EQ(restored.exportBulk().bytes, bulk.bytes);
  const auto* address = restored.view(ground).data();
  EXPECT_EQ(restored.view(restored.intern("new")), "new");
  EXPECT_EQ(restored.view(ground).data(), address);
}

TEST(SymbolTableTest, EmptyAndEmbeddedNullArenasSurviveRejectedRangesAndCallerReuse)
{
  SymbolTable table;
  const auto empty = table.exportBulk();
  ASSERT_EQ(empty.ranges.size(), 1u);
  ASSERT_TRUE(empty.bytes.empty());
  table.importBulk(empty.bytes, empty.ranges);
  EXPECT_EQ(table.count(), 0u);
  std::vector<char> bytes{'A', '\0', 'B', 'A', 'B'};
  std::vector<SymbolTable::Range> ranges{{0, 0}, {0, 3}, {3, 2}};
  for (const auto invalid : {SymbolTable::Range{std::numeric_limits<uint64_t>::max(), 2},
                             SymbolTable::Range{3, std::numeric_limits<uint32_t>::max()}, SymbolTable::Range{2, 2}}) {
    auto damaged = ranges;
    damaged.back() = invalid;
    EXPECT_THROW(table.importBulk(bytes, damaged), std::invalid_argument);
    EXPECT_EQ(table.count(), 0u);
    EXPECT_EQ(table.find(std::string_view{"A\0B", 3}), SymbolId::kInvalid);
  }
  table.importBulk(bytes, ranges);
  bytes.assign(bytes.size(), 'X');
  ranges.clear();
  const auto embedded = static_cast<SymbolId>(1);
  const auto plain = static_cast<SymbolId>(2);
  EXPECT_EQ(table.view(embedded), (std::string_view{"A\0B", 3}));
  EXPECT_EQ(table.intern("AB"), plain);
  EXPECT_EQ(table.intern(table.view(embedded)), embedded);
  EXPECT_EQ(table.intern(table.view(embedded).substr(2)), static_cast<SymbolId>(3));
  EXPECT_EQ(table.exportBulk().bytes, (std::vector<char>{'A', '\0', 'B', 'A', 'B', 'B'}));
}

}  // namespace
}  // namespace eccdb
