// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You may use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO, NON-INFRINGEMENT,
// FITNESS FOR A PARTICULAR PURPOSE, OR NONINFRINGEMENT.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#include "fixture/FastSTATestModel.hh"
#include "gtest/gtest.h"
#include "timing/FastSTAClockPropagation.hh"

namespace icts_test {

TEST(FastSTADiagnosticTest, ReportsIncompleteClockPin)
{
  auto context = MakeTinyContext();
  context.nodes.at(3U).editSide().clock_name = "clk";
  const auto diagnostic = icts::fast_sta::DiagnoseIncompleteSinkTiming(context);
  EXPECT_FALSE(diagnostic.code.empty());
  EXPECT_FALSE(diagnostic.fields.empty());
}

}  // namespace icts_test
