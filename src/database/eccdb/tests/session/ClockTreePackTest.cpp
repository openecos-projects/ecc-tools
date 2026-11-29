// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include <gtest/gtest.h>

#include <cstddef>
#include <memory>
#include <utility>

#include "session/ChipSession.h"
#include "session/ClockTreePack.h"

namespace eccdb {
namespace {

TEST(ClockTreePackTest, PreservesVersionOneRecordLayout)
{
  EXPECT_EQ(sizeof(ClockTreeMetaRecord), 96u);
  EXPECT_EQ(offsetof(ClockTreeMetaRecord, node_count), 16u);
  EXPECT_EQ(offsetof(ClockTreeMetaRecord, temperature_c), 48u);
  EXPECT_EQ(offsetof(ClockTreeMetaRecord, producer_fingerprint), 88u);
  EXPECT_EQ(sizeof(ClockRecord), 64u);
  EXPECT_EQ(offsetof(ClockRecord, flags), 36u);
  EXPECT_EQ(offsetof(ClockRecord, name_offset), 40u);
  EXPECT_EQ(offsetof(ClockRecord, reserved1), 56u);
  EXPECT_EQ(sizeof(ClockNodeRecord), 56u);
  EXPECT_EQ(offsetof(ClockNodeRecord, flags), 9u);
  EXPECT_EQ(offsetof(ClockNodeRecord, owner_index), 12u);
  EXPECT_EQ(offsetof(ClockNodeRecord, x), 40u);
  EXPECT_EQ(sizeof(ClockEdgeRecord), 40u);
  EXPECT_EQ(offsetof(ClockEdgeRecord, flags), 14u);
  EXPECT_EQ(offsetof(ClockEdgeRecord, object_ref), 32u);
  EXPECT_EQ(sizeof(ClockTimingRecord), 48u);
  EXPECT_EQ(offsetof(ClockTimingRecord, predecessor_node), 8u);
  EXPECT_EQ(offsetof(ClockTimingRecord, arrival_ns), 16u);
  EXPECT_EQ(offsetof(ClockTimingRecord, scenario_offset), 32u);
  EXPECT_EQ(ClockRecord{}.master_clock_id, UINT32_MAX);
  EXPECT_EQ(ClockNodeRecord{}.owner_index, UINT32_MAX);
  EXPECT_EQ(ClockTimingRecord{}.predecessor_node, UINT32_MAX);
}

TEST(ClockTreePackTest, AttachesFindsAndClearsAllRecords)
{
  ChipSession session;
  EXPECT_EQ(session.findPack<ClockTreePack>(), nullptr);
  auto clock = std::make_unique<ClockTreePack>();
  clock->meta = {.schema_version = 42, .stage = static_cast<uint16_t>(ClockTreeStage::kCts), .clock_count = 1};
  clock->clocks.push_back({.clock_id = 23, .flags = kClockRootsValid});
  clock->roots.push_back(7);
  clock->nodes.push_back({.node_id = 7, .clock_id = 23, .flags = kClockNodeRoot});
  clock->edges.push_back({.edge_id = 3, .from_node = 7, .to_node = 9});
  clock->timing.push_back({.node_id = 7, .flags = kClockTimingArrivalValid, .arrival_ns = 1.5});
  clock->strings = "clk";
  const auto* attached = clock.get();

  EXPECT_EQ(session.attachPack(std::move(clock)), nullptr);
  EXPECT_TRUE(session.hasPack(DomainPackKind::kClockTree));
  EXPECT_EQ(std::as_const(session).findPack<ClockTreePack>(), attached);
  auto* found = session.findPack<ClockTreePack>();
  ASSERT_EQ(found, attached);
  EXPECT_EQ(found->roots.front(), 7u);
  EXPECT_EQ(found->timing.front().arrival_ns, 1.5);
  found->markChanged();
  EXPECT_EQ(found->epoch(), 1u);

  found->clear();
  EXPECT_EQ(found->epoch(), 2u);
  EXPECT_EQ(found->meta.schema_version, 1u);
  EXPECT_EQ(found->meta.stage, static_cast<uint16_t>(ClockTreeStage::kUnknown));
  EXPECT_EQ(found->meta.clock_count, 0u);
  EXPECT_TRUE(found->clocks.empty());
  EXPECT_TRUE(found->roots.empty());
  EXPECT_TRUE(found->nodes.empty());
  EXPECT_TRUE(found->edges.empty());
  EXPECT_TRUE(found->timing.empty());
  EXPECT_TRUE(found->strings.empty());

  EXPECT_EQ(session.attachPack(std::make_unique<ClockTreePack>()).get(), attached);
  EXPECT_NE(session.removePack(DomainPackKind::kClockTree), nullptr);
  EXPECT_FALSE(session.hasPack(DomainPackKind::kClockTree));
}

}  // namespace
}  // namespace eccdb
