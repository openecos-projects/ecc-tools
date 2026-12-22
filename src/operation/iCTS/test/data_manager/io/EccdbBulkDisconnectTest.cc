// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
// Verify both sides of the native endpoint relationship. ECCDB stores a
// regular and a special net ID independently, without cached pin net names.
#include <algorithm>
#include <array>
#include <cstddef>
#include <stdexcept>
#include <string>
#include <vector>

#include "EccdbFixture.hh"
#include "gtest/gtest.h"
#include "library/cell_master/model/CellMasterComponents.h"
#include "library/master_term/model/MasterTermComponents.h"
#include "service/connectivity/ConnectivityService.h"
#include "service/instance/InstanceService.h"
#include "session/ChipSession.h"

namespace icts_test {
namespace {

class EccdbBulkDisconnectTest : public testing::Test
{
 protected:
  auto createSink() -> eccdb::DesignInstanceId
  {
    auto& lib = db.library();
    const auto master = lib.cellMasterStorage().createCellMaster({.name = "SINK", .type = eccdb::LibraryCellMasterType::kCore, .width = 10, .height = 10});
    for (const auto* name : {"A", "B"}) {
      EXPECT_TRUE(lib.masterTermStorage().createMasterTerm(
          master, {.name = name, .direction = eccdb::LibraryMasterTermDirection::kInput, .use = eccdb::LibraryMasterTermUse::kSignal}));
    }
    return instances.create({.name = "u_sink", .master = master});
  }

  auto createPins(eccdb::DesignNetId net, std::size_t count) -> std::vector<eccdb::DesignBlockTermId>
  {
    std::vector<eccdb::DesignBlockTermId> pins;
    for (std::size_t index = 0; index < count; ++index) {
      const auto pin = connectivity.createBlockTerm({.name = "P" + std::to_string(index)});
      connectivity.connect(pin, net);
      EXPECT_EQ(storage.blockTerm(pin).net, net);
      pins.push_back(pin);
    }
    EXPECT_EQ(storage.blockTerms(net).size(), count);
    return pins;
  }

