// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include <gtest/gtest.h>

#include <algorithm>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

#include "../io/def/RoutedDefFixture.h"
#include "binary/v3/BinaryV3Archive.h"
#include "binary/v3/ChunkData.h"
#include "database/Database.h"
#include "eccdb_db.h"
#include "eccdb_design.h"
#include "session/ChipSession.h"
#include "session/ClockTreePack.h"
#include "session/OpaqueDomainPack.h"
#include "session/SignoffDrcPack.h"

namespace eccdb {

TEST(ChipSessionTest, CoordinatesStoreLifetimesAndPackOwnership)
{
  ChipSession session;
  EXPECT_EQ(&session.design().techRegistry(), &session.technology().techRegistry());
  EXPECT_EQ(&session.design().libraryRegistry(), &session.library().libraryRegistry());
  EXPECT_EQ(&session.symbols(), &session.design().designRegistry().symbols());
  EXPECT_EQ(session.findPack<ClockTreePack>(), nullptr);

  auto clock = std::make_unique<ClockTreePack>();
  auto* attached = clock.get();
  clock->nodes.push_back({.node_id = 42});
  EXPECT_EQ(session.attachPack(std::move(clock)), nullptr);
  EXPECT_TRUE(session.hasPack(DomainPackKind::kClockTree));
  EXPECT_EQ(std::as_const(session).findPack<ClockTreePack>(), attached);
  attached->markChanged();
  EXPECT_EQ(attached->epoch(), 1u);
  attached->clear();
  EXPECT_EQ(attached->epoch(), 2u);
  EXPECT_TRUE(attached->nodes.empty());

  auto signoff = std::make_unique<SignoffDrcPack>();
  signoff->violations.push_back({.type = session.symbols().intern("minimum spacing"), .net_indices = {-1, 7}});
  EXPECT_EQ(session.attachPack(std::move(signoff)), nullptr);
  EXPECT_EQ(session.findPack<SignoffDrcPack>()->violations.front().net_indices, (std::vector<int32_t>{-1, 7}));

  const auto previous = session.attachPack(std::make_unique<ClockTreePack>());
  EXPECT_EQ(previous.get(), attached);
  EXPECT_NE(session.removePack(DomainPackKind::kClockTree), nullptr);
  EXPECT_FALSE(session.hasPack(DomainPackKind::kClockTree));
  EXPECT_THROW(session.attachPack(nullptr), std::invalid_argument);
}

TEST(ChipSessionTest, DetachedOpaquePacksKeepIndependentPayloadsAndEpochs)
{
  ChipSession session;
  const auto& read = std::as_const(session);
  EXPECT_EQ(&read.context().design(), &read.design());
  EXPECT_EQ(read.context().technology(), &read.technology());
  EXPECT_EQ(read.context().library(), &read.library());
  const auto revision = read.context().revision();
  auto attach = [&](auto pack) {
    pack->payload = {'a', '\0', 'b'};
    EXPECT_EQ(session.attachPack(std::move(pack)), nullptr);
  };
  attach(std::make_unique<TimingPack>());
  attach(std::make_unique<ParasiticPack>());
  attach(std::make_unique<PowerPack>());
  const auto clear = [&](auto* pack) {
    ASSERT_NE(pack, nullptr);
    const auto kind = pack->kind();
    const auto detached = session.removePack(kind);
    ASSERT_EQ(detached.get(), pack);
    EXPECT_FALSE(read.hasPack(kind));
    EXPECT_EQ(pack->payload, (std::vector<char>{'a', '\0', 'b'}));
    detached->clear();
    EXPECT_TRUE(pack->payload.empty());
    EXPECT_EQ(detached->epoch(), 1u);
    EXPECT_EQ(session.removePack(kind), nullptr);
  };
  clear(read.findPack<TimingPack>());
  clear(read.findPack<ParasiticPack>());
  clear(read.findPack<PowerPack>());
  EXPECT_EQ(read.context().revision(), revision);
}

TEST(ChipSessionTest, RejectsDesignBinaryPathAliasesBeforeWritingAnyDomain)
{
  ChipSession session;
  session.design().globalStorage().setInfo({.name = "separate", .database_units_per_micron = 1000});
  test::TemporaryDirectory files;
  const auto technology = files.write("tech.bin", "original technology");
  const auto library = files.write("lib.bin", "original library");
  for (const auto& alias : {files.path("./tech.bin"), files.path("./lib.bin")}) {
    SCOPED_TRACE(alias.string());
    EXPECT_THROW(Database::writeBinary(session, {technology, library, alias}), std::invalid_argument);
    EXPECT_EQ(test::read(technology), "original technology");
    EXPECT_EQ(test::read(library), "original library");
  }

  const BinaryFiles distinct{technology, library, files.path("design.bin")};
  Database::writeBinary(session, distinct);
  const auto restored = Database::open({.input = BinaryInput{distinct}});
  EXPECT_EQ(restored.context().design().globalStorage().info().name, "separate");
}

TEST(ChipSessionTest, GlobalOnlyBundleValidatesDesignNameRangeThroughC)
{
  using namespace binary_v3;
  using enum BinaryV3ChunkType;
  ChipSession session;
  session.design().globalStorage().setInfo({.name = "top", .database_units_per_micron = 1000});
  test::TemporaryDirectory files;
  const auto source = files.path("source.v3");
  const auto bundle = BinaryV3Archive::save(source, session);
  BinaryV3Reader reader(source);
  const auto name = binary_v3::detail::ChunkView(reader.read(kDesignGlobalPod).bytes).at<DesignGlobalPod>().design_name_sym;
  auto chunks = reader.load();
  const auto symbols = std::ranges::find_if(chunks, [](const auto& chunk) {
    return chunk.entry.chunk_type == static_cast<uint32_t>(kSymbolTable);
  });
  ASSERT_NE(symbols, chunks.end());
  const binary_v3::detail::ChunkView view(symbols->bytes);
  const auto header = view.at<SymbolTableHeader>();
  ASSERT_LT(name, header.ranges.count);
  const auto position = header.ranges.offset + uint64_t{name} * header.ranges.stride;
  const auto original = view.at<SymbolRange>(position);
  const auto path = files.path("name.v3");
  eccdb_db_t* database = nullptr;
  const auto openWithRange = [&](SymbolRange range) {
    std::memcpy(symbols->bytes.data() + position, &range, sizeof(range));
    BinaryV3Writer::write(path, BinaryDomainKind::kBundle, chunks, {BinaryCodec::kNone}, bundle.dep_tech_hash, bundle.dep_lib_hash);
    return eccdb_open_binary_v3(path.string().c_str(), ECCDB_LOAD_GLOBAL_ONLY, nullptr, nullptr, &database);
  };
  for (const auto offset : {header.arena.size + 1, header.arena.size}) {
    SCOPED_TRACE(offset);
    EXPECT_EQ(openWithRange({.offset = offset, .length = 1}), ECCDB_ERR_SCHEMA_MISMATCH);
    const std::unique_ptr<eccdb_db_t, decltype(&eccdb_close)> owner(database, eccdb_close);
    ASSERT_EQ(database, nullptr);
  }
  ASSERT_EQ(openWithRange(original), ECCDB_OK) << eccdb_last_error_message();
  const std::unique_ptr<eccdb_db_t, decltype(&eccdb_close)> owner(database, eccdb_close);
  eccdb_design_info_t info{};
  ASSERT_EQ(eccdb_design_info(database, &info), ECCDB_OK);
  ASSERT_NE(info.name.data, nullptr);
  EXPECT_EQ(std::string_view(info.name.data, info.name.len), "top");
}

TEST(ChipSessionTest, GlobalOnlyBundleExposesVerticalDieAndCoreBoundsThroughC)
{
  ChipSession session;
  auto& global = session.design().globalStorage();
  global.setInfo({.name = "vertical", .database_units_per_micron = 1000});
  global.setDieArea({.boundary = {{3, 0}, {3, 10}}});
  session.design().floorplanStorage().setCoreArea({.boundary = {{3, 1}, {3, 9}}});
  test::TemporaryDirectory files;
  const auto path = files.path("vertical.v3");
  binary_v3::BinaryV3Archive::save(path, session);

  eccdb_db_t* database = nullptr;
  ASSERT_EQ(eccdb_open_binary_v3(path.string().c_str(), ECCDB_LOAD_GLOBAL_ONLY, nullptr, nullptr, &database), ECCDB_OK)
      << eccdb_last_error_message();
  const std::unique_ptr<eccdb_db_t, decltype(&eccdb_close)> owner(database, eccdb_close);
  eccdb_rect_t die{};
  ASSERT_EQ(eccdb_die_bounds(database, &die), ECCDB_OK);
  EXPECT_EQ(die.ll_x, 3);
  EXPECT_EQ(die.ll_y, 0);
  EXPECT_EQ(die.ur_x, 3);
  EXPECT_EQ(die.ur_y, 10);
  eccdb_rect_t core{};
  ASSERT_EQ(eccdb_core_bounds(database, &core), ECCDB_OK);
  EXPECT_EQ(core.ll_x, 3);
  EXPECT_EQ(core.ll_y, 1);
  EXPECT_EQ(core.ur_x, 3);
  EXPECT_EQ(core.ur_y, 9);
}

TEST(ChipSessionTest, FullBundleCountsOnlyLiveWireSegmentsThroughC)
{
  ChipSession session;
  session.design().globalStorage().setInfo({.name = "routes", .database_units_per_micron = 1000});
  const auto layer = session.technology().createRoutingLayer({.name = "M1"}, {.direction = TechRoutingDirection::kHorizontal, .width = 2});
  const auto net = session.design().netlistStorage().createNet({.name = "signal"});
  auto& routing = session.design().routingStorage();
  const auto wire = routing.createWire({.net = net});
  const auto addSegment = [&](int32_t start, int32_t end) {
    return routing.createShape(wire, {.layer = layer,
                                      .geometry = DesignRouteSegment{.begin = {.position = {start, 0}}, .end = {.position = {end, 0}}}});
  };
  const auto first = addSegment(0, 10);
  const auto second = addSegment(10, 20);
  ASSERT_TRUE(routing.destroyShape(first));
  ASSERT_TRUE(routing.contains(second));
  test::TemporaryDirectory files;
  const auto path = files.path("routes.v3");
  binary_v3::BinaryV3Archive::save(path, session);

  eccdb_db_t* database = nullptr;
  ASSERT_EQ(eccdb_open_binary_v3(path.string().c_str(), ECCDB_LOAD_FULL, nullptr, nullptr, &database), ECCDB_OK)
      << eccdb_last_error_message();
  const std::unique_ptr<eccdb_db_t, decltype(&eccdb_close)> owner(database, eccdb_close);
  uint64_t segments = 0;
  ASSERT_EQ(eccdb_compact_segment_count(database, &segments), ECCDB_OK);
  EXPECT_EQ(segments, 1u);
}

}  // namespace eccdb
