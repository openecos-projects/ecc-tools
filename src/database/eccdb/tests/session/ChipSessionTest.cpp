// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include <gtest/gtest.h>

#include "session/ChipSession.h"
#include "session/ClockTreePack.h"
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

}  // namespace eccdb