  icts::test::EccdbFixture db;
  eccdb::ConnectivityService connectivity{db.context()};
  eccdb::InstanceService instances{db.context()};
  const eccdb::DesignNetlistStorage& storage = db.design().netlistStorage();
  const eccdb::DesignNetId clock_net = connectivity.createNet({.name = "clk", .use = eccdb::DesignSignalUse::kClock});
};

TEST_F(EccdbBulkDisconnectTest, ClearPinRefsPreservesBorrowedPinsAndResetsMembership)
{
  const auto pins = createPins(clock_net, 40);
  const auto sink = createSink();
  const auto input = storage.findInstanceTerm(sink, "A");
  ASSERT_TRUE(input);
  connectivity.connect(input, clock_net);
  ASSERT_EQ(storage.instanceTerm(input).net, clock_net);
  connectivity.disconnectAll(clock_net);
  EXPECT_TRUE(storage.blockTerms(clock_net).empty());
  EXPECT_TRUE(storage.instanceTerms(clock_net).empty());
  EXPECT_FALSE(storage.instanceTerm(input).net);
  EXPECT_EQ(storage.findInstanceTerm(sink, "A"), input);
  connectivity.connect(input, clock_net);
  ASSERT_EQ(storage.instanceTerms(clock_net).size(), 1U);
  EXPECT_EQ(storage.instanceTerms(clock_net).front(), input);
  EXPECT_EQ(storage.blockTerm(pins.front()).name, "P0");
  EXPECT_EQ(storage.blockTerm(pins.back()).name, "P39");
  for (const auto pin : pins) {
    EXPECT_FALSE(storage.blockTerm(pin).net);
    EXPECT_EQ(storage.findBlockTerm(storage.blockTerm(pin).name), pin);
    connectivity.connect(pin, clock_net);
    EXPECT_EQ(storage.blockTerm(pin).net, clock_net);
  }
  EXPECT_EQ(storage.blockTerms(clock_net).size(), pins.size());
  connectivity.connect(pins.back(), clock_net);
  EXPECT_EQ(storage.blockTerms(clock_net).size(), pins.size());
  EXPECT_EQ(std::ranges::count(storage.blockTerms(clock_net), pins.back()), 1);
}

TEST_F(EccdbBulkDisconnectTest, InstanceNameIndexAndBorrowedIdentitySurviveRename)
{
  const auto sink = createSink();
  const auto pin = storage.findInstanceTerm(sink, "A");
  ASSERT_TRUE(pin);
  const auto master = storage.instance(sink).master;
  connectivity.connect(pin, clock_net);
  connectivity.connect(pin, clock_net);
  ASSERT_EQ(storage.instanceTerms(clock_net).size(), 1U);
  EXPECT_EQ(storage.instanceTerm(storage.instanceTerms(clock_net).front()).instance, sink);
  EXPECT_THROW(static_cast<void>(instances.create({.name = "u_sink", .master = master})), std::invalid_argument);
  EXPECT_EQ(storage.findInstance("u_sink"), sink);
  EXPECT_EQ(storage.instanceTerms(clock_net).size(), 1U);

  instances.rename(sink, "u_renamed");
  EXPECT_FALSE(storage.findInstance("u_sink"));
  EXPECT_EQ(storage.findInstance("u_renamed"), sink);
  ASSERT_TRUE(storage.contains(sink));
  EXPECT_EQ(storage.instance(sink).master, master);
  EXPECT_EQ(storage.findInstanceTerm(sink, "A"), pin);
  connectivity.connect(pin, clock_net);
  ASSERT_EQ(storage.instanceTerms(clock_net).size(), 1U);
  EXPECT_EQ(storage.instanceTerms(clock_net).front(), pin);
  EXPECT_EQ(storage.instanceTerm(pin).instance, sink);
}

TEST_F(EccdbBulkDisconnectTest, PreservesSpecialNameBorrowedObjectsAndRepeatUse)
{
  EXPECT_THROW(connectivity.disconnectAll({}), std::invalid_argument);
  const auto sink = createSink();
  ASSERT_TRUE(sink);
  const auto first = storage.findInstanceTerm(sink, "A");
  const auto second = storage.findInstanceTerm(sink, "B");
  ASSERT_TRUE(first);
  ASSERT_TRUE(second);
  const auto master_term = storage.instanceTerm(first).master_term;
  const auto port = connectivity.createBlockTerm({.name = "clk_in"});
  const auto special = connectivity.createNet({.name = "VDD", .use = eccdb::DesignSignalUse::kPower}, true);
  ASSERT_TRUE(port);
  ASSERT_TRUE(clock_net);
  ASSERT_TRUE(special);
  connectivity.connect(first, special);
  for (int round = 0; round < 2; ++round) {
    connectivity.connect(port, clock_net);
    connectivity.connect(first, clock_net);
    connectivity.connect(second, clock_net);
    ASSERT_EQ(storage.blockTerms(clock_net).size(), 1U);
    ASSERT_EQ(storage.instanceTerms(clock_net).size(), 2U);
    ASSERT_EQ(storage.blockTerms(clock_net).front(), port);
    ASSERT_EQ(storage.blockTerm(port).net, clock_net);
    ASSERT_EQ(storage.instanceTerm(first).net, clock_net);
    ASSERT_EQ(storage.instanceTerm(second).net, clock_net);
    ASSERT_EQ(storage.instanceTerm(first).special_net, special);
    for (int repeat = 0; repeat < 2; ++repeat) {
      const auto before = storage.instanceTerms(clock_net).size() + storage.blockTerms(clock_net).size();
      EXPECT_EQ(before, repeat == 0 ? 3U : 0U);
      connectivity.disconnectAll(clock_net);
      EXPECT_TRUE(storage.blockTerms(clock_net).empty());
      EXPECT_TRUE(storage.instanceTerms(clock_net).empty());
      EXPECT_FALSE(storage.blockTerm(port).net);
      EXPECT_FALSE(storage.blockTerm(port).special_net);
      EXPECT_FALSE(storage.instanceTerm(first).net);
      EXPECT_FALSE(storage.instanceTerm(second).net);
      EXPECT_FALSE(storage.instanceTerm(second).special_net);
      EXPECT_EQ(storage.instanceTerm(first).special_net, special);
      EXPECT_EQ(storage.net(storage.instanceTerm(first).special_net).name, "VDD");
      ASSERT_EQ(storage.instanceTerms(special).size(), 1U);
      EXPECT_EQ(storage.instanceTerms(special).front(), first);
      EXPECT_EQ(storage.findInstance("u_sink"), sink);
      EXPECT_EQ(storage.findInstanceTerm(sink, "A"), first);
      EXPECT_EQ(storage.findInstanceTerm(sink, "B"), second);
      EXPECT_EQ(storage.findBlockTerm("clk_in"), port);
      ASSERT_TRUE(storage.contains(first));
      EXPECT_EQ(storage.instanceTerm(first).master_term, master_term);
    }
  }
}

TEST_F(EccdbBulkDisconnectTest, RemoveNetPreservesPinAndSpecialNetName)
{
  const auto port = connectivity.createBlockTerm({.name = "clk_in"});
  const auto special = connectivity.createNet({.name = "VDD", .use = eccdb::DesignSignalUse::kPower}, true);
  connectivity.connect(port, clock_net);
  connectivity.connect(port, special);
  const auto sink = createSink();
  const auto pin = storage.findInstanceTerm(sink, "A");
  ASSERT_TRUE(pin);
  connectivity.connect(pin, clock_net);
  connectivity.connect(pin, special);
  ASSERT_TRUE(connectivity.deleteNet(clock_net));
  EXPECT_FALSE(storage.findNet("clk"));
  EXPECT_FALSE(storage.contains(clock_net));
  EXPECT_EQ(storage.findBlockTerm("clk_in"), port);
  EXPECT_FALSE(storage.blockTerm(port).net);
  EXPECT_EQ(storage.blockTerm(port).special_net, special);
  EXPECT_EQ(storage.net(storage.blockTerm(port).special_net).name, "VDD");
  ASSERT_EQ(storage.blockTerms(special).size(), 1U);
  EXPECT_EQ(storage.blockTerms(special).front(), port);
  ASSERT_TRUE(storage.contains(pin));
  EXPECT_FALSE(storage.instanceTerm(pin).net);
  EXPECT_EQ(storage.instanceTerm(pin).special_net, special);
  ASSERT_EQ(storage.instanceTerms(special).size(), 1U);
  EXPECT_EQ(storage.instanceTerms(special).front(), pin);
}

TEST_F(EccdbBulkDisconnectTest, MergeMovesPinsAfterOneSourceDetachAndRetainsTargetLoads)
{
  const auto sink = createSink();
  const auto pin = storage.findInstanceTerm(sink, "A");
  const auto retained = storage.findInstanceTerm(sink, "B");
  const auto port = connectivity.createBlockTerm({.name = "clk_in"});
  const auto target = connectivity.createNet({.name = "target", .use = eccdb::DesignSignalUse::kClock});
  connectivity.connect(port, clock_net);
  connectivity.connect(pin, clock_net);
  connectivity.connect(retained, target);
  const auto special = connectivity.createNet({.name = "VDD", .use = eccdb::DesignSignalUse::kPower}, true);
  connectivity.connect(pin, special);
  connectivity.connect(port, special);
  connectivity.replaceNetConnections(target, std::array{retained, pin}, std::array{port}, std::array{clock_net});
  EXPECT_TRUE(storage.blockTerms(clock_net).empty());
  EXPECT_TRUE(storage.instanceTerms(clock_net).empty());
  ASSERT_TRUE(connectivity.deleteNet(clock_net));
  EXPECT_FALSE(storage.findNet("clk"));
  EXPECT_EQ(storage.blockTerm(port).net, target);
  EXPECT_EQ(storage.instanceTerm(pin).net, target);
  EXPECT_EQ(storage.instanceTerm(retained).net, target);
  EXPECT_EQ(storage.net(target).name, "target");
  ASSERT_EQ(storage.blockTerms(target).size(), 1U);
  EXPECT_EQ(storage.blockTerms(target).front(), port);
  ASSERT_EQ(storage.instanceTerms(target).size(), 2U);
  EXPECT_EQ(std::ranges::count(storage.instanceTerms(target), pin), 1);
  EXPECT_EQ(std::ranges::count(storage.instanceTerms(target), retained), 1);
  EXPECT_EQ(storage.instanceTerms(target).front(), retained);
  EXPECT_EQ(storage.instanceTerms(target).back(), pin);
  EXPECT_EQ(storage.instanceTerm(pin).special_net, special);
  EXPECT_EQ(storage.blockTerm(port).special_net, special);
  connectivity.disconnectAll(special);
  EXPECT_FALSE(storage.instanceTerm(pin).special_net);
  EXPECT_FALSE(storage.blockTerm(port).special_net);
  EXPECT_EQ(storage.instanceTerm(pin).net, target);
  EXPECT_EQ(storage.blockTerm(port).net, target);
  connectivity.connect(pin, special);
  connectivity.connect(port, special);
  ASSERT_TRUE(connectivity.deleteNet(special));
  EXPECT_FALSE(storage.contains(special));
  EXPECT_FALSE(storage.instanceTerm(pin).special_net);
  EXPECT_FALSE(storage.blockTerm(port).special_net);
  EXPECT_EQ(storage.instanceTerm(pin).net, target);
  EXPECT_EQ(storage.blockTerm(port).net, target);
  EXPECT_EQ(storage.instanceTerm(pin).instance, sink);
}

TEST_F(EccdbBulkDisconnectTest, BulkPathLeavesTheSameNetStateAsThePerPinPath)
{
  constexpr std::size_t count = 512;
  const auto pins = createPins(clock_net, count);
  const auto sink = createSink();
  const auto input = storage.findInstanceTerm(sink, "A");
  ASSERT_TRUE(input);
  connectivity.connect(input, clock_net);
  const auto observe = [&] {
    EXPECT_EQ(storage.findInstanceTerm(sink, "A"), input);
    EXPECT_FALSE(storage.instanceTerm(input).net);
    EXPECT_TRUE(storage.instanceTerms(clock_net).empty());
    EXPECT_TRUE(storage.blockTerms(clock_net).empty());
    std::vector<eccdb::DesignBlockTermId> disconnected;
    for (std::size_t index = 0; index < count; ++index) {
      const auto pin = storage.findBlockTerm("P" + std::to_string(index));
      EXPECT_EQ(pin, pins[index]);
      if (pin && !storage.blockTerm(pin).net && !storage.blockTerm(pin).special_net) {
        disconnected.push_back(pin);
      }
    }
    return disconnected;
  };
  for (const auto pin : pins) {
    connectivity.disconnect(pin, clock_net);
  }
  connectivity.disconnect(input, clock_net);
  const auto individual = observe();
  ASSERT_EQ(individual, pins);
  for (const auto pin : pins) {
    connectivity.connect(pin, clock_net);
    EXPECT_EQ(storage.blockTerm(pin).net, clock_net);
  }
  connectivity.connect(input, clock_net);
  ASSERT_EQ(storage.instanceTerm(input).net, clock_net);
  ASSERT_EQ(storage.blockTerms(clock_net).size(), count);
  connectivity.disconnectAll(clock_net);
  const auto bulk = observe();
  EXPECT_EQ(bulk, pins);
  EXPECT_EQ(bulk, individual);
}

}  // namespace
}  // namespace icts_test
