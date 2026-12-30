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
/**
 * @file ClockIgnoreLoadTest.cc
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-10-10
 * @brief Top-level IO pins on a clock net are ignore loads: read, clone, and writeback coverage.
 */

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "data_manager/PhysicalFixture.hh"
#include "data_manager/adapter/sdc/clock_trace/ClockTrace.hh"
#include "data_manager/design/Clock.hh"
#include "data_manager/design/Design.hh"
#include "data_manager/design/Inst.hh"
#include "data_manager/design/Net.hh"
#include "data_manager/design/Pin.hh"
#include "data_manager/io/Wrapper.hh"
#include "gtest/gtest.h"

namespace icts_test {
namespace {

using PortDirection = eccdb::DesignBlockTermDirection;
using PortSpec = std::pair<std::string, PortDirection>;

class ClockIgnoreLoadFixtureInterface : public testing::Test
{
 protected:
  auto buildPassThroughDesign(std::size_t flip_flop_count, const std::vector<PortSpec>& extra_ports) -> eccdb::DesignNetId
  {
    const auto metal = _database.layer("M1");
    const auto dff = _database.master("DFF_X1", 100, 100);
    EXPECT_TRUE(dff);
    using Direction = eccdb::LibraryMasterTermDirection;
    for (const auto& [name, direction] : {std::pair{"CLK", Direction::kInput}, {"D", Direction::kInput}, {"Q", Direction::kOutput}}) {
      const auto use = std::string_view(name) == "CLK" ? eccdb::LibraryMasterTermUse::kClock : eccdb::LibraryMasterTermUse::kSignal;
      EXPECT_TRUE(_database.pin(dff, name, direction, metal, {-1, -1, 1, 1}, use));
    }
    const auto clock = _database.nets().createNet({.name = "clk", .use = eccdb::DesignSignalUse::kClock});
    EXPECT_TRUE(clock);
    EXPECT_TRUE(_database.io("clk_in", clock, {0, 0}, metal, 1));
    for (std::size_t index = 0; index < flip_flop_count; ++index) {
      const auto inst = _database.place("ff" + std::to_string(index), dff, static_cast<int>((index + 1) * 100), 0);
      EXPECT_TRUE(inst);
      const auto clk = _database.nets().findInstanceTerm(inst, "CLK");
      EXPECT_TRUE(clk);
      _database.nets().connect(clk, clock);
      EXPECT_EQ(_database.nets().instanceTerm(clk).net, clock);
    }
    int32_t port_y = 1000;
    for (const auto& [name, direction] : extra_ports) {
      EXPECT_TRUE(_database.io(name, clock, {1000, port_y}, metal, 1, direction));
      port_y += 100;
    }
    return clock;
  }

  auto readClock(const icts::ClockTraceClockTarget& target) -> icts::Clock*
  {
    _wrapper.init(_database.source());
    if (!_wrapper.readTraceClockTargets(_design, {target})) {
      return nullptr;
    }
    const auto clocks = _design.get_clocks();
    return clocks.empty() ? nullptr : clocks.front();
  }

  static auto target(std::vector<std::string> terminal_net_names = {}) -> icts::ClockTraceClockTarget
  {
    icts::ClockTraceClockTarget clock_target;
    clock_target.clock_name = "clk";
    clock_target.clock_net_name = "clk";
    clock_target.terminal_net_names = std::move(terminal_net_names);
    return clock_target;
  }

  static auto sortedPinNames(const std::vector<icts::Pin*>& pins) -> std::vector<std::string>
  {
    std::vector<std::string> names;
    names.reserve(pins.size());
    for (const auto* pin : pins) {
      names.push_back(icts::Design::getPinFullName(pin));
    }
    std::ranges::sort(names);
    return names;
  }

  auto ioPinNames(eccdb::DesignNetId net) -> std::vector<std::string>
  {
    std::vector<std::string> names;
    for (const auto pin : _database.nets().blockTerms(net)) {
      names.push_back(_database.nets().blockTerm(pin).name);
    }
    std::ranges::sort(names);
    return names;
  }

  auto instPinCount(eccdb::DesignNetId net) -> std::size_t { return _database.nets().instanceTerms(net).size(); }

