// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include <gtest/gtest.h>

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

}  // namespace
}  // namespace eccdb
