// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include <gtest/gtest.h>

#include <stdexcept>
#include <tuple>
#include <utility>

#include "design/hierarchy/DesignHierarchyStorage.h"
#include "session/ChipSession.h"

namespace eccdb {
namespace {

LibraryCellMasterId inverter(ChipSession& session)
{
  auto& library = session.library();
  auto master = library.cellMasterStorage().createCellMaster({.name = "INV"});
  static_cast<void>(library.masterTermStorage().createMasterTerm(master, {.name = "A"}));
  static_cast<void>(library.masterTermStorage().createMasterTerm(master, {.name = "Y"}));
  return master;
}

TEST(DesignHierarchyStorageTest, FlattensNestedOccurrencesAndBusBindings)
{
  ChipSession session;
  auto master = inverter(session);
  DesignHierarchyStorage hierarchy;
  const auto child = hierarchy.addModule({.name = "child",
                                          .nets = {{"in"}, {"out"}, {"local"}},
                                          .ports = {{"I", 0}, {"O", 1}},
                                          .instances = {{.name = "gate", .master = master, .bindings = {{"A", 0}, {"Y", 1}}}}});
  const auto wrapper = hierarchy.addModule({.name = "wrapper",
                                            .nets = {{"in"}, {"out"}},
                                            .ports = {{"I", 0}, {"O", 1}},
                                            .instances = {{.name = "inner", .module = child, .bindings = {{"I", 0}, {"O", 1}}}}});
  const auto top = hierarchy.addModule(
      {.name = "top",
       .nets = {{"bit"}, {"other"}, {"out"}},
       .ports
       = {{"A[0]", 0, DesignBlockTermDirection::kInput}, {"A[1]", 1, DesignBlockTermDirection::kInput}, {"Y", 2, DesignBlockTermDirection::kOutput}},
       .instances = {{.name = "u", .module = wrapper, .bindings = {{"I", 1}, {"O", 2}}}},
       .buses = {{.name = "A", .left = 0, .right = 1, .bits = {0, 1}}}});
  hierarchy.setTop(top);
  auto& flat = session.design().netlistStorage();
  hierarchy.flattenTo(flat);
  const auto gate = flat.findInstance("u/inner/gate");
  ASSERT_TRUE(gate);
  EXPECT_EQ(flat.instanceTerm(flat.findInstanceTerm(gate, "A")).net, flat.findNet("A[1]"));
  EXPECT_EQ(flat.instanceTerm(flat.findInstanceTerm(gate, "Y")).net, flat.findNet("out"));
  EXPECT_TRUE(flat.findNet("u/inner/local"));
  EXPECT_EQ(flat.blockTerm(flat.findBlockTerm("A[0]")).net, flat.findNet("A[0]"));
}

TEST(DesignHierarchyStorageTest, RollsBackBadLeafPortAndRejectsInvalidNet)
{
  ChipSession session;
  auto master = inverter(session);
  auto& flat = session.design().netlistStorage();
  const auto keep = flat.createNet({.name = "existing"});
  const auto keep_port = flat.createBlockTerm({.name = "existing"});
  flat.connect(keep_port, keep);

  DesignHierarchyStorage hierarchy;
  hierarchy.setTop(hierarchy.addModule({.name = "top",
                                        .nets = {{"n"}},
                                        .instances = {{.name = "ok", .master = master, .bindings = {{"A", 0}}},
                                                      {.name = "bad", .master = master, .bindings = {{"bad", 0}}}}}));
  EXPECT_THROW(hierarchy.flattenTo(flat), std::invalid_argument);
  EXPECT_EQ(flat.nets(), std::vector{keep});
  EXPECT_EQ(flat.blockTerms(), std::vector{keep_port});
  EXPECT_EQ(flat.blockTerm(keep_port).net, keep);
  EXPECT_TRUE(flat.instances().empty());

  hierarchy.setTop(hierarchy.addModule({.name = "invalid_net", .ports = {{"bad", 7}}}));
  EXPECT_THROW(hierarchy.flattenTo(flat), std::out_of_range);
  EXPECT_EQ(flat.nets(), std::vector{keep});
}

TEST(DesignHierarchyStorageTest, RejectsRecursiveModule)
{
  ChipSession session;
  DesignHierarchyStorage hierarchy;
  hierarchy.setTop(hierarchy.addModule({.name = "cycle", .instances = {{.name = "self", .module = 0}}}));
  EXPECT_THROW(hierarchy.flattenTo(session.design().netlistStorage()), std::invalid_argument);
}

TEST(DesignHierarchyStorageTest, RequiresASelectedTopOnceModulesExist)
{
  ChipSession session;
  auto& flat = session.design().netlistStorage();
  auto& hierarchy = session.hierarchy();
  EXPECT_NO_THROW(hierarchy.flattenTo(flat));
  const auto first = hierarchy.addModule({.name = "first", .nets = {{"selected"}}});
  EXPECT_THROW(hierarchy.flattenTo(flat), std::logic_error);
  EXPECT_TRUE(flat.nets().empty());
  hierarchy.setTop(first);
  EXPECT_THROW(hierarchy.setTop(hierarchy.moduleCount()), std::out_of_range);
  EXPECT_EQ(hierarchy.top(), first);
  hierarchy.flattenTo(flat);
  EXPECT_TRUE(flat.findRegularNet("selected"));
}

TEST(DesignHierarchyStorageTest, AcceptsSharedChildPortAliasesOnlyWhenTheParentBindingsAgree)
{
  ChipSession session;
  auto& flat = session.design().netlistStorage();
  auto& hierarchy = session.hierarchy();
  const auto master = inverter(session);
  const auto child = hierarchy.addModule({.name = "aliased", .nets = {{"common"}}, .ports = {{"I", 0}, {"J", 0}},
                                          .instances = {{.name = "inv", .master = master, .bindings = {{"A", 0}}}}});
  const auto top = [&](DesignModBinding second) {
    hierarchy.setTop(hierarchy.addModule({.name = "parent", .nets = {{"input"}, {"other"}},
                                          .instances = {{.name = "child", .module = child, .bindings = {{"I", 0}, second}}}}));
  };
  for (const auto& binding : {DesignModBinding{"J", 1}, DesignModBinding{"I", 0}, DesignModBinding{"absent", 0}}) {
    top(binding);
    EXPECT_THROW(hierarchy.flattenTo(flat), std::invalid_argument);
    EXPECT_TRUE(flat.instances().empty());
    EXPECT_TRUE(flat.nets().empty());
  }
  top({"J", 0});
  hierarchy.flattenTo(flat);
  const auto instance = flat.findInstance("child/inv");
  ASSERT_TRUE(instance);
  EXPECT_EQ(flat.instanceTerm(flat.findInstanceTerm(instance, "A")).net, flat.findRegularNet("input"));
  EXPECT_FALSE(flat.findRegularNet("child/common"));
  EXPECT_EQ(flat.nets().size(), 2u);
}

TEST(DesignHierarchyStorageTest, RejectsMalformedLocalNamesInstanceTargetsAndBusDeclarations)
{
  ChipSession session;
  const auto master = inverter(session);
  auto& flat = session.design().netlistStorage();
  const auto keep = flat.createNet({.name = "keep"});
  auto& hierarchy = session.hierarchy();
  const auto child = hierarchy.addModule({.name = "child"});
  const auto reject = [&](DesignModule module) {
    SCOPED_TRACE(module.name);
    hierarchy.setTop(hierarchy.addModule(std::move(module)));
    EXPECT_THROW(hierarchy.flattenTo(flat), std::invalid_argument);
    EXPECT_EQ(flat.nets(), std::vector{keep});
    EXPECT_TRUE(flat.blockTerms().empty());
    EXPECT_TRUE(flat.instances().empty());
  };
  reject({.name = "empty", .nets = {{""}}});
  reject({.name = "separator", .instances = {{.name = "outer/inner", .master = master}}});
  reject({.name = "ports", .nets = {{"wire"}}, .ports = {{"IO", 0}, {"IO", 0}}});
  reject({.name = "names", .instances = {{.name = "same", .module = child}, {.name = "same", .master = master}}});
  reject({.name = "missing", .instances = {{.name = "leaf"}}});
  reject({.name = "ambiguous", .instances = {{.name = "both", .module = child, .master = master}}});
  reject({.name = "width", .nets = {{"n"}}, .buses = {{"data", 3, 1, {0}}}});
  reject({.name = "reused", .nets = {{"n"}}, .buses = {{"data", 1, 0, {0, 0}}}});
  reject({.name = "collision", .nets = {{"wire"}, {"data[1]"}}, .buses = {{"data", 1, 1, {0}}}});
}

TEST(DesignHierarchyStorageTest, LatePortCollisionRollsBackBusAndLeafBeforeRetry)
{
  ChipSession session;
  auto& flat = session.design().netlistStorage();
  const auto master = inverter(session);
  const auto keep = flat.createBlockTerm({.name = "OUT"});
  auto& hierarchy = session.hierarchy();
  hierarchy.setTop(hierarchy.addModule({.name = "top", .nets = {{"left"}, {"right"}}, .ports = {{"IN", 0}, {"OUT", 1}},
                                        .instances = {{.name = "inv", .master = master, .bindings = {{"A", 0}, {"Y", 1}}}},
                                        .buses = {{"data", 4, 3, {0, 1}}}}));
  EXPECT_THROW(hierarchy.flattenTo(flat), std::invalid_argument);
  EXPECT_EQ(flat.blockTerms(), std::vector{keep});
  EXPECT_FALSE(flat.findBlockTerm("IN"));
  EXPECT_FALSE(flat.blockTerm(keep).net);
  EXPECT_TRUE(flat.instances().empty());
  EXPECT_TRUE(flat.nets().empty());
  ASSERT_TRUE(flat.destroyBlockTerm(keep));
  hierarchy.flattenTo(flat);
  const auto instance = flat.findInstance("inv");
  ASSERT_TRUE(instance);
  for (const auto& [name, pin, port] : {std::tuple{"data[4]", "A", "IN"}, std::tuple{"data[3]", "Y", "OUT"}}) {
    const auto net = flat.findRegularNet(name);
    ASSERT_TRUE(net);
    EXPECT_EQ(flat.instanceTerm(flat.findInstanceTerm(instance, pin)).net, net);
    EXPECT_EQ(flat.blockTerm(flat.findBlockTerm(port)).net, net);
  }
  EXPECT_NO_THROW(session.design().validate());
}

}  // namespace
}  // namespace eccdb
