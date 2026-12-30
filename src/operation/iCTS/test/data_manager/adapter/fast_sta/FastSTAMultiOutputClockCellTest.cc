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

namespace icts_test {

TEST(FastSTAMultiOutputClockCellTest, RetainsAllOutputsForOneInput)
{
  auto context = MakeTinyContext();
  context.clock_cell_output_by_input[1U] = {2U, 3U};
  ASSERT_EQ(context.clock_cell_output_by_input.at(1U).size(), 2U);
  EXPECT_EQ(context.clock_cell_output_by_input.at(1U).at(0U), 2U);
  EXPECT_EQ(context.clock_cell_output_by_input.at(1U).at(1U), 3U);
}

}  // namespace icts_test
