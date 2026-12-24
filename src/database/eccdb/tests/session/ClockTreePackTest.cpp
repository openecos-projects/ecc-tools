// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include <gtest/gtest.h>

#include <cstddef>
#include <memory>
#include <string_view>
#include <thread>
#include <utility>

#include "../io/def/RoutedDefFixture.h"
#include "binary/v3/BinaryV3Archive.h"
#include "eccdb_db.h"
#include "eccdb_packs.h"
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

TEST(ClockTreePackTest, ReadsNativeBundleSlicesAndClearsTheLoadedPackThroughC)
{
  ChipSession session;
  session.design().globalStorage().setInfo({.name = "clocks", .database_units_per_micron = 1000});
  auto clock = std::make_unique<ClockTreePack>();
  clock->meta.stage = static_cast<uint16_t>(ClockTreeStage::kCts);
  clock->meta.status = static_cast<uint16_t>(ClockTreeStatus::kPartialTiming);
  clock->meta.dbu_per_micron = 1000;
  clock->meta.temperature_c = 25.5;
  clock->strings = "clku1CKslow";
  clock->clocks.push_back({.clock_id = 23, .root_node_count = 1, .node_count = 2, .edge_count = 1, .sink_count = 1,
                           .flags = kClockNameValid | kClockRootsValid | kClockTopologyValid, .name_size = 3});
  clock->roots.push_back(0);
  clock->nodes.push_back({.node_id = 0, .clock_id = 23, .flags = kClockNodeRoot});
  clock->nodes.push_back({.node_id = 1, .clock_id = 23, .flags = kClockNodeSink | kClockNodePositionValid,
                          .instance_offset = 3, .instance_size = 2, .pin_offset = 5, .pin_size = 2, .x = -30, .y = 70});
  clock->edges.push_back({.edge_id = 5, .from_node = 0, .to_node = 1, .net_size = 3, .object_ref = 123});
  clock->timing.push_back({.node_id = 1, .flags = kClockTimingArrivalValid | kClockTimingSlewValid | kClockTimingPredecessorValid,
                           .predecessor_node = 0, .arrival_ns = 1.25, .slew_ns = 0.125, .scenario_offset = 7, .scenario_size = 4});
  session.attachPack(std::move(clock));
  test::TemporaryDirectory temporary;
  const auto path = temporary.path("clock.v3");
  binary_v3::BinaryV3Archive::save(path, session);
  eccdb_db_t* database = nullptr;
  ASSERT_EQ(eccdb_open_binary_v3(path.string().c_str(), ECCDB_LOAD_GLOBAL_ONLY, nullptr, nullptr, &database), ECCDB_OK)
      << eccdb_last_error_message();
  const std::unique_ptr<eccdb_db_t, decltype(&eccdb_close)> owner(database, eccdb_close);
  eccdb_clock_tree_summary_t summary{};
  ASSERT_EQ(eccdb_clock_tree_pack_summary(database, &summary), ECCDB_OK);
  EXPECT_EQ(summary.dbu_per_micron, 1000u);
  EXPECT_EQ(summary.temperature_c, 25.5);
  EXPECT_EQ(summary.clock_count, 1u);
  EXPECT_EQ(summary.root_count, 1u);
  EXPECT_EQ(summary.node_count, 2u);
  EXPECT_EQ(summary.edge_count, 1u);
  EXPECT_EQ(summary.timing_count, 1u);
  eccdb_clock_t record{};
  ASSERT_EQ(eccdb_clock_tree_pack_clocks(database, 0, 1, &record), ECCDB_OK);
  EXPECT_EQ(record.clock_id, 23u);
  EXPECT_EQ(std::string_view(record.name.data, record.name.len), "clk");
  EXPECT_EQ(record.diagnostics.len, 0u);
  uint32_t root = UINT32_MAX;
  ASSERT_EQ(eccdb_clock_tree_pack_roots(database, 0, 1, &root), ECCDB_OK);
  EXPECT_EQ(root, 0u);
  eccdb_clock_node_t sink{};
  ASSERT_EQ(eccdb_clock_tree_pack_nodes(database, 1, 1, &sink), ECCDB_OK);
  EXPECT_EQ(sink.node_id, 1u);
  EXPECT_EQ(sink.position.x, -30);
  EXPECT_EQ(sink.position.y, 70);
  EXPECT_EQ(std::string_view(sink.instance.data, sink.instance.len), "u1");
  EXPECT_EQ(std::string_view(sink.pin.data, sink.pin.len), "CK");
  EXPECT_EQ(eccdb_clock_tree_pack_nodes(database, 2, 1, &sink), ECCDB_ERR_NOT_FOUND);
  EXPECT_EQ(eccdb_clock_tree_pack_nodes(database, 2, 0, nullptr), ECCDB_OK);
  eccdb_clock_edge_t edge{};
  ASSERT_EQ(eccdb_clock_tree_pack_edges(database, 0, 1, &edge), ECCDB_OK);
  EXPECT_EQ(edge.from_node, root);
  EXPECT_EQ(edge.to_node, 1u);
  EXPECT_EQ(edge.object_ref, 123u);
  EXPECT_EQ(std::string_view(edge.net.data, edge.net.len), "clk");
  eccdb_clock_timing_t timing{};
  ASSERT_EQ(eccdb_clock_tree_pack_timings(database, 0, 1, &timing), ECCDB_OK);
  EXPECT_EQ(timing.predecessor_node, root);
  EXPECT_EQ(timing.arrival_ns, 1.25);
  EXPECT_EQ(timing.slew_ns, 0.125);
  EXPECT_EQ(std::string_view(timing.scenario.data, timing.scenario.len), "slow");
  const auto revision = eccdb_revision(database);
  EXPECT_EQ(eccdb_clock_tree_pack_clear(database), ECCDB_OK);
  EXPECT_EQ(eccdb_revision(database), revision + 1);
  ASSERT_EQ(eccdb_clock_tree_pack_summary(database, &summary), ECCDB_OK);
  EXPECT_EQ(summary.node_count, 0u);
  EXPECT_EQ(eccdb_clock_tree_pack_clocks(database, 0, 1, &record), ECCDB_ERR_NOT_FOUND);
  ASSERT_NE(session.findPack<ClockTreePack>(), nullptr);
  EXPECT_EQ(session.findPack<ClockTreePack>()->nodes.size(), 2u);
}

TEST(ClockTreePackTest, RejectsConcurrentCReadsDuringAnotherThreadsTransaction)
{
  eccdb_db_t* database = nullptr;
  ASSERT_EQ(eccdb_create_empty(&database), ECCDB_OK);
  const std::unique_ptr<eccdb_db_t, decltype(&eccdb_close)> owner(database, eccdb_close);
  eccdb_tx_t* transaction = nullptr;
  ASSERT_EQ(eccdb_tx_begin(database, &transaction), ECCDB_OK);
  eccdb_clock_tree_summary_t summary{};
  ASSERT_EQ(eccdb_clock_tree_pack_summary(database, &summary), ECCDB_OK);
  std::thread reader([&] {
    eccdb_clock_tree_summary_t blocked{};
    EXPECT_EQ(eccdb_clock_tree_pack_summary(database, &blocked), ECCDB_ERR_CONFLICT);
    EXPECT_NE(eccdb_last_error_message()[0], '\0');
  });
  reader.join();
  EXPECT_EQ(eccdb_last_error_message()[0], '\0');
  EXPECT_EQ(eccdb_tx_commit(transaction), ECCDB_OK);
  EXPECT_EQ(eccdb_clock_tree_pack_summary(database, &summary), ECCDB_OK);
}

}  // namespace
}  // namespace eccdb
