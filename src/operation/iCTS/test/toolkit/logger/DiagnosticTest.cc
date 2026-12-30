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
#include "Diagnostic.hh"
#include "gtest/gtest.h"

namespace icts_test {

TEST(DiagnosticTest, FormatsReadableMessageWithMachineCode)
{
  icts::Diagnostic diagnostic{"missing_nldm_table", "Clock timing is incomplete"};
  diagnostic.fields.push_back({"pin", "u_pad/XOUT"});
  EXPECT_EQ(icts::FormatDiagnostic(diagnostic), "Clock timing is incomplete (pin=u_pad/XOUT) [code=missing_nldm_table]");
}

TEST(DiagnosticTest, HumanizesFailureCode)
{
  EXPECT_EQ(icts::HumanizeFailureCode("clock_arc_filtered_or_unmatched"), "Clock arc filtered or unmatched");
}

}  // namespace icts_test
