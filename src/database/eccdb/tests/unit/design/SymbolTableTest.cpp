// SPDX-License-Identifier: MulanPSL-2.0

#include <gtest/gtest.h>

#include <string>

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

}  // namespace
}  // namespace eccdb