  icts::test::PhysicalFixture _database{1000};
  icts::Wrapper _wrapper;
  icts::Design _design;
};

TEST_F(ClockIgnoreLoadFixtureInterface, OutputPortOnClockNetIsAnIgnoreLoadNotASink)
{
  buildPassThroughDesign(3U, {{"adc_clk", PortDirection::kOutput}});

  auto* clock = readClock(target());
  ASSERT_NE(clock, nullptr);
  ASSERT_NE(clock->get_clock_source(), nullptr);
  EXPECT_EQ(clock->get_clock_source()->get_name(), "clk_in");
  EXPECT_TRUE(clock->get_clock_source()->is_io());
  EXPECT_EQ(sortedPinNames(clock->get_loads()), (std::vector<std::string>{"ff0/CLK", "ff1/CLK", "ff2/CLK"}));

  for (auto* load : clock->get_loads()) {
    ASSERT_NE(load->get_inst(), nullptr);
    EXPECT_TRUE(load->get_inst()->is_flipflop());
  }

  auto* source_net = clock->get_clock_source_net();
  ASSERT_NE(source_net, nullptr);
  EXPECT_EQ(sortedPinNames(source_net->get_loads()), sortedPinNames(clock->get_loads()));
  ASSERT_EQ(source_net->get_ignore_loads().size(), 1U);
  const auto* ignore_load = source_net->get_ignore_loads().front();
  EXPECT_EQ(ignore_load->get_name(), "adc_clk");
  EXPECT_TRUE(ignore_load->is_io());
  EXPECT_EQ(ignore_load->get_inst(), nullptr);
  EXPECT_EQ(ignore_load->get_net(), source_net);
}

TEST_F(ClockIgnoreLoadFixtureInterface, EveryNonDriverTopLevelPinIsAnIgnoreLoadRegardlessOfDirection)
{
  // EccDB top-level terms have no separate tri-state direction. Both
  // output ports must survive alongside inout and feedthrough ports.
  buildPassThroughDesign(2U, {{"adc_clk", PortDirection::kOutput},
                              {"tri_clk", PortDirection::kOutput},
                              {"pad_clk", PortDirection::kInOut},
                              {"through_clk", PortDirection::kFeedThru}});

  auto* clock = readClock(target());
  ASSERT_NE(clock, nullptr);
  EXPECT_EQ(clock->get_clock_source()->get_name(), "clk_in");
  EXPECT_EQ(clock->get_loads().size(), 2U);
  ASSERT_NE(clock->get_clock_source_net(), nullptr);
  EXPECT_EQ(sortedPinNames(clock->get_clock_source_net()->get_ignore_loads()), (std::vector<std::string>{"adc_clk", "pad_clk", "through_clk", "tri_clk"}));
}

TEST_F(ClockIgnoreLoadFixtureInterface, TracedTargetKeepsThePortOnTheSourceNetWithoutDuplicates)
{
  buildPassThroughDesign(3U, {{"adc_clk", PortDirection::kOutput}});

  // The source net is also its own terminal net, so both traced attach points run.
  auto* clock = readClock(target({"clk"}));
  ASSERT_NE(clock, nullptr);
  EXPECT_EQ(clock->get_loads().size(), 3U);
  ASSERT_NE(clock->get_clock_source_net(), nullptr);
  EXPECT_EQ(sortedPinNames(clock->get_clock_source_net()->get_ignore_loads()), (std::vector<std::string>{"adc_clk"}));
  EXPECT_TRUE(clock->get_nets().empty());
}

TEST_F(ClockIgnoreLoadFixtureInterface, PortOnlyClockNetHasNoBalanceLoads)
{
  buildPassThroughDesign(0U, {{"adc_clk", PortDirection::kOutput}});

  auto* clock = readClock(target());
  ASSERT_NE(clock, nullptr);
  EXPECT_TRUE(clock->get_loads().empty());
  ASSERT_NE(clock->get_clock_source_net(), nullptr);
  EXPECT_EQ(sortedPinNames(clock->get_clock_source_net()->get_ignore_loads()), (std::vector<std::string>{"adc_clk"}));
}

TEST_F(ClockIgnoreLoadFixtureInterface, ClonePreservesIgnoreLoadsAndTheirNet)
{
  buildPassThroughDesign(2U, {{"adc_clk", PortDirection::kOutput}});
  ASSERT_NE(readClock(target()), nullptr);

  const auto cloned = _design.clone();
  ASSERT_NE(cloned, nullptr);
  ASSERT_EQ(cloned->get_clocks().size(), 1U);
  auto* cloned_net = cloned->get_clocks().front()->get_clock_source_net();
  ASSERT_NE(cloned_net, nullptr);
  ASSERT_EQ(cloned_net->get_ignore_loads().size(), 1U);
  const auto* cloned_ignore_load = cloned_net->get_ignore_loads().front();
  EXPECT_EQ(cloned_ignore_load->get_name(), "adc_clk");
  EXPECT_EQ(cloned_ignore_load->get_net(), cloned_net);
  EXPECT_TRUE(cloned_ignore_load->is_io());
  EXPECT_EQ(cloned->get_clocks().front()->get_loads().size(), 2U);
}

TEST_F(ClockIgnoreLoadFixtureInterface, WritebackKeepsThePortConnectedToTheClockNet)
{
  const auto native_net = buildPassThroughDesign(3U, {{"adc_clk", PortDirection::kOutput}});
  auto* clock = readClock(target());
  ASSERT_NE(clock, nullptr);

  const auto summary = _wrapper.writeClocksDetailed(_design, {clock});
  EXPECT_TRUE(summary.success) << summary.reason;
  EXPECT_EQ(ioPinNames(native_net), (std::vector<std::string>{"adc_clk", "clk_in"}));
  EXPECT_EQ(instPinCount(native_net), 3U);
  const auto port = _database.nets().findBlockTerm("adc_clk");
  ASSERT_TRUE(port);
  EXPECT_EQ(_database.nets().blockTerm(port).net, native_net);
}

TEST_F(ClockIgnoreLoadFixtureInterface, WritebackRejectsADroppedPreexistingPinAndRestoresDatabase)
{
  const auto native_net = buildPassThroughDesign(3U, {{"adc_clk", PortDirection::kOutput}});
  auto* clock = readClock(target());
  ASSERT_NE(clock, nullptr);
  ASSERT_NE(clock->get_clock_source_net(), nullptr);

  // Simulate a model that lost the port: the writer must refuse rather than disconnect it.
  clock->get_clock_source_net()->set_ignore_loads({});
  const auto summary = _wrapper.writeClocksDetailed(_design, {clock});
  EXPECT_FALSE(summary.success);
  EXPECT_EQ(summary.reason, "clock_tree_preexisting_pin_dropped:clk:adc_clk");
  EXPECT_EQ(summary.failed_net, "clk");
  EXPECT_EQ(summary.failed_clock, "clk");
  EXPECT_TRUE(summary.idb_clock_tree_restored);
  EXPECT_EQ(ioPinNames(native_net), (std::vector<std::string>{"adc_clk", "clk_in"}));
  EXPECT_EQ(instPinCount(native_net), 3U);
}

}  // namespace
}  // namespace icts_test
